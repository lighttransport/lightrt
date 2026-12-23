#!/usr/bin/env bash
# Compile a GLSL compute shader to a small C header for committing.
#
# usage: [TARGET_ENV=vulkan1.2] scripts/compact_shader.sh <src.comp> <symbol> <out.spv.h> [glslc args...]
#
# glslc -O and -Os inline every call, which multiplies a shader built from many small
# functions (LightBSDF: 4x), and "0x0000000au, " spends 3.4 bytes of text per byte.
# This cleans up each function but keeps the calls, which the driver inlines itself,
# and writes each word in its shortest form. Needs glslc, spirv-opt and spirv-val.
set -euo pipefail
src=$1 sym=$2 out=$3
shift 3
env=${TARGET_ENV:-vulkan1.1}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${GLSLC:-glslc}" -O0 --target-env="$env" "$@" "$src" -o "$tmp/a.spv"
"${SPIRV_OPT:-spirv-opt}" --target-env="$env" --strip-debug --eliminate-dead-functions --eliminate-local-single-block \
    --eliminate-local-single-store --ssa-rewrite --ccp --eliminate-dead-code-aggressive \
    --simplify-instructions --redundancy-elimination --merge-blocks --eliminate-dead-branches \
    --merge-return --eliminate-dead-code-aggressive --cfg-cleanup --eliminate-dead-functions --eliminate-dead-const --compact-ids \
    "$tmp/a.spv" -o "$tmp/b.spv"
"${SPIRV_VAL:-spirv-val}" --target-env "$env" "$tmp/b.spv"
python3 "$(dirname "$0")/spv_header.py" "$tmp/b.spv" "$sym" "$out" "scripts/compact_shader.sh from $(basename "$src")"
echo "wrote $out ($(stat -c%s "$out") bytes)"
