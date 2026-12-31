# CMakeLists.txt for mtlxrender - C11 MaterialX path tracer.
# Standalone: `cmake -S . -B build && cmake --build build -j`.
cmake_minimum_required(VERSION 3.13)
project(mtlxrender LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(LIGHTRT_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
set(DEPS ${CMAKE_CURRENT_SOURCE_DIR}/deps)
set(TINYEXR ${DEPS}/tinyexr)

file(GLOB TINYEXR_SRC ${TINYEXR}/src/*.c)
file(GLOB TINYVDB_SRC ${DEPS}/tinyvdb/*.c)

# First-party sources (full warnings).
set(APP_SRC
    main.c pathtrace.c pathtrace_spec.c bsdf_spec.c wavelength_sampler.c spectrum_fit.c spectrum_parse.c spectral_texture.c bsdf.c env.c framebuffer.c color.c
    gltf_load.c mesh_build.c obj_load.c mtlx_xml.c mtlx_doc.c mtlx_eval.c
    material_bind.c texture.c vdb_volume.c vdb_material.c)
# Third-party sources (compiled quietly).
set(TP_SRC
    third_party_impl.c
    ${LIGHTRT_ROOT}/lightrt_c_tri.c
    ${DEPS}/tiny_gltf_v3.c
    ${TINYEXR_SRC}
    ${TINYVDB_SRC})

# Keep the standalone CMake product in sync with the verified backend used by
# the Makefile and the LightUSD integration. These schedules require strict FP.
set(VERIFIED_SRC verified_float.c verified_math.c verified_eval.c
    verified_bounds.c verified_ranges.c verified_fixed.c verified_normal.c verified_direction.c verified_single_power.c verified_local_geometry.c verified_vndf.c passive_film.c)
add_executable(mtlxrender ${APP_SRC} ${TP_SRC} ${VERIFIED_SRC})
if(MSVC)
    set_source_files_properties(${VERIFIED_SRC} PROPERTIES COMPILE_OPTIONS "/fp:strict")
else()
    set_source_files_properties(${VERIFIED_SRC} PROPERTIES
        COMPILE_OPTIONS "-fno-fast-math;-frounding-math;-ffp-contract=off")
endif()
target_include_directories(mtlxrender PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${LIGHTRT_ROOT} ${DEPS} ${DEPS}/tinyvdb ${TINYEXR}/include)
target_compile_definitions(mtlxrender PRIVATE
    _POSIX_C_SOURCE=200809L TINYGLTF3_ENABLE_FS EXR_NO_ZSTD EXR_USE_THREADS TINYVDB_NO_ZSTD)

# SIMD for the C triangle BVH (optional; scalar fallback otherwise).
include(CheckCCompilerFlag)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "(x86_64|amd64|AMD64)")
    check_c_compiler_flag(-msse4.1 HAS_SSE41)
    check_c_compiler_flag(-mavx2 HAS_AVX2)
    if(HAS_SSE41)
        target_compile_options(mtlxrender PRIVATE -msse4.1)
    endif()
    if(HAS_AVX2)
        target_compile_options(mtlxrender PRIVATE -mavx2 -mfma)
    endif()
endif()

# Quiet warnings for vendored third-party translation units.
set_source_files_properties(${TP_SRC} PROPERTIES COMPILE_OPTIONS "-w")
set_source_files_properties(${APP_SRC} PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")
# The spectral skin kernel in pathtrace_spec.c carries proved binary32 error bounds
# (materialx-conformance LightBsdfSkinCompiled*) that model unfused rounding; GNU mode with
# -mfma would contract it, so keep it unfused as the -std=c11 Makefile build does.
set_source_files_properties(pathtrace_spec.c PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-ffp-contract=off")

set(APP_VK_SRC raytracer.c pathtrace_wf.c raytracer_vk.c spectral_vk.c)
target_sources(mtlxrender PRIVATE ${APP_VK_SRC})
set_source_files_properties(${APP_VK_SRC} PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra")

# MTLXRENDER_VK: build mtlxrender's Vulkan GPU-traced backend (--backend vk /
# --gpu-validate). Runtime dlopen of libvulkan; no Vulkan SDK / find_package.
option(MTLXRENDER_VK "Build mtlxrender with the Vulkan GPU-traced backend" OFF)
if(MTLXRENDER_VK)
    target_sources(mtlxrender PRIVATE
        ${LIGHTRT_ROOT}/lightrt_vkew.c ${LIGHTRT_ROOT}/lightrt_c_vk.c
        ${LIGHTRT_ROOT}/lightrt_c_subd.c)
    set_source_files_properties(
        ${LIGHTRT_ROOT}/lightrt_vkew.c ${LIGHTRT_ROOT}/lightrt_c_vk.c
        ${LIGHTRT_ROOT}/lightrt_c_subd.c
        PROPERTIES COMPILE_OPTIONS "-w")
    target_compile_definitions(mtlxrender PRIVATE MTLX_HAVE_VK)
    target_link_libraries(mtlxrender PRIVATE ${CMAKE_DL_LIBS})
endif()

find_package(Threads REQUIRED)
target_link_libraries(mtlxrender PRIVATE Threads::Threads m)

# MaterialX -> GPU shading bridge (Vulkan compute). Opt-in; runtime dlopen of
# libvulkan via lightrt_vkew (no Vulkan SDK / find_package(Vulkan) needed).
option(MTLXVK "Build the MaterialX->GPU (Vulkan) shading bridge" ON)
if(MTLXVK)
    add_executable(mtlxvk
        mtlxvk.c mtlx_doc.c mtlx_xml.c mtlx_eval.c texture.c color.c
        third_party_impl.c
        ${LIGHTRT_ROOT}/lightrt_c_tri.c
        ${LIGHTRT_ROOT}/lightrt_vkew.c
        ${LIGHTRT_ROOT}/lightrt_c_vk.c
        ${LIGHTRT_ROOT}/lightrt_c_subd.c)
    target_include_directories(mtlxvk PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${LIGHTRT_ROOT} ${DEPS})
    target_compile_definitions(mtlxvk PRIVATE _POSIX_C_SOURCE=200809L)
    set_source_files_properties(
        third_party_impl.c ${LIGHTRT_ROOT}/lightrt_c_tri.c
        ${LIGHTRT_ROOT}/lightrt_vkew.c ${LIGHTRT_ROOT}/lightrt_c_vk.c
        ${LIGHTRT_ROOT}/lightrt_c_subd.c
        PROPERTIES COMPILE_OPTIONS "-w")
    if(HAS_SSE41)
        set_source_files_properties(${LIGHTRT_ROOT}/lightrt_c_tri.c
            PROPERTIES COMPILE_OPTIONS "-w;-msse4.1")
    endif()
    target_link_libraries(mtlxvk PRIVATE m ${CMAKE_DL_LIBS})
endif()

# Per-node numeric ground-truth tests.
enable_testing()
add_executable(node_truth
    tests/node_truth.c mtlx_doc.c mtlx_xml.c mtlx_eval.c texture.c color.c third_party_impl.c)
target_include_directories(node_truth PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${LIGHTRT_ROOT} ${DEPS})
target_compile_definitions(node_truth PRIVATE _POSIX_C_SOURCE=200809L)
set_source_files_properties(third_party_impl.c PROPERTIES COMPILE_OPTIONS "-w")
target_link_libraries(node_truth PRIVATE m)
add_test(NAME node_truth COMMAND node_truth)
add_executable(volume_lobes tests/volume_lobes.c tests/texture_stub.c
    mtlx_doc.c mtlx_xml.c mtlx_eval.c color.c)
target_include_directories(volume_lobes PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(volume_lobes PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(volume_lobes PRIVATE m)
add_test(NAME volume_lobes COMMAND volume_lobes)

add_executable(pixel_filter tests/pixel_filter.c)
target_include_directories(pixel_filter PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${LIGHTRT_ROOT} ${DEPS} ${DEPS}/tinyvdb ${TINYEXR}/include)
target_link_libraries(pixel_filter PRIVATE m)
add_test(NAME pixel_filter COMMAND pixel_filter)

add_executable(lightbsdf_response tests/lightbsdf_response.c)
add_executable(lightbsdf_furnace tests/lightbsdf_furnace.c)
add_executable(lightbsdf_kernel_test tests/lightbsdf_kernel_test.c)
add_executable(lightbsdf_film_test tests/lightbsdf_film_test.c)
add_executable(lightbsdf_spectral_test tests/lightbsdf_spectral_test.c)
add_executable(lightbsdf_skin_test tests/lightbsdf_skin_test.c)
# Spectral ColorChecker: coefficient texture -> lbs_eval -> XYZ under CIE illuminants.
add_executable(spectral_checker spectral_checker.c ${TINYEXR_SRC})
target_include_directories(spectral_checker PRIVATE ${TINYEXR}/include ${TINYEXR}/src)
target_compile_definitions(spectral_checker PRIVATE EXR_NO_JPH EXR_NO_ZSTD)
target_compile_options(spectral_checker PRIVATE -ffp-contract=off)
target_link_libraries(spectral_checker PRIVATE m)
# Spectral path tracer end to end (links the renderer minus main.c).
set(APP_LIB_SRC ${APP_SRC} ${APP_VK_SRC})
list(REMOVE_ITEM APP_LIB_SRC main.c)
add_executable(spectral_render_test tests/spectral_render_test.c ${APP_LIB_SRC} ${TP_SRC} ${VERIFIED_SRC})
target_include_directories(spectral_render_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${LIGHTRT_ROOT} ${DEPS} ${DEPS}/tinyvdb ${TINYEXR}/include ${TINYEXR}/src)
target_compile_definitions(spectral_render_test PRIVATE _POSIX_C_SOURCE=200809L TINYGLTF3_ENABLE_FS EXR_NO_ZSTD EXR_USE_THREADS TINYVDB_NO_ZSTD)
target_compile_options(spectral_render_test PRIVATE $<$<BOOL:${HAS_SSE41}>:-msse4.1> $<$<BOOL:${HAS_AVX2}>:-mavx2> $<$<BOOL:${HAS_AVX2}>:-mfma>)
target_link_libraries(spectral_render_test PRIVATE Threads::Threads m)
add_test(NAME spectral_render_test COMMAND spectral_render_test ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/colorchecker_spectral)

# CPU spectral reference (pathtrace_spec.c) vs the Vulkan spectral path tracer
# (trace_materialx_path.comp + lightbsdf_spectral.glsl through lightrt_c_vk.c): the same
# sphere, camera, dome, illuminant table, wavelength CDF and LightBSDF material, compared in
# linear radiance over a central disc. Skips without a Vulkan ray-query device.
add_executable(spectral_gpu_equiv_test
    tests/spectral_gpu_equiv_test.c ${APP_LIB_SRC} ${TP_SRC} ${VERIFIED_SRC}
    ${LIGHTRT_ROOT}/lightrt_vkew.c ${LIGHTRT_ROOT}/lightrt_c_vk.c
    ${LIGHTRT_ROOT}/lightrt_c_subd.c)
target_include_directories(spectral_gpu_equiv_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${LIGHTRT_ROOT} ${DEPS} ${DEPS}/tinyvdb ${TINYEXR}/include ${TINYEXR}/src)
target_compile_definitions(spectral_gpu_equiv_test PRIVATE
    _POSIX_C_SOURCE=200809L TINYGLTF3_ENABLE_FS EXR_NO_ZSTD EXR_USE_THREADS TINYVDB_NO_ZSTD)
target_compile_options(spectral_gpu_equiv_test PRIVATE
    $<$<BOOL:${HAS_SSE41}>:-msse4.1> $<$<BOOL:${HAS_AVX2}>:-mavx2> $<$<BOOL:${HAS_AVX2}>:-mfma>)
target_link_libraries(spectral_gpu_equiv_test PRIVATE Threads::Threads m ${CMAKE_DL_LIBS})
add_test(NAME spectral_gpu_equiv_test COMMAND spectral_gpu_equiv_test ${CMAKE_CURRENT_BINARY_DIR})

# Normals of rotated and scaled glTF nodes.
add_executable(gltf_normals tests/gltf_normals.c gltf_load.c mesh_build.c deps/tiny_gltf_v3.c
    ${LIGHTRT_ROOT}/lightrt_c_tri.c ${LIGHTRT_ROOT}/lightrt_c.c)
target_include_directories(gltf_normals PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${LIGHTRT_ROOT} ${DEPS})
target_compile_definitions(gltf_normals PRIVATE _POSIX_C_SOURCE=200809L TINYGLTF3_ENABLE_FS)
target_link_libraries(gltf_normals PRIVATE Threads::Threads m)
add_test(NAME gltf_normals COMMAND gltf_normals ${CMAKE_CURRENT_BINARY_DIR})

# Adaptive spectra: knot curves vs the cosine series on peaky and measured spectra.
add_executable(spectrum_var_test tests/spectrum_var_test.c spectrum_fit.c spectrum_parse.c ${TINYEXR_SRC})
target_include_directories(spectrum_var_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${TINYEXR}/include ${TINYEXR}/src)
target_compile_definitions(spectrum_var_test PRIVATE EXR_NO_JPH EXR_NO_ZSTD)
target_compile_options(spectrum_var_test PRIVATE -ffp-contract=off)
target_link_libraries(spectrum_var_test PRIVATE m)
add_test(NAME spectrum_var_test COMMAND spectrum_var_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/colorchecker_spectral)
add_test(NAME spectral_checker COMMAND spectral_checker ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/colorchecker_spectral)
# The texture LightUSD's Tydra builds from a stage that references 1.DS.exr (tests/data/
# patch1_1DS.spdtex, written by lusd-spectral-export) must equal this tool's own fit and render
# to the measured colour.
add_test(NAME spectral_checker_tydra COMMAND spectral_checker --spdtex
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/patch1_1DS.spdtex
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/colorchecker_spectral/1.DS.exr)
# Same texture under the light that stage authored (lusd-spectral-export writes light.txt:
# illuminantPreset = "blackbody", colorTemperature = 2700).
add_test(NAME spectral_checker_tydra_light COMMAND spectral_checker --spdtex
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/patch1_1DS.spdtex
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/data/colorchecker_spectral/1.DS.exr --light blackbody:2700)
add_executable(lightbsdf_bind tests/lightbsdf_bind.c tests/texture_stub.c
    bsdf.c mtlx_doc.c mtlx_xml.c mtlx_eval.c color.c)
add_executable(skin_exhaustive tests/skin_exhaustive.c)
target_include_directories(skin_exhaustive PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(NOT MSVC)
    target_compile_options(skin_exhaustive PRIVATE -ffp-contract=off)
    target_link_libraries(skin_exhaustive PRIVATE m)
endif()
add_test(NAME skin_exhaustive COMMAND skin_exhaustive)

foreach(t lightbsdf_response lightbsdf_furnace lightbsdf_kernel_test lightbsdf_film_test lightbsdf_spectral_test lightbsdf_skin_test lightbsdf_bind)
    target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(${t} PRIVATE _POSIX_C_SOURCE=200809L)
    target_link_libraries(${t} PRIVATE m)
    if(NOT MSVC)
        target_compile_options(${t} PRIVATE -ffp-contract=off)
    endif()
    add_test(NAME ${t} COMMAND ${t})
endforeach()

add_executable(eon_response tests/eon_response.c bsdf.c)
target_include_directories(eon_response PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(eon_response PRIVATE m)
add_test(NAME eon_response COMMAND eon_response)

add_executable(rough_diffuse tests/rough_diffuse.c bsdf.c)
target_include_directories(rough_diffuse PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(rough_diffuse PRIVATE m)
add_test(NAME rough_diffuse COMMAND rough_diffuse)

add_executable(diffuse_mixture tests/diffuse_mixture.c tests/texture_stub.c mtlx_doc.c mtlx_xml.c mtlx_eval.c color.c bsdf.c)
target_include_directories(diffuse_mixture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(diffuse_mixture PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(diffuse_mixture PRIVATE m)
add_test(NAME diffuse_mixture COMMAND diffuse_mixture)

add_executable(sheen_mixture tests/sheen_mixture.c tests/texture_stub.c mtlx_doc.c mtlx_xml.c mtlx_eval.c color.c bsdf.c)
target_include_directories(sheen_mixture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(sheen_mixture PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(sheen_mixture PRIVATE m)
add_test(NAME sheen_mixture COMMAND sheen_mixture)

# End-to-end coverage of view-dependent shading in both CPU integrators.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME conductor_anisotropic_render
        COMMAND ${CMAKE_COMMAND} -E env MTLXRENDER_BINARY=$<TARGET_FILE:mtlxrender>
                ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/conductor_anisotropic_render.py)
    add_test(NAME viewdirection_render
        COMMAND ${CMAKE_COMMAND} -E env MTLXRENDER_BINARY=$<TARGET_FILE:mtlxrender>
                ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/viewdirection_render.py)
    # CPU vs Vulkan spectral path tracer through the CLI (--spectral --backend vk);
    # skips when the binary has no Vulkan ray-query device.
    add_test(NAME spectral_cli_vk
        COMMAND ${CMAKE_COMMAND} -E env MTLXRENDER_BINARY=$<TARGET_FILE:mtlxrender>
                ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/spectral_cli_vk.py)
endif()

add_executable(conductor_response tests/conductor_response.c bsdf.c)
target_include_directories(conductor_response PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(conductor_response PRIVATE m)
add_test(NAME conductor_response COMMAND conductor_response)

add_executable(conductor_mixture tests/conductor_mixture.c tests/texture_stub.c mtlx_doc.c mtlx_xml.c mtlx_eval.c color.c bsdf.c)
target_include_directories(conductor_mixture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(conductor_mixture PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(conductor_mixture PRIVATE m)
add_test(NAME conductor_mixture COMMAND conductor_mixture)

add_executable(cert_energy tests/cert_energy.c bsdf.c)
target_include_directories(cert_energy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(cert_energy PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(cert_energy PRIVATE m)
add_test(NAME cert_energy COMMAND cert_energy)

add_executable(film_energy tests/film_energy.c bsdf.c passive_film.c)
target_include_directories(film_energy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(film_energy PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(film_energy PRIVATE m)
add_test(NAME film_energy COMMAND film_energy)

add_executable(interior_energy tests/interior_energy.c bsdf.c)
target_include_directories(interior_energy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(interior_energy PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(interior_energy PRIVATE m)
add_test(NAME interior_energy COMMAND interior_energy)

add_executable(conservative_sweep tests/conservative_sweep.c bsdf.c)
target_include_directories(conservative_sweep PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(conservative_sweep PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(conservative_sweep PRIVATE m)
add_test(NAME conservative_sweep COMMAND conservative_sweep)
set_tests_properties(conservative_sweep PROPERTIES TIMEOUT 600)

add_executable(f32_lobe_error tests/f32_lobe_error.c bsdf.c)
target_include_directories(f32_lobe_error PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(f32_lobe_error PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(f32_lobe_error PRIVATE m)
add_test(NAME f32_lobe_error COMMAND f32_lobe_error)

# EXT-001 certified-weight kernel (header-only; standalone prototype vectors).
add_executable(certified_bsdf_test tests/certified_bsdf_test.c bsdf.c certified_bsdf.c)
target_include_directories(certified_bsdf_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(certified_bsdf_test PRIVATE _POSIX_C_SOURCE=200809L)
target_link_libraries(certified_bsdf_test PRIVATE m)
add_test(NAME certified_bsdf_test COMMAND certified_bsdf_test)

# Special values (NaN, infinities, signed zero, flags) of the verified binary32 ops
# versus verif/lean/MtlxSpec/Binary32Special.lean.
add_executable(vf_special tests/vf_special.c verified_float.c)
target_include_directories(vf_special PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(NOT MSVC)
    set_source_files_properties(tests/vf_special.c PROPERTIES
        COMPILE_OPTIONS "-fno-fast-math;-frounding-math;-ffp-contract=off")
endif()
target_link_libraries(vf_special PRIVATE m)
add_test(NAME vf_special COMMAND vf_special)
set_tests_properties(vf_special PROPERTIES SKIP_RETURN_CODE 77)
