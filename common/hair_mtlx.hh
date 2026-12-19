// Minimal MaterialX reader for the Chiang hair node graph.
//
// Reads the first <chiang_hair_bsdf> element of a .mtlx document (at document
// level or inside a <nodegraph>) into hair_chiang::Params. Every input is folded
// to a constant:
//   * `value`;
//   * `nodename` (+ optional `output`) naming a node in the same scope;
//   * `nodegraph` + `output` naming a graph <output> (document scope);
//   * `interfacename` naming an <input> of the enclosing nodegraph.
// Folded node types: constant, add, subtract, multiply, divide (with float
// broadcast), chiang_hair_roughness (outputs roughness_R/TT/TRT),
// chiang_hair_absorption_from_color and deon_hair_absorption_from_melanin.
// Unset inputs keep the nodedef defaults (stdlib_defs.mtlx, pbrlib_defs.mtlx).
// Varying sources (image, geomprop, texcoord, ...) cannot be folded and are
// reported as errors, as are dangling references and cycles.
#pragma once

#include "common/hair_chiang.hh"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace lightrt_common {
namespace hair_mtlx {

using Attrs = std::map<std::string, std::string>;

struct Element {
  std::string tag;
  Attrs attrs;
  std::vector<Attrs> inputs;   // child <input> attrs
  std::vector<Attrs> outputs;  // child <output> attrs
  int parent = -1;             // enclosing element (nodegraph), -1 = document
};

namespace detail {

inline Attrs parseAttrs(const std::string &s) {
  Attrs m;
  size_t i = 0;
  while (true) {
    const size_t eq = s.find('=', i);
    if (eq == std::string::npos) break;
    size_t k0 = eq;
    while (k0 > 0 && s[k0 - 1] == ' ') --k0;
    size_t k = k0;
    while (k > 0 && s[k - 1] != ' ' && s[k - 1] != '\t' && s[k - 1] != '\n') --k;
    const size_t q = s.find_first_of("\"'", eq);
    if (q == std::string::npos) break;
    const size_t qe = s.find(s[q], q + 1);
    if (qe == std::string::npos) break;
    m[s.substr(k, k0 - k)] = s.substr(q + 1, qe - q - 1);
    i = qe + 1;
  }
  return m;
}

inline std::string get(const Attrs &a, const char *k) {
  const auto it = a.find(k);
  return it == a.end() ? std::string() : it->second;
}

}  // namespace detail

// All elements other than <input>/<output>, with their <input>/<output> children
// and the index of the enclosing element.
inline std::vector<Element> scanNodes(const std::string &doc) {
  std::vector<Element> out;
  std::vector<int> stack;  // open elements (index, or -2 for an open input/output)
  size_t i = 0;
  while ((i = doc.find('<', i)) != std::string::npos) {
    if (doc.compare(i, 4, "<!--") == 0) {
      const size_t e = doc.find("-->", i);
      i = e == std::string::npos ? doc.size() : e + 3;
      continue;
    }
    const size_t e = doc.find('>', i);
    if (e == std::string::npos) break;
    std::string body = doc.substr(i + 1, e - i - 1);
    i = e + 1;
    if (body.empty() || body[0] == '?' || body[0] == '!') continue;
    if (body[0] == '/') {
      if (!stack.empty()) stack.pop_back();
      continue;
    }
    const bool selfClose = body.back() == '/';
    if (selfClose) body.pop_back();
    const size_t sp = body.find_first_of(" \t\n");
    const std::string tag = body.substr(0, sp);
    const Attrs attrs = detail::parseAttrs(sp == std::string::npos ? "" : body.substr(sp));
    if (tag == "materialx") {
      if (!selfClose) stack.push_back(-1);
      continue;
    }
    int top = -1;
    for (auto it = stack.rbegin(); it != stack.rend(); ++it)
      if (*it != -2) { top = *it; break; }
    if (tag == "input" || tag == "output") {
      if (top >= 0) (tag == "input" ? out[top].inputs : out[top].outputs).push_back(attrs);
      if (!selfClose) stack.push_back(-2);
      continue;
    }
    // A node's parent is the innermost enclosing nodegraph.
    int parent = -1;
    for (auto it = stack.rbegin(); it != stack.rend(); ++it)
      if (*it >= 0 && out[*it].tag == "nodegraph") { parent = *it; break; }
    out.push_back({tag, attrs, {}, {}, parent});
    if (!selfClose) stack.push_back(int(out.size()) - 1);
  }
  return out;
}

inline bool parseFloats(const std::string &s, double *v, int n) {
  std::string t = s;
  for (char &c : t)
    if (c == ',') c = ' ';
  std::istringstream is(t);
  for (int k = 0; k < n; ++k)
    if (!(is >> v[k])) return false;
  return true;
}

inline bool parseVec(const std::string &s, std::vector<double> &v) {
  const int cnt = int(std::count(s.begin(), s.end(), ',')) + 1;
  v.assign(cnt, 0.0);
  return parseFloats(s, v.data(), cnt);
}

// Constant folding of input connections.
class Folder {
 public:
  explicit Folder(const std::vector<Element> &n) : nodes_(n) {}
  std::string err;

  // Value of an <input> (attrs `in`) of an element living in `scope`.
  bool input(const Attrs &in, int scope, std::vector<double> &v, int depth = 0) {
    if (depth > 64) return fail("connection cycle or nesting too deep");
    const std::string name = detail::get(in, "name");
    if (in.count("value")) {
      if (!parseVec(in.at("value"), v)) return fail(name + ": bad value");
      return true;
    }
    if (in.count("interfacename")) {
      if (scope < 0) return fail(name + ": interfacename outside a nodegraph");
      const std::string iface = in.at("interfacename");
      for (const auto &gi : nodes_[scope].inputs)
        if (detail::get(gi, "name") == iface)
          return input(gi, nodes_[scope].parent, v, depth + 1);
      return fail(name + ": no nodegraph input " + iface);
    }
    if (in.count("nodegraph")) {
      const int g = find(in.at("nodegraph"), scope);
      if (g < 0 || nodes_[g].tag != "nodegraph") return fail("missing nodegraph " + in.at("nodegraph"));
      return graphOutput(g, detail::get(in, "output"), v, depth + 1);
    }
    if (in.count("nodename")) {
      const int n = find(in.at("nodename"), scope);
      if (n < 0) return fail("missing node " + in.at("nodename"));
      return node(n, detail::get(in, "output"), v, depth + 1);
    }
    return fail(name + ": needs value, nodename, nodegraph or interfacename");
  }

  int find(const std::string &name, int scope) const {
    for (size_t k = 0; k < nodes_.size(); ++k)
      if (nodes_[k].parent == scope && detail::get(nodes_[k].attrs, "name") == name) return int(k);
    return -1;
  }

  // Named input of node n, or the default `d` when unset.
  bool arg(int n, const char *name, std::vector<double> d, std::vector<double> &v, int depth) {
    for (const auto &in : nodes_[n].inputs)
      if (detail::get(in, "name") == name) return input(in, nodes_[n].parent, v, depth + 1);
    v = std::move(d);
    return true;
  }

 private:
  const std::vector<Element> &nodes_;
  bool fail(const std::string &m) {
    if (err.empty()) err = m;
    return false;
  }

  bool graphOutput(int g, const std::string &out, std::vector<double> &v, int depth) {
    const auto &outs = nodes_[g].outputs;
    for (const auto &o : outs)
      if (out.empty() ? outs.size() == 1 : detail::get(o, "name") == out) {
        Attrs a = o;
        a["name"] = detail::get(nodes_[g].attrs, "name") + "." + detail::get(o, "name");
        return input(a, g, v, depth + 1);
      }
    return fail("nodegraph " + detail::get(nodes_[g].attrs, "name") + ": no output " + out);
  }

  static bool broadcast(const std::vector<double> &a, const std::vector<double> &b,
                        std::vector<double> &x, std::vector<double> &y) {
    const size_t n = std::max(a.size(), b.size());
    if ((a.size() != n && a.size() != 1) || (b.size() != n && b.size() != 1)) return false;
    x.assign(n, 0); y.assign(n, 0);
    for (size_t k = 0; k < n; ++k) {
      x[k] = a[a.size() == 1 ? 0 : k];
      y[k] = b[b.size() == 1 ? 0 : k];
    }
    return true;
  }

  bool node(int n, const std::string &out, std::vector<double> &v, int depth) {
    if (depth > 64) return fail("connection cycle or nesting too deep");
    const Element &e = nodes_[n];
    const std::string &t = e.tag;
    const std::string nm = detail::get(e.attrs, "name");
    if (t == "nodegraph") return graphOutput(n, out, v, depth);
    if (t == "constant") return arg(n, "value", {0.0}, v, depth);
    if (t == "add" || t == "subtract" || t == "multiply" || t == "divide") {
      const double d2 = (t == "multiply" || t == "divide") ? 1.0 : 0.0;
      std::vector<double> a, b, x, y;
      if (!arg(n, "in1", {0.0}, a, depth) || !arg(n, "in2", {d2}, b, depth)) return false;
      if (!broadcast(a, b, x, y)) return fail(nm + ": mismatched operand sizes");
      v.resize(x.size());
      for (size_t k = 0; k < x.size(); ++k)
        v[k] = t == "add" ? x[k] + y[k] : t == "subtract" ? x[k] - y[k]
             : t == "multiply" ? x[k] * y[k] : x[k] / y[k];
      return true;
    }
    if (t == "chiang_hair_roughness") {
      std::vector<double> lo, az, st, sr;
      if (!arg(n, "longitudinal", {0.1}, lo, depth) || !arg(n, "azimuthal", {0.2}, az, depth) ||
          !arg(n, "scale_TT", {0.5}, st, depth) || !arg(n, "scale_TRT", {2.0}, sr, depth))
        return false;
      hair_chiang::Params tmp;
      hair_chiang::roughnessFromArtist(lo[0], az[0], st[0], sr[0], tmp);
      if (out == "roughness_R") v = {tmp.vR, tmp.sR};
      else if (out == "roughness_TT") v = {tmp.vTT, tmp.sTT};
      else if (out == "roughness_TRT") v = {tmp.vTRT, tmp.sTRT};
      else return fail(nm + ": chiang_hair_roughness needs output roughness_R/TT/TRT");
      return true;
    }
    if (t == "chiang_hair_absorption_from_color") {
      std::vector<double> c, az;
      if (!arg(n, "color", {1, 1, 1}, c, depth) || !arg(n, "azimuthal_roughness", {0.2}, az, depth))
        return false;
      if (c.size() != 3) return fail(nm + ".color: needs 3 components");
      v.assign(3, 0);
      hair_chiang::absorptionFromColor(c.data(), az[0], v.data());
      return true;
    }
    if (t == "deon_hair_absorption_from_melanin") {
      std::vector<double> mc, mr, eu, ph;
      if (!arg(n, "melanin_concentration", {0.25}, mc, depth) ||
          !arg(n, "melanin_redness", {0.5}, mr, depth) ||
          !arg(n, "eumelanin_color", {0.657704, 0.498077, 0.254107}, eu, depth) ||
          !arg(n, "pheomelanin_color", {0.829444, 0.67032, 0.349938}, ph, depth))
        return false;
      if (eu.size() != 3 || ph.size() != 3) return fail(nm + ": melanin colors need 3 components");
      v.assign(3, 0);
      hair_chiang::absorptionFromMelanin(mc[0], mr[0], eu.data(), ph.data(), v.data());
      return true;
    }
    return fail("cannot fold " + t + " node " + nm + " to a constant");
  }
};

// Returns false and sets err on anything outside the supported subset.
inline bool loadChiangHair(const std::string &doc, hair_chiang::Params &p, std::string &err) {
  const std::vector<Element> nodes = scanNodes(doc);
  int bsdf = -1;
  for (size_t k = 0; k < nodes.size(); ++k)
    if (nodes[k].tag == "chiang_hair_bsdf") {
      bsdf = int(k);
      break;
    }
  if (bsdf < 0) {
    err = "no chiang_hair_bsdf node";
    return false;
  }
  p = hair_chiang::Params();
  Folder f(nodes);
  for (const auto &in : nodes[bsdf].inputs) {
    const std::string name = detail::get(in, "name");
    if (name == "normal" || name == "curve_direction") continue;  // from the curve hit
    const int want = name == "ior" || name == "cuticle_angle" ? 1
                   : name.rfind("roughness_", 0) == 0 ? 2 : 3;
    double *dst = name == "tint_R" ? p.tintR : name == "tint_TT" ? p.tintTT
                : name == "tint_TRT" ? p.tintTRT : name == "ior" ? &p.ior
                : name == "cuticle_angle" ? &p.cuticle
                : name == "absorption_coefficient" ? p.absorption : nullptr;
    const bool rough = name == "roughness_R" || name == "roughness_TT" || name == "roughness_TRT";
    if (!dst && !rough) {
      err = "chiang_hair_bsdf: unknown input " + name;
      return false;
    }
    std::vector<double> v;
    if (!f.input(in, nodes[bsdf].parent, v)) {
      err = "chiang_hair_bsdf." + name + ": " + f.err;
      return false;
    }
    if (v.size() == 1 && want > 1) v.assign(want, v[0]);
    if (int(v.size()) != want) {
      err = "chiang_hair_bsdf." + name + ": expected " + std::to_string(want) + " components";
      return false;
    }
    if (rough) {
      double *r[3][2] = {{&p.vR, &p.sR}, {&p.vTT, &p.sTT}, {&p.vTRT, &p.sTRT}};
      const int k = name == "roughness_R" ? 0 : name == "roughness_TT" ? 1 : 2;
      *r[k][0] = v[0];
      *r[k][1] = v[1];
    } else {
      std::copy(v.begin(), v.end(), dst);
    }
  }
  return true;
}

}  // namespace hair_mtlx
}  // namespace lightrt_common
