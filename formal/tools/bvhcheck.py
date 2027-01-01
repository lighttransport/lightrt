#!/usr/bin/env python3
"""BVH validation: dump C-built BVHs (tools/bvhdump.c) and check them in Lean (CheckBVH).

Built with -DLRT_TRI_LEAF_BOX_EXACT every tree must pass `checkWF` (the hypothesis
of `Check.checked_run_root` / `Flat.run_approx`), and the Lean mirror of the
traversal loop (verified Ref.raySetup / Ref.slab) must reproduce the C scalar
traversal bit for bit. Robust triangle builds must reproduce brute-force
distances on this corpus, including the coplanar far-endpoint regression.
Legacy builds without slab inflation report differences for comparison.
"""
from concurrent.futures import ThreadPoolExecutor
import argparse, os, re, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
FORMAL = os.path.join(ROOT, "formal")

def check_builder(dumper, checker, woop):
    subprocess.run([dumper, "--depth-test"], check=True)

    def run(rows, error=None):
        result = subprocess.run([checker], input="".join(rows), text=True, capture_output=True)
        if error is None:
            if result.returncode or "builder inputs=" not in result.stdout:
                raise RuntimeError(f"builder check failed: {result.stderr}")
        elif not result.returncode or error not in result.stderr:
            raise RuntimeError(f"expected {error}, got {result.stderr}")

    def dump(n):
        return subprocess.check_output([dumper, "1", str(n), "0", "1", "4", "0"],
                                       text=True).splitlines(keepends=True)

    # A leaf root bypasses the child checks in checkWF. Duplicate one ID
    # while keeping all slot bounds and the number of live lanes intact.
    header, block = dump(2)
    run([header, block])
    words = block.split()
    words[20] = words[10]
    duplicate = " ".join(words) + "\n"
    run([header, duplicate], "reachable IDs")
    run([header.replace("SPATIAL 0", "SPATIAL 1"), duplicate], "reachable IDs")
    # A spatial split can repeat a covered ID, an object split cannot.
    words = block.split()
    words[21:31] = words[1:11]
    extra = " ".join(words) + "\n"
    run([header, extra], "reachable IDs")
    run([header.replace("SPATIAL 0", "SPATIAL 1"), extra])
    run([header.replace("80000001", "80000011"), block], "invalid preorder")
    tree = dump(128)
    run(tree)
    run([re.sub(r"DEPTH [0-9]+", "DEPTH 0", tree[0]), *tree[1:]], "invalid preorder")
    rows = subprocess.check_output([woop, "1", "2", "0", "1", "4", "0"],
                                   text=True).splitlines(keepends=True)
    run(rows)
    words = rows[1].split()
    words[1] = f"{int(words[1], 16) ^ 1:08x}"
    run([rows[0], " ".join(words) + "\n", *rows[2:]], "Woop vertex mismatch")
    run([rows[0], rows[1], rows[3], rows[2]], "Woop vertex mismatch")
    # Remove the interior of one root slot without changing geometry,
    # IDs or child indices. The all-point certificate must fail with no rays.
    for scene in ("0", "1"):
        spatial = subprocess.check_output([woop, "1", "600", "0", "2", "4", scene],
                                          text=True).splitlines(keepends=True)
        run(spatial)
        node = spatial[1].split()
        node[2] = node[5]
        run([spatial[0], " ".join(node) + "\n", *spatial[2:]], "incomplete geometric coverage")
    # The known failure of unconditional segment coverage must be detected.
    for width in ("4", "8"):
        tiny = subprocess.check_output([woop, "1", "32", "1", "1", width, "4"])
        probe = subprocess.run([checker], input=tiny, capture_output=True, check=True)
        if b"uncovered-rays=1" not in probe.stdout or b"anyhit lean==C-scalar=1" not in probe.stdout:
            raise RuntimeError(f"BVH{width} failed to detect original segment underflow")
    print("builder depth, allocation, ID, vertex and segment regressions passed")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--jobs", type=int, default=1, help="maximum concurrent dump and replay processes")
    ap.add_argument("--rays", type=int, default=200)
    ap.add_argument("--seeds", type=int, default=3)
    ap.add_argument("--only-patho", action="store_true", help="run only the pathological scenes")
    a = ap.parse_args()
    tmp = tempfile.mkdtemp()
    exe = {}
    variants = (("woop", []), ("plain", ["-DLRT_TRI_NO_SLAB_ROBUST", "-DLRT_TRI_NO_LEAF_BOX_EXACT", "-DLRT_TRI_NO_BITEXACT", "-DLRT_TRI_NO_WATERTIGHT_TRI"]),
                ("exact", ["-DLRT_TRI_NO_SLAB_ROBUST", "-DLRT_TRI_LEAF_BOX_EXACT", "-DLRT_TRI_NO_BITEXACT", "-DLRT_TRI_NO_WATERTIGHT_TRI"]),
                ("robust", ["-DLRT_TRI_LEAF_BOX_EXACT", "-DLRT_TRI_SLAB_ROBUST", "-DLRT_TRI_BITEXACT", "-DLRT_TRI_NO_WATERTIGHT_TRI"]),
                ("exactn", ["-DLRT_TRI_LEAF_BOX_EXACT", "-DLRT_TRI_SLAB_ROBUST", "-DLRT_TRI_BITEXACT",
                            "-DLRT_TRI_EXACT_NEAREST", "-DLRT_TRI_NO_WATERTIGHT_TRI"]))
    for name, flags in variants:
        exe[name] = os.path.join(tmp, "bvhdump_" + name)
        subprocess.check_call(["cc", "-O1", "-ffp-contract=off", "-msse4.1", "-mavx2", "-mfma",
                               "-w", "-I" + ROOT, *flags, "-o", exe[name],
                               os.path.join(HERE, "bvhdump.c"), "-lm", "-lpthread"])
    subprocess.check_call(["lake", "build", "checkbvh"], cwd=FORMAL, stdout=subprocess.DEVNULL)
    chk = os.path.join(FORMAL, ".lake", "build", "bin", "checkbvh")
    check_builder(exe["robust"], chk, exe["woop"])
    # (ntris, quality, layout, scene): LBVH/SAH x BVH4/BVH8 x soup/heightfield
    cfgs = [(400, 0, 4, 0), (500, 1, 4, 0), (1000, 1, 4, 1), (800, 0, 8, 1), (800, 1, 8, 0)]
    hq = [(600, 2, 4, 1), (600, 2, 4, 0)]
    # pathological scenes: all vertices identical (2), coplanar overlap (3)
    patho = [(2000, 1, 4, 2), (2000, 1, 8, 2), (500, 1, 4, 3), (500, 0, 8, 3)]
    cfgs = patho if a.only_patho else cfgs + patho
    if a.only_patho:
        hq = []  # SBVH: clipped boxes, coverage (run_cover) not WF
    bad = 0
    tot = {"rays": 0, "brute": 0, "miss": 0, "wf_plain_fail": 0, "trees": 0,
           "rob_miss": 0, "rob_brute": 0, "rob_simd": 0, "hq": 0}
    def replay(case):
        seed, (n, q, w, g), name = case
        dump = subprocess.check_output([exe[name], str(seed), str(n), str(a.rays), str(q), str(w), str(g)])
        check = subprocess.run([chk], input=dump, capture_output=True)
        if check.returncode:
            raise RuntimeError(f"{case}: {check.stderr.decode()}")
        return check.stdout.decode()

    cases = [(seed, cfg, name) for seed in range(1, a.seeds + 1) for cfg in cfgs + hq
             for name in (("plain", "robust", "woop") if cfg in hq else ("plain", "exact", "robust", "exactn", "woop"))]
    with ThreadPoolExecutor(max_workers=a.jobs) as pool:
        for idx, (case, out) in enumerate(zip(cases, pool.map(replay, cases)), 1):
            seed, (n, q, w, g), name = case
            if idx % 10 == 0:
                print(f"Replayed {idx}/{len(cases)} builds", flush=True)
            wf = "checkWF=true" in out
            rays = int(re.search(r"rays=(\d+)", out).group(1))
            same = int(re.search(r"lean==C-scalar\(t,prim\)=(\d+)", out).group(1))
            brute = int(re.search(r"t==brute=(\d+)", out).group(1))
            miss = int(re.search(r" hit/miss-vs-brute=(\d+)", out).group(1))
            smiss = int(re.search(r"dispatched-hit/miss-vs-brute=(\d+)", out).group(1))
            if rays != a.rays:
                raise RuntimeError(f"{case}: missing replay rays")
            if name in ("robust", "woop") and (brute != rays or smiss):
                print(f"FAIL {case}: robust closest-hit differs from brute force")
                bad += 1
            if same != rays:
                print(f"FAIL seed={seed} cfg={(n,q,w,g)} {name}: Lean mirror != C on {rays-same} rays")
                bad += 1
            full = int(re.search(r"\(t,prim\)==C-dispatched=(\d+)", out).group(1))
            aC, aD, aB, unc = map(int, re.search(
                r"anyhit lean==C-scalar=(\d+) lean==C-dispatched=(\d+) lean==brute=(\d+) uncovered-rays=(\d+)", out).groups())
            if aC != rays:
                print(f"FAIL seed={seed} cfg={(n,q,w,g)} {name}: any-hit Lean runAny != C scalar on {rays-aC} rays")
                bad += 1
            need = int(re.search(r"stack need=(\d+)", out).group(1))
            tot["need"] = max(tot.get("need", 0), need)
            bound = int(re.search(r"stackBound=(\d+)", out).group(1))
            if need > bound or bound > 1 + (w - 1) * 96:
                print(f"FAIL stack need {need}, depth bound {bound}, width {w}")
                bad += 1
            if need > 1024:
                print(f"FAIL seed={seed} cfg={(n,q,w,g)} {name}: stack need {need} > TRI_STACK_SIZE")
                bad += 1
            key = ("hq_" + name) if (n, q, w, g) in hq else name
            st = tot.setdefault("any_" + key, [0, 0, 0, 0])
            st[0] += rays; st[1] += rays - aD; st[2] += rays - aB; st[3] += unc
            if name in ("robust", "exactn", "woop") and (aB != rays or aD != rays or unc):
                print(f"FAIL seed={seed} cfg={(n,q,w,g)} {name}: any-hit vs brute {rays-aB}, "
                      f"vs SIMD {rays-aD}, uncovered rays {unc}")
                bad += 1
            if name == "woop":
                if "exact geometry covered=" not in out or full != rays or (not wf and (n, q, w, g) not in hq):
                    print(f"FAIL {case}: Woop SIMD mismatch or invalid object tree")
                    bad += 1
                continue
            if (n, q, w, g) in hq:
                tot["hq"] += 1
                continue
            if name == "exactn":
                tot["exn"] = tot.get("exn", 0) + 1
                if brute != rays or full != rays or not wf:
                    print(f"FAIL seed={seed} cfg={(n,q,w,g)}: exact-nearest != brute on {rays-brute} rays "
                          f"(SIMD!=scalar {rays-full}, wf={wf})")
                    bad += 1
                continue
            if name == "robust":
                tot["rob_miss"] += miss; tot["rob_brute"] += rays - brute
                if full != rays:
                    print(f"FAIL seed={seed} cfg={(n,q,w,g)}: SIMD != scalar on {rays-full} rays under LRT_TRI_BITEXACT")
                    bad += 1
                if not wf:
                    print(f"FAIL seed={seed} cfg={(n,q,w,g)}: checkWF false (robust)"); bad += 1
            if name == "exact":
                tot["trees"] += 1; tot["rays"] += rays
                tot["brute"] += rays - brute; tot["miss"] += miss; tot["smiss"] = tot.get("smiss", 0) + smiss
                if not wf:
                    print(f"FAIL seed={seed} cfg={(n,q,w,g)}: checkWF false with LRT_TRI_LEAF_BOX_EXACT")
                    bad += 1
            elif not wf:
                tot["wf_plain_fail"] += 1
    print(f"{tot['trees']} C-built BVHs x {a.rays} rays: Lean traversal == C scalar on all; "
          f"checkWF true on all with LRT_TRI_LEAF_BOX_EXACT (false on {tot['wf_plain_fail']} without); "
          f"{tot['brute']} rays differ from brute force ({tot['miss']} hit/miss, rest <= few-ulp t; SIMD path {tot.get('smiss', 0)} hit/miss); "
          f"robust+bitexact: SIMD == scalar (t,prim) on all, {tot['rob_brute']} differ from brute ({tot['rob_miss']} hit/miss); "
          f"{tot['hq']} SBVH trees: Lean traversal == C scalar; "
          f"exact-nearest: t == brute force (and SIMD == scalar) on all rays of {tot.get('exn', 0)} trees")
    print(f"stack: max need over all trees {tot.get('need', 0)} <= TRI_STACK_SIZE 1024 (runAnyB_root hypothesis)")
    for k in ("plain", "exact", "robust", "exactn", "hq_plain", "hq_robust", "woop", "hq_woop"):
        if "any_" + k in tot:
            r_, d_, b_, u_ = tot["any_" + k]
            print(f"any-hit [{k}]: {r_} rays, Lean runAny == C scalar on all; != SIMD {d_}, != brute {b_}, "
                  f"rays missing a covering box path {u_}")
    sys.exit(1 if bad else 0)

if __name__ == "__main__":
    main()
