#!/usr/bin/env bash
# Regenerate spt_shade.spv.h, spt_shade_lb.spv.h (opaque LightBSDF surfaces),
# spt_shade_glass.spv.h (glass and the other lobes) and spt_graph.spv.h. All are committed, so builds need no shader compiler.
set -euo pipefail
cd "$(dirname "$0")"
gen=../../../scripts/compact_shader.sh
"$gen" spt_shade.comp spt_shade_spv spt_shade.spv.h
"$gen" spt_shade.comp spt_shade_lb_spv spt_shade_lb.spv.h -DSPT_LB=1
"$gen" spt_shade.comp spt_shade_glass_spv spt_shade_glass.spv.h -DSPT_LB=2
"$gen" spt_graph.comp spt_graph_spv spt_graph.spv.h
