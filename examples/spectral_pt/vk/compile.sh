#!/usr/bin/env bash
# Regenerate spt_shade.spv.h, spt_shade_lb.spv.h (opaque LightBSDF surfaces),
# spt_shade_glass.spv.h (glass and the other lobes), the same three for particles
# (spt_light*.spv.h). Large modules include a generated .spv.inc continuation.
# Also regenerate the volumes (spt_volume.spv.h), a check (spt_media_check.spv.h) and spt_graph.spv.h. All are committed, so builds need no shader compiler.
set -euo pipefail
cd "$(dirname "$0")"
gen=../../../scripts/compact_shader.sh
"$gen" spt_shade.comp spt_shade_spv spt_shade.spv.h
SPV_SPLIT=1 "$gen" spt_shade.comp spt_shade_lb_spv spt_shade_lb.spv.h -DSPT_LB=1
SPV_SPLIT=1 "$gen" spt_shade.comp spt_shade_glass_spv spt_shade_glass.spv.h -DSPT_LB=2
"$gen" spt_shade.comp spt_light_spv spt_light.spv.h -DSPT_LIGHT
SPV_SPLIT=1 "$gen" spt_shade.comp spt_light_lb_spv spt_light_lb.spv.h -DSPT_LIGHT -DSPT_LB=1
SPV_SPLIT=1 "$gen" spt_shade.comp spt_light_glass_spv spt_light_glass.spv.h -DSPT_LIGHT -DSPT_LB=2
"$gen" spt_shade.comp spt_volume_spv spt_volume.spv.h -DSPT_VOLUME
"$gen" spt_media_check.comp spt_media_check_spv spt_media_check.spv.h
"$gen" spt_graph.comp spt_graph_spv spt_graph.spv.h
