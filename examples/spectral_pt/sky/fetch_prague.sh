#!/usr/bin/env bash
# Fetch the Prague Sky Model sources (Apache-2.0, github.com/PetrVevoda/pragueskymodel)
# and its ground-level dataset (Apache-2.0, Zenodo record 19140728, 103 MB) into
# sky/deps/ (git-ignored). Run once before `make sky`.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
DEPS="$HERE/deps"
mkdir -p "$DEPS"
if [ ! -f "$DEPS/PragueSkyModel.cpp" ]; then
    TMP="$(mktemp -d)"
    git clone --quiet --depth 1 https://github.com/PetrVevoda/pragueskymodel "$TMP/psm"
    cp "$TMP/psm/src/PragueSkyModel.cpp" "$TMP/psm/src/PragueSkyModel.h" "$TMP/psm/LICENSE.txt" "$DEPS/"
    git -C "$TMP/psm" rev-parse HEAD > "$DEPS/COMMIT"
    rm -r -- "$TMP"
fi
DAT="$DEPS/PragueSkyModelDatasetGround.dat"
if [ ! -f "$DAT" ]; then
    curl -fL -o "$DAT.part" \
        https://zenodo.org/api/records/19140728/files/PragueSkyModelDatasetGround.dat/content
    echo "953864f62c9434269b7f909cdff6c7cd  $DAT.part" | md5sum -c -
    mv "$DAT.part" "$DAT"
fi
echo "Prague Sky Model sources + ground dataset in $DEPS"
