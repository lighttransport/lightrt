#!/usr/bin/env bash
# run_checks.sh - build the ColorChecker scenes and run spectral_pt's checks.
#
#   TINYEXR_DIR=... PHYSLIGHT_DIR=... ./run_checks.sh [build-dir-with-binary]
#
# 1. analytic: uniform emitter, patch radiance == rho * Le (rel RMS < 2 %)
#    on the CPU and on each GPU shading backend (cuda, vk)
# 2. backends: CPU vs cuda, vk, cuda-trace, vk-trace with the same seed
#    (rel RMSE < 1e-2); a backend that is not built or has no device is
#    reported and skipped.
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
for be in cuda vk; do
    if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 4 --w 8 --h 8 --backend "$be" \
        --out "$OUT/probe_$be" >/dev/null 2>&1; then
        "$BIN" "$OUT/uniform/colorchecker.obj" --spp 64 --backend "$be" \
            --out "$OUT/uniform_$be" --check-uniform
    else
        echo "skip: backend $be"
    fi
done

"$BIN" "$OUT/area/colorchecker.obj" --spp 8 --backend cpu --out "$OUT/area_cpu"
for be in cuda vk cuda-trace vk-trace; do
    if "$BIN" "$OUT/area/colorchecker.obj" --spp 8 --backend "$be" --out "$OUT/area_$be"; then
        "$BIN" --diff "$OUT/area_cpu.exr" "$OUT/area_$be.exr"
    else
        echo "skip: backend $be"
    fi
done
# 3. sun and sky (Prague Sky Model), if sky/fetch_prague.sh has run: a bare
#    ground must reflect a/pi (E_sky + E_sun) on every backend (rel RMS < 1 %)
BAKE="$(dirname "$BIN")/bake_sky"
[ -x "$BAKE" ] || BAKE="$HERE/build/bake_sky"
DAT="$HERE/sky/deps/PragueSkyModelDatasetGround.dat"
if [ -x "$BAKE" ] && [ -f "$DAT" ]; then
    python3 "$GEN" --tinyexr "$TINYEXR_DIR" --physlight "$PHYSLIGHT_DIR" --out "$OUT/ground" \
        --sunsky --ground-only
    "$BAKE" --dataset "$DAT" --out "$OUT/ground" --elevation 45 --azimuth 0 \
        --env-name colorchecker.env
    for be in cpu cuda vk; do
        if "$BIN" "$OUT/ground/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            "$BIN" "$OUT/ground/colorchecker.obj" --w 320 --h 320 --spp 64 --backend "$be" \
                --out "$OUT/ground_$be" --check-sunsky
        else
            echo "skip: backend $be"
        fi
    done
else
    echo "skip: sun-sky check (run sky/fetch_prague.sh and make sky)"
fi
# 4. subsurface random walk: a thick slab of an index-matched isotropic medium
#    (albedo 0.5 .. 0.995 across the spectrum) under a constant sky must
#    return 1 - H(1) sqrt(1 - a) (Chandrasekhar) on every backend (< 1 % RMS)
SKIN_MTL="$(dirname "$BIN")/skin_mtl"
[ -x "$SKIN_MTL" ] || SKIN_MTL="$HERE/build/skin_mtl"
if [ -x "$SKIN_MTL" ]; then
    python3 "$HERE/scripts/make_skin_scene.py" --out "$OUT/sss" --check-exact \
        --skin-mtl "$SKIN_MTL"
    for be in cpu cuda vk; do
        if "$BIN" "$OUT/sss/skin.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            "$BIN" "$OUT/sss/skin.obj" --w 96 --h 96 --spp 128 --depth 4096 --backend "$be" \
                --out "$OUT/sss_$be" --check-sss
        else
            echo "skip: backend $be"
        fi
    done
else
    echo "skip: subsurface check (make skin)"
fi
# 5. skin medium: a 40 cm skin slab under a constant sky must return
#    F(0) + the skin model's closed-form albedo (rel RMS < 10 %)
if [ -x "$SKIN_MTL" ]; then
    python3 "$HERE/scripts/make_skin_scene.py" --out "$OUT/sss_skin" --check \
        --skin-mtl "$SKIN_MTL"
    for be in cpu cuda vk; do
        if "$BIN" "$OUT/sss_skin/skin.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            "$BIN" "$OUT/sss_skin/skin.obj" --w 96 --h 96 --spp 128 --depth 4096 \
                --backend "$be" --out "$OUT/sss_skin_$be" --check-sss
        else
            echo "skip: backend $be"
        fi
    done
else
    echo "skip: skin-medium check (make skin)"
fi
# 6. mapped skin boundary layer: a varying 8x8 boundary map and the sampled
#    texels' inline spectra must render the same image on every backend, and
#    so must a diffuse quad with interpolated UVs over the whole texture
#    (rel RMSE < 1e-6)
SKIN_MAPS="$(dirname "$BIN")/skin_maps"
[ -x "$SKIN_MAPS" ] || SKIN_MAPS="$HERE/build/skin_maps"
if [ -x "$SKIN_MAPS" ]; then
    python3 "$HERE/scripts/make_skin_scene.py" --out "$OUT/sss_map" --check-map \
        --skin-maps "$SKIN_MAPS"
    for be in cpu cuda vk; do
        if "$BIN" "$OUT/sss_map/mapped/skin.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            "$BIN" "$OUT/sss_map/mapped/skin.obj" --w 64 --h 64 --spp 16 --depth 4096 \
                --backend "$be" --out "$OUT/map_$be"
            "$BIN" "$OUT/sss_map/inline/skin.obj" --w 64 --h 64 --spp 16 --depth 4096 \
                --backend "$be" --out "$OUT/inline_$be"
            "$BIN" --diff "$OUT/map_$be.exr" "$OUT/inline_$be.exr" 1e-6
            "$BIN" "$OUT/sss_map/uv_mapped/skin.obj" --w 64 --h 64 --spp 16 \
                --depth 4096 --backend "$be" --out "$OUT/uv_map_$be"
            "$BIN" "$OUT/sss_map/uv_inline/skin.obj" --w 64 --h 64 --spp 16 \
                --depth 4096 --backend "$be" --out "$OUT/uv_inline_$be"
            "$BIN" --diff "$OUT/uv_map_$be.exr" "$OUT/uv_inline_$be.exr" 1e-6
        else
            echo "skip: backend $be"
        fi
    done
else
    echo "skip: mapped boundary check (make skin)"
fi
# 7. constant boundary map: one slab whose UVs span a constant 8x8 map must
#    render the same image as the slab with that colour's layer inline
#    (rel RMSE < 1e-6)
if [ -x "$SKIN_MAPS" ]; then
    python3 "$HERE/scripts/make_skin_scene.py" --out "$OUT/sss_map" --check-map-const \
        --skin-maps "$SKIN_MAPS"
    for be in cpu cuda vk; do
        if "$BIN" "$OUT/sss_map/const_mapped/skin.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            for k in mapped inline; do
                "$BIN" "$OUT/sss_map/const_$k/skin.obj" --w 64 --h 64 --spp 16 --depth 4096 \
                    --backend "$be" --out "$OUT/const_${k}_$be"
            done
            "$BIN" --diff "$OUT/const_mapped_$be.exr" "$OUT/const_inline_$be.exr" 1e-6
        else
            echo "skip: backend $be"
        fi
    done
else
    echo "skip: constant boundary map check (make skin)"
fi
# 8. shading normals: a tessellated Lambertian sphere under the sun alone must
#    follow cos(theta) of the true normal with its vn normals (rel RMS < 1 %),
#    and the same sphere without vn (flat facets) must fail that check
python3 "$HERE/scripts/make_sphere_scene.py" --out "$OUT/sphere"
python3 "$HERE/scripts/make_sphere_scene.py" --out "$OUT/sphere_flat" --flat
for be in cpu cuda vk; do
    if "$BIN" "$OUT/sphere/sphere.obj" --spp 1 --w 8 --h 8 --backend "$be" \
        --out "$OUT/probe_$be" >/dev/null 2>&1; then
        "$BIN" "$OUT/sphere/sphere.obj" --w 128 --h 128 --spp 64 --backend "$be" \
            --out "$OUT/sphere_$be" --check-normals
        if "$BIN" "$OUT/sphere_flat/sphere.obj" --w 128 --h 128 --spp 64 --backend "$be" \
            --out "$OUT/sphere_flat_$be" --check-normals; then
            echo "FAIL: flat-faceted sphere passed --check-normals on $be (vn unused?)"
            exit 1
        fi
    else
        echo "skip: backend $be"
    fi
done
# 9. rough skin reflection: a slab of a purely absorbing medium (Ni 1.4) with
#    Pr 0.55 under a constant sky returns only its GGX reflection, whose
#    directional albedo main.c integrates (< 1 % RMS): NEE, BSDF sampling and
#    their MIS at the rough boundary
if [ -x "$SKIN_MTL" ]; then
    python3 "$HERE/scripts/make_skin_scene.py" --out "$OUT/sss_rough" --check-rough 0.55 \
        --skin-mtl "$SKIN_MTL"
    for be in cpu cuda vk; do
        if "$BIN" "$OUT/sss_rough/skin.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            "$BIN" "$OUT/sss_rough/skin.obj" --w 96 --h 96 --spp 128 --depth 4096 \
                --backend "$be" --out "$OUT/sss_rough_$be" --check-sss
        else
            echo "skip: backend $be"
        fi
    done
else
    echo "skip: rough reflection check (make skin)"
fi
# 10. rough furnace: a closed cube of a lossless medium (Ni 1.4) under a
#    constant sky returns the sky. Rough (Pr 0.55) and smooth must agree on
#    the mean to 1.5e-3: the rough lobe's reflection plus the transmission it
#    leaves (1 - its albedo table) conserves energy. The smooth render is
#    exact; the rough one has a seed-to-seed spread of about 4e-4 at 256 spp
#    (mean 1.0002 over seeds), so the limit is about 3 sigma; it catches the
#    0.3 % loss of an unbalanced lobe
python3 "$HERE/scripts/make_skin_scene.py" --out "$OUT/furnace_smooth" --check-furnace 0
python3 "$HERE/scripts/make_skin_scene.py" --out "$OUT/furnace_rough" --check-furnace 0.55
for be in cpu cuda vk; do
    if "$BIN" "$OUT/furnace_smooth/skin.obj" --spp 1 --w 8 --h 8 --backend "$be" \
        --out "$OUT/probe_$be" >/dev/null 2>&1; then
        for r in smooth rough; do
            "$BIN" "$OUT/furnace_$r/skin.obj" --w 64 --h 64 --spp 256 --depth 4096 \
                --backend "$be" --out "$OUT/furnace_${r}_$be" --check-sss
        done
        ratio=$("$BIN" --diff "$OUT/furnace_rough_$be.exr" "$OUT/furnace_smooth_$be.exr" 1 |
            sed -n 's/.*mean ratio \([0-9.]*\).*/\1/p')
        if ! awk -v r="$ratio" 'BEGIN { exit !(r > 0.9985 && r < 1.0015) }'; then
            echo "FAIL: rough furnace ($be): mean ratio rough/smooth $ratio"
            exit 1
        fi
        echo "rough furnace ($be): mean ratio rough/smooth $ratio"
    else
        echo "skip: backend $be"
    fi
done
# 11. fine colour detail: 1- and 3-texel dark stripes in a skin_maps
#    --texel-mm map keep the contrast of uniform maps (scripts/check_map_detail.py)
if [ -x "$SKIN_MAPS" ]; then
    be=cpu
    "$BIN" "$OUT/furnace_smooth/skin.obj" --spp 1 --w 8 --h 8 --backend cuda \
        --out "$OUT/probe_cuda" >/dev/null 2>&1 && be=cuda
    python3 "$HERE/scripts/check_map_detail.py" --bin "$BIN" --skin-maps "$SKIN_MAPS" \
        --out "$OUT/map_detail" --backend "$be"
else
    echo "skip: map detail check (make skin)"
fi
# 12. head import UV orientation: a synthetic .glb square in the scan's
#    texcoord convention, rendered with a colour map and its vertical flip;
#    the dark half must appear where the map puts it (scripts/check_uv_orientation.py)
if [ -x "$SKIN_MAPS" ] && [ -x "$SKIN_MTL" ]; then
    be=cpu
    "$BIN" "$OUT/furnace_smooth/skin.obj" --spp 1 --w 8 --h 8 --backend cuda \
        --out "$OUT/probe_cuda" >/dev/null 2>&1 && be=cuda
    python3 "$HERE/scripts/check_uv_orientation.py" --bin "$BIN" --skin-mtl "$SKIN_MTL" \
        --skin-maps "$SKIN_MAPS" --out "$OUT/uv" --backend "$be"
else
    echo "skip: UV orientation check (make skin)"
fi
# 13. rough transmission lobe: spt_ggx_refract's weighted samples against
#    Walter's analytic BTDF per (theta, phi) cell (spectral_pt --check-btdf)
"$BIN" --check-btdf
# 14. rough exit direction: light leaving a rough medium must follow the lobe
#    its pdf claims (spectral_pt --check-exit runs the shading kernel)
"$BIN" --check-exit
# 15. reciprocal boundary: swapping view and light leaves the boundary layer's
#    response unchanged (spectral_pt --check-swap)
"$BIN" --check-swap
# 16. LightBSDF surfaces (lb_* keys): one vertex under a varying sky, the
#    light-sampled and the bounce part each against direct integration (within
#    five standard errors + 0.2 %), albedo <= 1, and the sun in a mirror
"$BIN" --check-lb
"$BIN" --check-lobes
# 17. LightBSDF images against mtlxrender --spectral (MTLXRENDER=binary), 1 %
#    on 16x16 blocks, for eight materials on every backend
if [ -x "${MTLXRENDER:-}" ]; then
    for be in cpu cuda vk; do
        if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            python3 "$HERE/scripts/check_lb_mtlx.py" --bin "$BIN" --mtlxrender "$MTLXRENDER" \
                --out "$OUT/lb" --backend "$be"
        fi
    done
else
    echo "skip: 17 (set MTLXRENDER to a mtlxrender binary)"
fi
# 18. LightBSDF surfaces under an area light, a sky map and a sun placed in a
#    mirror direction: cuda and vk against the CPU (rel RMSE < 1e-2)
rm -f "$OUT"/lb_lights/*/cpu.exr
SKY=(); [ -f "$OUT/ground/sky.exr" ] && SKY=(--sky "$OUT/ground/sky.exr")
for be in cuda vk; do
    if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
        --out "$OUT/probe_$be" >/dev/null 2>&1; then
        python3 "$HERE/scripts/check_lb_mtlx.py" --bin "$BIN" --lights --spp 16 --out "$OUT/lb_lights" \
            --backend "$be" "${SKY[@]}"
    fi
done
# 19. material graphs, one node at a time: the Lean node vectors of
#    materialx-conformance on every backend (spectral_pt --check-nodes)
# 20. whole graphs: every parameter of the MaterialX example materials at
#    random surface points against mtlxrender's evaluator, within 1e-5 on the
#    CPU and 1e-3 on the GPUs (MATERIALX_RESOURCES=<MaterialX>/resources)
# 21. images of graph materials against mtlxrender --spectral, on 16x16 blocks
MR="${MATERIALX_RESOURCES:-}"
for be in cpu cuda vk; do
    if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
        --out "$OUT/probe_$be" >/dev/null 2>&1; then
        "$BIN" --check-nodes "$be" 2>/dev/null
        if [ -d "$MR" ]; then
            for m in brass_tiled wood_tiled brick_procedural marble_solid greysphere_calibration onyx_hextiled; do
                "$BIN" --check-graph "$MR/Geometry/shaderball.glb" \
                    "$MR/Materials/Examples/StandardSurface/standard_surface_$m.mtlx" "$be" 2>/dev/null
            done
            for m in StandardSurface/standard_surface_glass StandardSurface/standard_surface_glass_tinted \
                OpenPbr/open_pbr_glass OpenPbr/open_pbr_honey OpenPbr/open_pbr_soapbubble; do
                "$BIN" --check-graph "$MR/Geometry/shaderball.glb" "$MR/Materials/Examples/$m.mtlx" "$be" 2>/dev/null
            done
            "$BIN" --check-graph "$MR/Geometry/boombox.glb" \
                "$MR/Materials/Examples/GltfPbr/gltf_pbr_boombox.mtlx" "$be" 2>/dev/null
            "$BIN" --check-graph "$MR/Geometry/chess_set.glb" \
                "$MR/Materials/Examples/StandardSurface/standard_surface_chess_set.mtlx" "$be" 2>/dev/null
            if [ -x "${MTLXRENDER:-}" ]; then
                python3 "$HERE/scripts/check_mtlx_graph.py" --bin "$BIN" --mtlxrender "$MTLXRENDER" \
                    --resources "$MR" --out "$OUT/graph" --backend "$be" --jobs 7
            fi
        else
            echo "skip: 20, 21 (set MATERIALX_RESOURCES)"
        fi
    fi
done
# 22. glass at its simplest (spectral_pt --check-glass): a constant sky through
#    lossless glass, an absorbing plate, a dispersive prism, and both sides of
#    one vertex against direct integration
# 23. glass images against mtlxrender --spectral --energy-mode conservative, with
#    MaterialX's chess set, on 16x16 blocks; under a lamp and a sun cuda and vk
#    against the CPU (rel RMSE < 1e-2)
rm -f "$OUT"/glass_lights/*/cpu.exr
for be in cpu cuda vk; do
    if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
        --out "$OUT/probe_$be" >/dev/null 2>&1; then
        "$BIN" --check-glass "$be"
        if [ -x "${MTLXRENDER:-}" ]; then
            RES=(); [ -d "$MR" ] && RES=(--resources "$MR")
            python3 "$HERE/scripts/check_glass_mtlx.py" --bin "$BIN" --mtlxrender "$MTLXRENDER" \
                "${RES[@]}" --out "$OUT/glass" --backend "$be" --jobs 4
        fi
        python3 "$HERE/scripts/check_thin_film.py" --bin "$BIN" --out "$OUT/film" --backend "$be"
        python3 "$HERE/scripts/check_film_optics.py" --bin "$BIN" --out "$OUT/optics" --backend "$be"
        python3 "$HERE/scripts/check_nested.py" --bin "$BIN" --out "$OUT/nested" --backend "$be"
        python3 "$HERE/scripts/check_scatter.py" --bin "$BIN" --out "$OUT/scatter" --backend "$be"
        python3 "$HERE/scripts/check_coefficients.py" --bin "$BIN" --out "$OUT/coefficients" --backend "$be"
        [ "$be" = cpu ] || python3 "$HERE/scripts/check_glass_mtlx.py" --bin "$BIN" --lights --spp 64 \
            --out "$OUT/glass_lights" --backend "$be" --jobs 2
    fi
done
# 24. mip levels: less error at few samples, the same image at many
if [ -d "$MR" ]; then
    for be in cpu cuda vk; do
        [ "$be" = cpu ] && ref=1024 || ref=4096
        if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            python3 "$HERE/scripts/check_mipmaps.py" --bin "$BIN" --resources "$MR" --ref-spp "$ref" \
                --out "$OUT/mipmaps" --backend "$be"
        fi
    done
else
    echo "skip: 24 (set MATERIALX_RESOURCES)"
fi
# 25. BSDF graphs against equal surfaces and against the sums of their parts
# 26. textured lamps against lamps made of plain tiles
# 27. mixed and unlit surfaces, USD texture nodes, random colours and hair against equal surfaces
for be in cpu cuda vk; do
    if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
        --out "$OUT/probe_$be" >/dev/null 2>&1; then
        [ "$be" = cpu ] && n=1024 || n=4096
        python3 "$HERE/scripts/check_bsdf_graphs.py" --bin "$BIN" --out "$OUT/bsdf_graphs" --backend "$be" --spp "$n"
        python3 "$HERE/scripts/check_emission.py" --bin "$BIN" --out "$OUT/emission" --backend "$be" --spp 4096
        python3 "$HERE/scripts/check_surface_nodes.py" --bin "$BIN" --out "$OUT/surface_nodes" --backend "$be" --spp 4096
    fi
done
# 28. caustics: light tracing against path tracing (scripts/check_caustics.py)
for be in cpu cuda vk; do
    if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
        --out "$OUT/probe_$be" >/dev/null 2>&1; then
        [ "$be" = cpu ] && n=64 || n=512
        python3 "$HERE/scripts/check_caustics.py" --bin "$BIN" --out "$OUT/caustics" --backend "$be" --spp "$n"
    fi
done
# 29. volumes: scripts/check_volumes.py on OpenVDB's sample files
if [ -f "${LRT_VDB_SAMPLES:-}/smoke.vdb" ]; then
    for be in cpu cuda vk; do
        if "$BIN" "$OUT/uniform/colorchecker.obj" --spp 1 --w 8 --h 8 --backend "$be" \
            --out "$OUT/probe_$be" >/dev/null 2>&1; then
            [ "$be" = cpu ] && n=128 || n=512
            REF=(); [ -x "${MTLXRENDER:-}" ] && REF=(--mtlxrender "$MTLXRENDER")
            python3 "$HERE/scripts/check_volumes.py" --bin "$BIN" --samples "$LRT_VDB_SAMPLES" "${REF[@]}" \
                --out "$OUT/volumes" --backend "$be" --spp "$n"
        fi
    done
else
    echo "skip: 29 (set LRT_VDB_SAMPLES to the folder of OpenVDB's smoke.vdb and fire.vdb)"
fi
echo "all checks passed"
