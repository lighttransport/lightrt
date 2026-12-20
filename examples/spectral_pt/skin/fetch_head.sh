#!/bin/sh
# Fetches the "Infinite" head scan by Lee Perry-Smith (CC BY 3.0, based on a
# work at www.triplegangers.com; see LeePerrySmith_License.txt) from the
# three.js repository into skin/deps/ (git-ignored), with its colour map
# Map-COL.jpg. The scene generator converts it to OBJ.
set -eu
cd "$(dirname "$0")"
mkdir -p deps
base=https://raw.githubusercontent.com/mrdoob/three.js/dev/examples/models/gltf/LeePerrySmith
for f in LeePerrySmith.glb LeePerrySmith_License.txt Map-COL.jpg; do
    [ -f "deps/$f" ] || curl -sSfL -o "deps/$f" "$base/$f"
done
printf '%s\n' "8a4938073ec6c1d0d622e2a97cf54e26  deps/LeePerrySmith.glb" \
    "32f393329ab0f95a343adc46f8ccbd90  deps/Map-COL.jpg" | md5sum -c -
ls -l deps/LeePerrySmith.glb deps/LeePerrySmith_License.txt deps/Map-COL.jpg
