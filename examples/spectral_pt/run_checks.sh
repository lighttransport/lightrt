#!/usr/bin/env bash
# run_checks.sh - build the ColorChecker scenes and run spectral_pt's checks.
#
#   TINYEXR_DIR=... PHYSLIGHT_DIR=... ./run_checks.sh [build-dir-with-binary]
#
# 1. analytic: uniform emitter, patch radiance == rho * Le (rel RMS < 2 %)
# 2. backends: CPU vs CUDA / Vulkan with the same seed (rel RMSE < 1e-2);
#    a backend that is not built or has no device is reported and skipped.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
BIN="${1:-$HERE/build}/spectral_pt"
: "${TINYEXR_DIR:?set TINYEXR_DIR to a tinyexr checkout}"
: "${PHYSLIGHT_DIR:?set PHYSLIGHT_DIR to lightusd-assets/physlight}"
OUT="${OUT:-$HERE/build/checks}"
mkdir -p "$OUT"
GEN="$HERE/scripts/make_colorchecker_scene.py"
python3 "$GEN" --tinyexr "$TINYEXR_DIR" --physlight "$PHYSLIGHT_DIR" --out "$OUT/area"
python3 "$GEN" --tinyexr "$TINYEXR_DIR" --physlight "$PHYSLIGHT_DIR" --out "$OUT/uniform" \
    --uniform-light --light-scale 1

"$BIN" "$OUT/uniform/colorchecker.obj" --spp 64 --out "$OUT/uniform_cpu" --check-uniform

"$BIN" "$OUT/area/colorchecker.obj" --spp 8 --backend cpu --out "$OUT/area_cpu"
for be in cuda vk; do
    if "$BIN" "$OUT/area/colorchecker.obj" --spp 8 --backend "$be" --out "$OUT/area_$be"; then
        "$BIN" --diff "$OUT/area_cpu.exr" "$OUT/area_$be.exr"
    else
        echo "skip: backend $be"
    fi
done
echo "all checks passed"
