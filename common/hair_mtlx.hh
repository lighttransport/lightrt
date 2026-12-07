// Minimal MaterialX reader for the Chiang hair node graph.
//
// Reads the first <chiang_hair_bsdf> element of a .mtlx document into
// hair_chiang::Params. Inputs take a constant `value`, or a `nodename` naming a
// <chiang_hair_roughness> (outputs roughness_R/TT/TRT) or a
// <chiang_hair_absorption_from_color> node whose own inputs are constants.
// Unset inputs keep the nodedef defaults (pbrlib_defs.mtlx ND_chiang_hair_bsdf,
// ND_chiang_hair_roughness, ND_chiang_hair_absorption_from_color).
// Not a general MaterialX implementation: no nodegraphs, interfacename, or
// non-constant upstream inputs; those are reported as errors.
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

struct Element {
  std::string tag;
  std::map<std::string, std::string> attrs;
  std::vector<std::map<std::string, std::string>> inputs;  // child <input> attrs
};

namespace detail {

inline std::map<std::string, std::string> parseAttrs(const std::string &s) {
  std::map<std::string, std::string> m;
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

}  // namespace detail

// Top-level node elements (any tag) with their <input> children.
inline std::vector<Element> scanNodes(const std::string &doc) {
  std::vector<Element> out;
  Element *cur = nullptr;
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
      cur = nullptr;
      continue;
    }
    const bool selfClose = body.back() == '/';
    if (selfClose) body.pop_back();
    const size_t sp = body.find_first_of(" \t\n");
    const std::string tag = body.substr(0, sp);
    const auto attrs = detail::parseAttrs(sp == std::string::npos ? "" : body.substr(sp));
    if (tag == "materialx") continue;
    if (tag == "input" && cur) {
      cur->inputs.push_back(attrs);
    } else if (tag != "input" && tag != "output") {
      out.push_back({tag, attrs, {}});
      cur = selfClose ? nullptr : &out.back();
    }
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

// Returns false and sets err on anything outside the supported subset.
inline bool loadChiangHair(const std::string &doc, hair_chiang::Params &p, std::string &err) {
  const std::vector<Element> nodes = scanNodes(doc);
  auto find = [&](const std::string &name) -> const Element * {
    for (const auto &n : nodes)
      if (n.attrs.count("name") && n.attrs.at("name") == name) return &n;
    return nullptr;
  };
  const Element *bsdf = nullptr;
  for (const auto &n : nodes)
    if (n.tag == "chiang_hair_bsdf") {
      bsdf = &n;
      break;
    }
  if (!bsdf) {
    err = "no chiang_hair_bsdf node";
    return false;
  }
  p = hair_chiang::Params();
  // Constant inputs of an upstream node, with defaults.
  auto constInputs = [&](const Element &n, std::map<std::string, std::vector<double>> &vals,
                         std::string &e) {
    for (const auto &in : n.inputs) {
      const std::string name = in.count("name") ? in.at("name") : "";
      if (!in.count("value")) {
        e = n.tag + "." + name + ": only constant upstream inputs are supported";
        return false;
      }
      std::vector<double> v(3);
      const int cnt = std::max(1, int(std::count(in.at("value").begin(), in.at("value").end(), ',')) + 1);
      v.resize(cnt);
      if (!parseFloats(in.at("value"), v.data(), cnt)) {
        e = n.tag + "." + name + ": bad value";
        return false;
      }
      vals[name] = v;
    }
    return true;
  };
  for (const auto &in : bsdf->inputs) {
    const std::string name = in.count("name") ? in.at("name") : "";
    double v[3];
    if (in.count("value")) {
      const std::string &s = in.at("value");
      bool ok = true;
      if (name == "tint_R") ok = parseFloats(s, p.tintR, 3);
      else if (name == "tint_TT") ok = parseFloats(s, p.tintTT, 3);
      else if (name == "tint_TRT") ok = parseFloats(s, p.tintTRT, 3);
      else if (name == "ior") ok = parseFloats(s, &p.ior, 1);
      else if (name == "cuticle_angle") ok = parseFloats(s, &p.cuticle, 1);
      else if (name == "absorption_coefficient") ok = parseFloats(s, p.absorption, 3);
      else if (name == "roughness_R" || name == "roughness_TT" || name == "roughness_TRT") {
        ok = parseFloats(s, v, 2);
        double *dst[3][2] = {{&p.vR, &p.sR}, {&p.vTT, &p.sTT}, {&p.vTRT, &p.sTRT}};
        const int k = name == "roughness_R" ? 0 : name == "roughness_TT" ? 1 : 2;
        *dst[k][0] = v[0];
        *dst[k][1] = v[1];
      } else if (name == "normal" || name == "curve_direction") {
        // geometric inputs come from the curve hit
      } else {
        err = "chiang_hair_bsdf: unknown input " + name;
        return false;
      }
      if (!ok) {
        err = "chiang_hair_bsdf." + name + ": bad value";
        return false;
      }
    } else if (in.count("nodename")) {
      const Element *up = find(in.at("nodename"));
      if (!up) {
        err = "missing node " + in.at("nodename");
        return false;
      }
      std::map<std::string, std::vector<double>> vals;
      if (!constInputs(*up, vals, err)) return false;
      auto get = [&](const char *k, double d) { return vals.count(k) ? vals[k][0] : d; };
      if (up->tag == "chiang_hair_roughness") {
        hair_chiang::Params tmp;
        hair_chiang::roughnessFromArtist(get("longitudinal", 0.1), get("azimuthal", 0.2),
                                         get("scale_TT", 0.5), get("scale_TRT", 2.0), tmp);
        const std::string out = in.count("output") ? in.at("output") : "";
        if (name == "roughness_R" && (out.empty() || out == "roughness_R")) {
          p.vR = tmp.vR; p.sR = tmp.sR;
        } else if (name == "roughness_TT" && (out.empty() || out == "roughness_TT")) {
          p.vTT = tmp.vTT; p.sTT = tmp.sTT;
        } else if (name == "roughness_TRT" && (out.empty() || out == "roughness_TRT")) {
          p.vTRT = tmp.vTRT; p.sTRT = tmp.sTRT;
        } else {
          err = "chiang_hair_roughness output " + out + " wired to " + name;
          return false;
        }
      } else if (up->tag == "chiang_hair_absorption_from_color" &&
                 name == "absorption_coefficient") {
        double c[3] = {1, 1, 1};
        if (vals.count("color") && vals["color"].size() == 3)
          for (int k = 0; k < 3; ++k) c[k] = vals["color"][k];
        hair_chiang::absorptionFromColor(c, get("azimuthal_roughness", 0.2), p.absorption);
      } else if (up->tag == "deon_hair_absorption_from_melanin" &&
                 name == "absorption_coefficient") {
        double eu[3] = {0.657704, 0.498077, 0.254107}, ph[3] = {0.829444, 0.67032, 0.349938};
        if (vals.count("eumelanin_color") && vals["eumelanin_color"].size() == 3)
          for (int k = 0; k < 3; ++k) eu[k] = vals["eumelanin_color"][k];
        if (vals.count("pheomelanin_color") && vals["pheomelanin_color"].size() == 3)
          for (int k = 0; k < 3; ++k) ph[k] = vals["pheomelanin_color"][k];
        hair_chiang::absorptionFromMelanin(get("melanin_concentration", 0.25),
                                           get("melanin_redness", 0.5), eu, ph, p.absorption);
      } else {
        err = "unsupported upstream " + up->tag + " for " + name;
        return false;
      }
    } else {
      err = "chiang_hair_bsdf." + name + ": needs value or nodename";
      return false;
    }
  }
  return true;
}

}  // namespace hair_mtlx
}  // namespace lightrt_common
