#!/usr/bin/env bash
#
# Regenerate the checked-in SPIR-V C headers from the vk/shaders/*.comp sources.
#
# These headers (vk/shaders/*.spv.h) are committed, so a normal LightRT build
# needs NO shader toolchain — the runtime just hands the embedded uint32_t[]
# array to vkCreateShaderModule. Run this only after editing a .comp or .glsl;
# it needs glslangValidator, glslc, spirv-opt and spirv-val (Vulkan SDK).
#
# Usage:  src/external/lightrt/vk/shaders/compile_shaders.sh
#         GLSLANG=/path/to/glslangValidator vk/shaders/compile_shaders.sh
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
# The .comp sources and committed .spv.h headers live alongside this script.
SH="${SCRIPT_DIR}"

# Prefer the locally built glslang (scripts/setup-and-build-glslang.sh): the
# trace_ray_query shader needs GL_EXT_ray_query, which older system glslang
# (Vulkan SDK < 1.2 / glslang < 11) does not support.
if [[ -z "${GLSLANG:-}" ]]; then
    if [[ -x "${REPO_ROOT}/tools/bin/glslangValidator" ]]; then
        GLSLANG="${REPO_ROOT}/tools/bin/glslangValidator"
    else
        GLSLANG="glslangValidator"
    fi
fi

if ! command -v "${GLSLANG}" >/dev/null 2>&1; then
    echo "error: ${GLSLANG} not found. Run scripts/setup-and-build-glslang.sh," >&2
    echo "       install the Vulkan SDK, or set GLSLANG=..." >&2
    exit 1
fi

# gen <out-basename> <symbol-name> <src-basename> [glslang-args...]
gen() {
    local out="$1" sym="$2" src="$3"
    shift 3
    "${GLSLANG}" -V --target-env vulkan1.2 --vn "${sym}" "$@" \
        -o "${SH}/${out}.spv.h" "${SH}/${src}.comp"
    echo "generated ${SH}/${out}.spv.h  (${sym})"
}

# The same instructions without the debug names, as compact text (a third of the size).
# trace_bvh keeps gen: d3d/shaders/gen_trace_bvh_hlsl.sh reads the 0x words of its header.
# gen_small <out.spv.h> <symbol-name> <src.comp> [glslang-args...]
TMP="$(mktemp -d)"
trap 'rm -rf "${TMP}"' EXIT
gen_small() {
    local out="$1" sym="$2" src="$3"
    shift 3
    "${GLSLANG}" -V --target-env vulkan1.2 "$@" -o "${TMP}/a.spv" "${src}" >/dev/null
    "${SPIRV_OPT:-spirv-opt}" --target-env=vulkan1.2 --strip-debug "${TMP}/a.spv" -o "${TMP}/b.spv"
    python3 "${SH}/../../scripts/spv_header.py" "${TMP}/b.spv" "${sym}" "${out}" \
        "vk/shaders/compile_shaders.sh from $(basename "${src}")"
    echo "generated ${out}  (${sym})"
}

if [[ "${ONLY:-}" != "trace_materialx_path" ]]; then
    gen trace_bvh        trace_bvh_spv        trace_bvh
    gen build_morton     build_morton_spv     build_morton
    gen trace_ray_query  trace_ray_query_spv  trace_ray_query  # needs VK_KHR_ray_query (SPIR-V 1.4)
    # Wide-id variant of the ray-query trace: 5 words/hit with instanceId + prim index
    # stored separately, so instanced scenes past the 32-bit prim_id product still trace.
    gen trace_ray_query_wide trace_ray_query_wide_spv trace_ray_query -DLRT_WIDE_ID
    gen_small "${SH}/shade_analytic.spv.h" shade_analytic_spv "${SH}/shade_analytic.comp" # analytic sphere/box forward shading
    gen_small "${SH}/subd_trace.spv.h" subd_trace_spv "${SH}/subd_trace.comp" # Bezier-clip subd patches, compute BVH
    gen_small "${SH}/subd_trace_rtx.spv.h" subd_trace_rtx_spv "${SH}/subd_trace.comp" -DLRT_SUBD_RTX # ... AABB ray query
fi
# Built from many small functions: keep the calls, which glslang alone does not simplify.
# The module is over the 256 KB header limit, so it continues in an .inc file.
TARGET_ENV=vulkan1.2 SPV_SPLIT=1 bash "${SH}/../../scripts/compact_shader.sh" "${SH}/trace_materialx_path.comp" \
    trace_materialx_path_spv "${SH}/trace_materialx_path.spv.h"

T="${SH}/../../tests"
for t in lightbsdf_vk_test lightbsdf_spectral_vk_test light_hair_vk_test skin_glsl_exhaustive_vk; do
    gen_small "${T}/${t}.spv.h" "${t}_spv" "${T}/${t}.comp" "-I${SH}/../.." "-I${SH}/../../examples/mtlxrender"
done

"${GLSLANG}" -V --target-env vulkan1.2 --vn ribbon_vk_test_spv "-I${SH}/../.." \
    -o "${SH}/../../tests/ribbon_vk_test.spv.h" "${SH}/../../tests/ribbon_vk_test.comp"
python3 "${SH}/../../tests/check_ribbon_glsl.py" --stamp

echo "done."
