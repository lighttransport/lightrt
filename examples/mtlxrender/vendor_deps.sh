#!/usr/bin/env bash
#
# vendor_deps.sh - fetch the third-party libraries mtlxrender needs into deps/
# (which is git-ignored). Prefers local clones under $HOME/work, falling back to
# fetching from GitHub. Run once before building:
#
#     ./vendor_deps.sh && make
#
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
DEPS="$HERE/deps"
TINYEXR_DST="$DEPS/tinyexr"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

mkdir -p "$DEPS" "$TINYEXR_DST/include" "$TINYEXR_DST/src" \
         "$TINYEXR_DST/tocio/include" "$TINYEXR_DST/tocio/src"

# ---- tinygltf v3 (pure-C loader, branch v3_c) -----------------------------
GLTF_SRC="${TINYGLTF_DIR:-$HOME/work/tinygltf}"
if [ ! -d "$GLTF_SRC/.git" ]; then
    echo "cloning tinygltf..."
    git clone --quiet https://github.com/syoyo/tinygltf "$TMP/tinygltf"
    GLTF_SRC="$TMP/tinygltf"
fi
git -C "$GLTF_SRC" fetch --quiet origin v3_c 2>/dev/null || true
TINYGLTF_REF="${TINYGLTF_REF:-origin/v3_c}" # CI sets a commit
for f in tiny_gltf_v3.c tiny_gltf_v3.h tinygltf_json_c.h stb_image.h stb_image_write.h; do
    git -C "$GLTF_SRC" show "$TINYGLTF_REF:$f" > "$DEPS/$f"
done
echo "vendored tinygltf v3_c -> deps/"

# ---- tinyexr v3 (pure-C EXR + tinycolorio) --------------------------------
# Pinned: later upstream commits add TUs (e.g. exr_math.c) whose headers live
# outside src/ and break the src/*.c glob in Makefile/CMakeLists.txt.
TINYEXR_REF="${TINYEXR_REF:-99fd7e8}"
EXR_REPO="${TINYEXR_DIR:-$HOME/work/tinyexr}"
if [ ! -d "$EXR_REPO/.git" ] || ! git -C "$EXR_REPO" cat-file -e "$TINYEXR_REF^{commit}" 2>/dev/null; then
    echo "cloning tinyexr..."
    git clone --quiet https://github.com/syoyo/tinyexr "$TMP/tinyexr-repo"
    EXR_REPO="$TMP/tinyexr-repo"
fi
EXR_SRC="$TMP/tinyexr"
mkdir -p "$EXR_SRC"
git -C "$EXR_REPO" archive "$TINYEXR_REF" include src sandbox/tocio | tar -x -C "$EXR_SRC"
cp "$EXR_SRC"/include/exr.h "$TINYEXR_DST/include/"
cp "$EXR_SRC"/src/*.c "$EXR_SRC"/src/*.h "$EXR_SRC"/src/*.inc "$TINYEXR_DST/src/" 2>/dev/null || true
cp "$EXR_SRC"/sandbox/tocio/include/*.h "$TINYEXR_DST/tocio/include/" 2>/dev/null || true
cp "$EXR_SRC"/sandbox/tocio/src/*.c "$TINYEXR_DST/tocio/src/" 2>/dev/null || true

# Drop GPU/ZSTD translation units (we build CPU-only, -DEXR_NO_ZSTD).
rm -f "$TINYEXR_DST"/src/exr_gpu_cuda.c \
      "$TINYEXR_DST"/src/exr_vk_vulkan.c \
      "$TINYEXR_DST"/src/exr_zstd.c \
      "$TINYEXR_DST"/src/*.cuh.inc \
      "$TINYEXR_DST"/src/exr_vk_shaders.spv.inc
echo "vendored tinyexr v3 @ $TINYEXR_REF -> deps/tinyexr/"

# ---- tinyvdb (OpenVDB files and brick trees, for --vdb) --------------------
TINYVDB_REF="${TINYVDB_REF:-f432063}"
VDB_REPO="${TINYVDB_DIR:-$HOME/work/tinyvdb}"
if [ ! -d "$VDB_REPO/.git" ] || ! git -C "$VDB_REPO" cat-file -e "$TINYVDB_REF^{commit}" 2>/dev/null; then
    echo "cloning tinyvdb..."
    git clone --quiet https://github.com/syoyo/tinyvdb "$TMP/tinyvdb"
    VDB_REPO="$TMP/tinyvdb"
fi
mkdir -p "$DEPS/tinyvdb"
for f in tinyvdb_bricks.c tinyvdb_volume.c tinyvdb_io.c miniz.c lz4.c tinyvdb_thread.c tinyvdb_tree.c \
         tinyvdb_lifecycle.c tinyvdb_sparse_tree.c tinyvdb_sparse.c tvdb_memory.c tinyvdb_sdf_tree.c \
         lz4.h miniz.h tinyvdb_bricks.h tinyvdb_bricks_device.h tinyvdb_checked.h tinyvdb_io.h tinyvdb_mesh.h \
         tinyvdb_ray.h tinyvdb_sdf_tree.h tinyvdb_sparse.h tinyvdb_sparse_tree.h tinyvdb_stats.h \
         tinyvdb_thread.h tinyvdb_tree.h tinyvdb_tree_internal.h tinyvdb_volume.h tvdb_memory.h; do
    git -C "$VDB_REPO" show "$TINYVDB_REF:src/$f" > "$DEPS/tinyvdb/$f"
done
git -C "$VDB_REPO" show "$TINYVDB_REF:LICENSE" > "$DEPS/tinyvdb/LICENSE" 2>/dev/null || true
echo "vendored tinyvdb @ $TINYVDB_REF -> deps/tinyvdb/"

echo "done. Now run: make    (or cmake -S . -B build && cmake --build build -j)"
