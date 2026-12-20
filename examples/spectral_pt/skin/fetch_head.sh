#!/bin/sh
# Fetches the "Infinite" head scan by Lee Perry-Smith (CC BY 3.0, based on a
# work at www.triplegangers.com; see LeePerrySmith_License.txt) from the
# three.js repository into skin/deps/ (git-ignored). The scene generator
# converts it to OBJ.
set -eu
cd "$(dirname "$0")"
mkdir -p deps
base=https://raw.githubusercontent.com/mrdoob/three.js/dev/examples/models/gltf/LeePerrySmith
for f in LeePerrySmith.glb LeePerrySmith_License.txt; do
    [ -f "deps/$f" ] || curl -sSfL -o "deps/$f" "$base/$f"
done
echo "8a4938073ec6c1d0d622e2a97cf54e26  deps/LeePerrySmith.glb" | md5sum -c -
ls -l deps/LeePerrySmith.glb deps/LeePerrySmith_License.txt
