# CMakeLists.txt for LightRT - Lightweight ray tracing and BVH kernel
# Copyright (c) 2026 Light Transport Entertainment, Inc.
# SPDX-License-Identifier: MIT

cmake_minimum_required(VERSION 3.10)
project(lightrt VERSION 1.0.0 LANGUAGES CXX C)

include(CTest)

# C++17 standard
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# C11 standard (for the pure-C binding lightrt_c.c and its test)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# Visual Studio evaluates target-wide language flags as C++ for mixed targets.
# Apply the C11 atomics opt-in to the C kernel sources directly.
if(CMAKE_C_COMPILER_ID STREQUAL "MSVC")
    set_property(SOURCE lightrt_c.c lightrt_c_tri.c APPEND_STRING
        PROPERTY COMPILE_FLAGS " /experimental:c11atomics")
endif()

# Compiler flags: no RTTI, no exceptions
if(MSVC)
    # Remove default /GR to avoid override warning, keep /EHsc for MSVC
    string(REPLACE "/GR" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /GR-")
    add_definitions(-DNOMINMAX -D_CRT_SECURE_NO_WARNINGS)
else()
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fno-rtti -fno-exceptions")
endif()

# Detect compiler and apply appropriate warning flags
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(STATUS "Using Clang compiler")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Weverything -Werror")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-c++98-compat -Wno-c++98-compat-pedantic -Wno-padded -Wno-unreachable-code -Wno-implicit-int-float-conversion -Wno-unused-macros -Wno-exit-time-destructors -Wno-unknown-warning-option -Wno-global-constructors -Wno-sign-conversion -Wno-shorthand-array-subscript -Wno-shorten-64-to-32 -Wno-double-promotion -Wno-deprecated-copy-with-dtor -Wno-covered-switch-default -Wno-switch -Wno-switch-default -Wno-unsafe-buffer-usage -Wno-implicit-int-conversion -Wno-unused-function -Wno-unused-template -Wno-unused-member-function -Wno-missing-prototypes -Wno-old-style-cast -Wno-undefined-func-template -Wno-shadow")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    message(STATUS "Using GCC compiler")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wall -Wextra -Wpedantic")
else()
    message(STATUS "Using ${CMAKE_CXX_COMPILER_ID} compiler")
endif()

# Optimization flags
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

if(MSVC)
    set(CMAKE_CXX_FLAGS_RELEASE "/O2 /DNDEBUG")
    set(CMAKE_CXX_FLAGS_DEBUG "/Od /Zi /DDEBUG")
else()
    set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
    set(CMAKE_CXX_FLAGS_DEBUG "-O0 -g -DDEBUG")
endif()

# Detect and enable SIMD support
if(CMAKE_SYSTEM_PROCESSOR MATCHES "(x86_64)|(AMD64|amd64)|(^i.86$)")
    message(STATUS "x86/x64 architecture detected")

    include(CheckCXXCompilerFlag)

    if(MSVC)
        # MSVC: SSE2 is default on x64, use /arch: for AVX/AVX2
        if(CMAKE_SIZEOF_VOID_P EQUAL 4)
            # SSE2 flag only needed for 32-bit MSVC
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /arch:SSE2")
            message(STATUS "SSE2 support enabled")
        else()
            message(STATUS "SSE2 support enabled (default on x64)")
        endif()

        if(NOT NO_AVX2)
            check_cxx_compiler_flag("/arch:AVX2" COMPILER_SUPPORTS_AVX2)
            if(COMPILER_SUPPORTS_AVX2)
                set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /arch:AVX2")
                message(STATUS "AVX2 support enabled (includes AVX, FMA, F16C)")
            endif()
        elseif(NOT NO_AVX)
            check_cxx_compiler_flag("/arch:AVX" COMPILER_SUPPORTS_AVX)
            if(COMPILER_SUPPORTS_AVX)
                set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /arch:AVX")
                message(STATUS "AVX support enabled")
            endif()
        endif()
    else()
        # GCC/Clang
        check_cxx_compiler_flag("-msse2" COMPILER_SUPPORTS_SSE2)
        if(COMPILER_SUPPORTS_SSE2)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -msse2")
            message(STATUS "SSE2 support enabled")
        endif()

        check_cxx_compiler_flag("-mavx" COMPILER_SUPPORTS_AVX)
        if(COMPILER_SUPPORTS_AVX AND NOT NO_AVX)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -mavx")
            message(STATUS "AVX support enabled")
        endif()

        check_cxx_compiler_flag("-mavx2" COMPILER_SUPPORTS_AVX2)
        if(COMPILER_SUPPORTS_AVX2 AND NOT NO_AVX2)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -mavx2 -mfma")
            message(STATUS "AVX2 support enabled")
        endif()

        check_cxx_compiler_flag("-mf16c" COMPILER_SUPPORTS_F16C)
        if(COMPILER_SUPPORTS_F16C AND NOT NO_F16C)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -mf16c")
            message(STATUS "F16C support enabled")
        endif()
    endif()

elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)")
    message(STATUS "ARM64 architecture detected")

    if(NOT MSVC)
        # ARM NEON is typically available by default on aarch64
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=armv8-a")
        message(STATUS "ARM NEON support enabled")

        # Check for SVE support
        include(CheckCXXCompilerFlag)
        check_cxx_compiler_flag("-march=armv8-a+sve" COMPILER_SUPPORTS_SVE)
        if(COMPILER_SUPPORTS_SVE AND NOT NO_SVE)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -march=armv8-a+sve")
            message(STATUS "ARM SVE support enabled")
        endif()
    else()
        message(STATUS "ARM NEON support enabled (default on ARM64 MSVC)")
    endif()

elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^arm")
    message(STATUS "ARM32 architecture detected")

    if(NOT MSVC)
        include(CheckCXXCompilerFlag)
        check_cxx_compiler_flag("-mfpu=neon" COMPILER_SUPPORTS_NEON)
        if(COMPILER_SUPPORTS_NEON)
            set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -mfpu=neon")
            message(STATUS "ARM NEON support enabled")
        endif()
    endif()
endif()

# C binding implementation. lightrt_c.c is a standalone pure-C11 implementation
# of the lightrt_c.h API.
option(LIGHTRT_BUILD_FUZZERS
       "Build libFuzzer harnesses for LightRT"
       OFF)

# Library target
add_library(lightrt STATIC
    lightrt.cc
    lightrt.hh
    lightrt_c.c
    lightrt_c.h
    lightrt_c_tri.c
    lightrt_c_tri.h
)

# SIMD flags above are CXX-only; the C11 triangle BVH needs its own C flags or
# it silently builds scalar kernels (lrt_tri_kernel_name() reports which).
include(CheckCCompilerFlag)
set(LIGHTRT_C_TRI_SIMD_FLAGS "")
if(MSVC)
    # MSVC: no extra C flags needed here.
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
    # ARM64: NEON (BVH4) is baseline; +sve enables the A64FX SVE BVH8 path.
    # Fujitsu fcc additionally needs -Nclang (clang mode) for the ACLE
    # intrinsics; pass it via -DCMAKE_C_FLAGS=-Nclang (or use
    # benchmark_c/scripts/build_a64fx.sh). check_c_compiler_flag verifies the
    # active compiler accepts the flag, so this stays correct for gcc/clang too.
    check_c_compiler_flag("-march=armv8.2-a+sve" C_COMPILER_SUPPORTS_SVE)
    if(C_COMPILER_SUPPORTS_SVE AND NOT LIGHTRT_NO_SVE)
        list(APPEND LIGHTRT_C_TRI_SIMD_FLAGS -march=armv8.2-a+sve)
    else()
        check_c_compiler_flag("-march=armv8-a" C_COMPILER_SUPPORTS_ARMV8)
        if(C_COMPILER_SUPPORTS_ARMV8)
            list(APPEND LIGHTRT_C_TRI_SIMD_FLAGS -march=armv8-a)
        endif()
    endif()
else()
    check_c_compiler_flag("-msse4.1" C_COMPILER_SUPPORTS_SSE41)
    if(C_COMPILER_SUPPORTS_SSE41)
        list(APPEND LIGHTRT_C_TRI_SIMD_FLAGS -msse4.1)
    endif()
    check_c_compiler_flag("-mavx2" C_COMPILER_SUPPORTS_AVX2)
    if(C_COMPILER_SUPPORTS_AVX2)
        list(APPEND LIGHTRT_C_TRI_SIMD_FLAGS -mavx2 -mfma)
    endif()
endif()
if(LIGHTRT_C_TRI_SIMD_FLAGS)
    set_source_files_properties(lightrt_c_tri.c PROPERTIES
        COMPILE_OPTIONS "${LIGHTRT_C_TRI_SIMD_FLAGS}")
endif()

target_include_directories(lightrt PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# Example executable
add_executable(lightrt_example
    example.cc
)

target_link_libraries(lightrt_example
    lightrt
)

# Benchmark executable
add_executable(lightrt_benchmark
    benchmark/benchmark.cc
)

target_link_libraries(lightrt_benchmark
    lightrt
)

# Pure-C11 binding self-test (compiles lightrt_c.c directly; no C++ dependency).
if(BUILD_TESTING)
    add_executable(lightrt_c_test lightrt_c.c tests/test_lightrt_c.c)
    if(NOT MSVC)
        target_link_libraries(lightrt_c_test m)
    endif()
    add_test(NAME lightrt_c_test COMMAND lightrt_c_test)

    # fp32 triangle BVH self-test (pure C11, SIMD kernels when available)
    add_executable(lightrt_c_tri_test lightrt_c_tri.c tests/test_lightrt_c_tri.c)
    if(LIGHTRT_C_TRI_SIMD_FLAGS)
        target_compile_options(lightrt_c_tri_test PRIVATE ${LIGHTRT_C_TRI_SIMD_FLAGS})
    endif()
    find_package(Threads QUIET)
    if(Threads_FOUND)
        target_link_libraries(lightrt_c_tri_test Threads::Threads)
    endif()
    if(NOT MSVC)
        target_link_libraries(lightrt_c_tri_test m)
    endif()
    add_test(NAME lightrt_c_tri_test COMMAND lightrt_c_tri_test)

    # Analytic ruled-ribbon curve kernels (bilinear/oriented/ray-facing/cubic)
    add_executable(lightrt_c_ribbon_test lightrt_c_tri.c tests/test_lightrt_c_ribbon.c)
    if(LIGHTRT_C_TRI_SIMD_FLAGS)
        target_compile_options(lightrt_c_ribbon_test PRIVATE ${LIGHTRT_C_TRI_SIMD_FLAGS})
    endif()
    if(Threads_FOUND)
        target_link_libraries(lightrt_c_ribbon_test Threads::Threads)
    endif()
    if(NOT MSVC)
        target_link_libraries(lightrt_c_ribbon_test m)
    endif()
    add_test(NAME lightrt_c_ribbon_test COMMAND lightrt_c_ribbon_test)

    # Borrowed instance placements against copied instances.
    add_executable(lightrt_c_tlas_placements_test lightrt_c_tri.c tests/test_lightrt_c_tlas_placements.c)
    if(LIGHTRT_C_TRI_SIMD_FLAGS)
        target_compile_options(lightrt_c_tlas_placements_test PRIVATE ${LIGHTRT_C_TRI_SIMD_FLAGS})
    endif()
    if(Threads_FOUND)
        target_link_libraries(lightrt_c_tlas_placements_test Threads::Threads)
    endif()
    if(NOT MSVC)
        target_link_libraries(lightrt_c_tlas_placements_test m)
    endif()
    add_test(NAME lightrt_c_tlas_placements_test COMMAND lightrt_c_tlas_placements_test)

    # Render-time cubic spans against the same curves stored as segments.
    add_executable(lightrt_c_cubic_curves_test lightrt_c_tri.c tests/test_lightrt_c_cubic_curves.c)
    if(LIGHTRT_C_TRI_SIMD_FLAGS)
        target_compile_options(lightrt_c_cubic_curves_test PRIVATE ${LIGHTRT_C_TRI_SIMD_FLAGS})
    endif()
    if(Threads_FOUND)
        target_link_libraries(lightrt_c_cubic_curves_test Threads::Threads)
    endif()
    if(NOT MSVC)
        target_link_libraries(lightrt_c_cubic_curves_test m)
    endif()
    add_test(NAME lightrt_c_cubic_curves_test COMMAND lightrt_c_cubic_curves_test)
    if(NOT MSVC)
        # The test makes the polyline itself: same rounding as the SSE kernel.
        target_compile_options(lightrt_c_cubic_curves_test PRIVATE -ffp-contract=off)
    endif()

    # Round curves over a ray's footprint against supersampled hits
    add_executable(lightrt_c_curve_cover_test lightrt_c_tri.c tests/test_lightrt_c_curve_cover.c)
    target_include_directories(lightrt_c_curve_cover_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(LIGHTRT_C_TRI_SIMD_FLAGS)
        target_compile_options(lightrt_c_curve_cover_test PRIVATE ${LIGHTRT_C_TRI_SIMD_FLAGS})
    endif()
    if(Threads_FOUND)
        target_link_libraries(lightrt_c_curve_cover_test Threads::Threads)
    endif()
    if(NOT MSVC)
        target_link_libraries(lightrt_c_curve_cover_test m)
    endif()
    add_test(NAME lightrt_c_curve_cover_test COMMAND lightrt_c_curve_cover_test)

    # Shared CPU/CUDA/HIP ribbon kernel against brute-force references
    add_executable(lightrt_ribbon_kernel_test tests/test_lightrt_ribbon_kernel.c)
    target_include_directories(lightrt_ribbon_kernel_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    if(NOT MSVC)
        target_link_libraries(lightrt_ribbon_kernel_test m)
    endif()
    add_test(NAME lightrt_ribbon_kernel_test COMMAND lightrt_ribbon_kernel_test)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME lightrt_ribbon_glsl_constants COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/check_ribbon_glsl.py)
    endif()

    # Planar-quad + solid-tetra primitive self-test
    add_executable(lightrt_c_quadtetra_test
        lightrt_c_tri.c tests/test_lightrt_c_quadtetra.c)
    if(LIGHTRT_C_TRI_SIMD_FLAGS)
        target_compile_options(lightrt_c_quadtetra_test PRIVATE ${LIGHTRT_C_TRI_SIMD_FLAGS})
    endif()
    if(Threads_FOUND)
        target_link_libraries(lightrt_c_quadtetra_test Threads::Threads)
    endif()
    if(NOT MSVC)
        target_link_libraries(lightrt_c_quadtetra_test m)
    endif()
    add_test(NAME lightrt_c_quadtetra_test COMMAND lightrt_c_quadtetra_test)

    # Parametric surface primitive self-test (bilinear / Bezier / NURBS)
    add_executable(lightrt_c_surfaces_test
        lightrt_c_tri.c tests/test_lightrt_c_surfaces.c)
    if(LIGHTRT_C_TRI_SIMD_FLAGS)
        target_compile_options(lightrt_c_surfaces_test PRIVATE ${LIGHTRT_C_TRI_SIMD_FLAGS})
    endif()
    if(Threads_FOUND)
        target_link_libraries(lightrt_c_surfaces_test Threads::Threads)
    endif()
    if(NOT MSVC)
        target_link_libraries(lightrt_c_surfaces_test m)
    endif()
    add_test(NAME lightrt_c_surfaces_test COMMAND lightrt_c_surfaces_test)

    # C++ broad-phase ray query used by the scene TLAS and non-mesh BLASes.
    add_executable(lightrt_query_ray_test tests/test_query_ray.cc)
    target_link_libraries(lightrt_query_ray_test lightrt)
    add_test(NAME lightrt_query_ray_test COMMAND lightrt_query_ray_test)

    # Spatial AABB/sphere query regression test.
    add_executable(lightrt_spatial_query_test tests/test_spatial_query.cc)
    target_link_libraries(lightrt_spatial_query_test lightrt)
    add_test(NAME lightrt_spatial_query_test COMMAND lightrt_spatial_query_test)

    # Vulkan GPU interop self-test. Skips (exit 0) when no Vulkan device is
    # present, so GPU-less CI stays green.
    if(LIGHTRT_BUILD_VK)
        add_executable(lightrt_c_vk_test
            lightrt_vkew.c lightrt_c_vk.c lightrt_c_tri.c lightrt_c_subd.c
            tests/test_lightrt_c_vk.c)
        target_include_directories(lightrt_c_vk_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        if(LIGHTRT_C_TRI_SIMD_FLAGS)
            set_source_files_properties(lightrt_c_tri.c PROPERTIES
                COMPILE_OPTIONS "${LIGHTRT_C_TRI_SIMD_FLAGS}")
        endif()
        target_link_libraries(lightrt_c_vk_test ${CMAKE_DL_LIBS})
        find_package(Threads QUIET)
        if(Threads_FOUND)
            target_link_libraries(lightrt_c_vk_test Threads::Threads)
        endif()
        if(NOT MSVC)
            target_link_libraries(lightrt_c_vk_test m)
        endif()
        add_test(NAME lightrt_c_vk_test COMMAND lightrt_c_vk_test)

        # Ribbon GLSL port against the C header on the same rays. With a glslang
        # it runs the shader as it is now, else the checked-in SPIR-V.
        add_executable(lightrt_ribbon_vk_test lightrt_vkew.c lightrt_c_tri.c lightrt_c_subd.c
            tests/test_lightrt_ribbon_vk.c)
        target_include_directories(lightrt_ribbon_vk_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        target_link_libraries(lightrt_ribbon_vk_test ${CMAKE_DL_LIBS})
        if(Threads_FOUND)
            target_link_libraries(lightrt_ribbon_vk_test Threads::Threads)
        endif()
        if(NOT MSVC)
            target_link_libraries(lightrt_ribbon_vk_test m)
        endif()
        find_program(LIGHTRT_GLSLANG glslangValidator)
        set(_ribbon_spv)
        if(LIGHTRT_GLSLANG)
            set(_ribbon_spv ${CMAKE_CURRENT_BINARY_DIR}/ribbon_vk_test.spv)
            add_custom_command(TARGET lightrt_ribbon_vk_test POST_BUILD
                COMMAND ${LIGHTRT_GLSLANG} -V --target-env vulkan1.2 -I${CMAKE_CURRENT_SOURCE_DIR}
                    -o ${_ribbon_spv} ${CMAKE_CURRENT_SOURCE_DIR}/tests/ribbon_vk_test.comp)
            set_property(TARGET lightrt_ribbon_vk_test APPEND PROPERTY LINK_DEPENDS
                ${CMAKE_CURRENT_SOURCE_DIR}/vk/shaders/ribbon_kernel.glsl
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/ribbon_vk_test.comp)
        endif()
        add_test(NAME lightrt_ribbon_vk_test COMMAND lightrt_ribbon_vk_test ${_ribbon_spv})
        set_tests_properties(lightrt_ribbon_vk_test PROPERTIES SKIP_RETURN_CODE 77)

        # LightBSDF GLSL port against the C header and the Lean rows, and a
        # furnace through trace_materialx_path.comp. Skips without a device.
        add_executable(lightbsdf_vk_test
            lightrt_vkew.c lightrt_c_tri.c lightrt_c_subd.c
            examples/mtlxrender/wavelength_sampler.c tests/test_lightbsdf_vk.c)
        target_include_directories(lightbsdf_vk_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/mtlxrender
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/mtlxrender/tests)
        target_link_libraries(lightbsdf_vk_test ${CMAKE_DL_LIBS})
        if(Threads_FOUND)
            target_link_libraries(lightbsdf_vk_test Threads::Threads)
        endif()
        if(NOT MSVC)
            target_compile_options(lightbsdf_vk_test PRIVATE -ffp-contract=off)
            target_link_libraries(lightbsdf_vk_test m)
        endif()
        add_test(NAME lightbsdf_vk_test COMMAND lightbsdf_vk_test)

        # GLSL skin factors at every float input (Lean LightBsdfSkinInputs tau_rel_vk / v_rel_vk). Skips without a device.
        add_executable(skin_glsl_exhaustive_vk
            lightrt_vkew.c lightrt_c_tri.c lightrt_c_subd.c tests/test_skin_glsl_exhaustive_vk.c)
        target_include_directories(skin_glsl_exhaustive_vk PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/mtlxrender)
        target_link_libraries(skin_glsl_exhaustive_vk ${CMAKE_DL_LIBS})
        if(Threads_FOUND)
            target_link_libraries(skin_glsl_exhaustive_vk Threads::Threads)
        endif()
        if(NOT MSVC)
            target_compile_options(skin_glsl_exhaustive_vk PRIVATE -ffp-contract=off)
            target_link_libraries(skin_glsl_exhaustive_vk m)
        endif()
        add_test(NAME skin_glsl_exhaustive_vk COMMAND skin_glsl_exhaustive_vk)
        add_executable(light_hair_vk_test
            lightrt_vkew.c lightrt_c_tri.c lightrt_c_subd.c tests/test_light_hair_vk.c)
        target_include_directories(light_hair_vk_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests)
        target_link_libraries(light_hair_vk_test ${CMAKE_DL_LIBS})
        if(Threads_FOUND)
            target_link_libraries(light_hair_vk_test Threads::Threads)
        endif()
        if(NOT MSVC)
            target_link_libraries(light_hair_vk_test m)
        endif()
        add_test(NAME light_hair_vk_test COMMAND light_hair_vk_test)

        # Spectral LightBSDF (EXT-004): GLSL port against lightbsdf_spectral.h. Skips without a device.
        add_executable(lightbsdf_spectral_vk_test
            lightrt_vkew.c lightrt_c_tri.c lightrt_c_subd.c tests/test_lightbsdf_spectral_vk.c)
        target_include_directories(lightbsdf_spectral_vk_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/mtlxrender
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/mtlxrender/tests)
        target_link_libraries(lightbsdf_spectral_vk_test ${CMAKE_DL_LIBS})
        if(Threads_FOUND)
            target_link_libraries(lightbsdf_spectral_vk_test Threads::Threads)
        endif()
        if(NOT MSVC)
            target_compile_options(lightbsdf_spectral_vk_test PRIVATE -ffp-contract=off)
            target_link_libraries(lightbsdf_spectral_vk_test m)
        endif()
        add_test(NAME lightbsdf_spectral_vk_test COMMAND lightbsdf_spectral_vk_test)

        # Wave diffraction (EXT-006): GLSL port against lightbsdf_wave.h. Skips without a device.
        add_executable(lightbsdf_wave_vk_test
            lightrt_vkew.c lightrt_c_tri.c lightrt_c_subd.c tests/test_lightbsdf_wave_vk.c)
        target_include_directories(lightbsdf_wave_vk_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/tests
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/mtlxrender
            ${CMAKE_CURRENT_SOURCE_DIR}/examples/mtlxrender/tests)
        target_link_libraries(lightbsdf_wave_vk_test ${CMAKE_DL_LIBS})
        if(Threads_FOUND)
            target_link_libraries(lightbsdf_wave_vk_test Threads::Threads)
        endif()
        if(NOT MSVC)
            target_compile_options(lightbsdf_wave_vk_test PRIVATE -ffp-contract=off)
            target_link_libraries(lightbsdf_wave_vk_test m)
        endif()
        add_test(NAME lightbsdf_wave_vk_test COMMAND lightbsdf_wave_vk_test)
    endif()
endif()

# Static library for embedding the Vulkan GPU-interop backend in other targets.
if(LIGHTRT_BUILD_VK)
    add_library(lightrt_vk STATIC lightrt_vkew.c lightrt_c_vk.c lightrt_c_subd.c)
    target_include_directories(lightrt_vk PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(lightrt_vk PUBLIC ${CMAKE_DL_LIBS})
    if(NOT MSVC)
        target_link_libraries(lightrt_vk PUBLIC m)
    endif()

    # Analytic-primitive GPU shading demo (spheres/boxes) + CPU-reference check.
    # Links lightrt for the C triangle kernel symbols lightrt_c_vk.c references.
    add_executable(lightrt_vk_shade examples/vk_shade/vk_shade.c)
    target_link_libraries(lightrt_vk_shade lightrt_vk lightrt)
    if(NOT MSVC)
        target_link_libraries(lightrt_vk_shade m)
    endif()
    if(BUILD_TESTING)
        add_test(NAME lightrt_vk_shade COMMAND lightrt_vk_shade --w 128 --h 96 --spp 2)
    endif()
endif()

# --- HIP (ROCm/AMD) GPU backend (opt-in) ----------------------------------
# Enables the HIP triangle-BVH trace/build backend (lightrt_c_hip.{h,hip}) and
# its self-test. Requires hipcc + CMake >= 3.21 for the HIP language. The test
# skips (exit 0) when no HIP device is present, so GPU-less CI stays green.
option(LIGHTRT_BUILD_HIP "Build the HIP (ROCm/AMD) GPU backend" OFF)
if(LIGHTRT_BUILD_HIP)
    if(CMAKE_VERSION VERSION_LESS 3.21)
        message(FATAL_ERROR "LIGHTRT_BUILD_HIP requires CMake >= 3.21 for the HIP language")
    endif()
    if(NOT DEFINED ROCM_PATH)
        if(DEFINED ENV{ROCM_PATH})
            set(ROCM_PATH $ENV{ROCM_PATH} CACHE PATH "ROCm install root")
        else()
            set(ROCM_PATH "/opt/rocm" CACHE PATH "ROCm install root")
        endif()
    endif()
    list(APPEND CMAKE_PREFIX_PATH "${ROCM_PATH}" "${ROCM_PATH}/lib/cmake")
    if(NOT DEFINED CMAKE_HIP_ARCHITECTURES)
        set(CMAKE_HIP_ARCHITECTURES gfx1201 CACHE STRING "HIP offload archs")
    endif()
    enable_language(HIP)

    # rocWMMA (matrix cores) for the Phase-2 WMMA leaf/transform kernels. Header-
    # only; detected via find_package or a direct header probe under ROCM_PATH.
    set(LIGHTRT_HIP_WMMA_OK OFF)
    find_package(rocwmma QUIET)
    if(rocwmma_FOUND OR EXISTS "${ROCM_PATH}/include/rocwmma/rocwmma.hpp")
        set(LIGHTRT_HIP_WMMA_OK ON)
    endif()

    # hipCUB (radix sort) for the full-GPU LBVH builder. Header-only.
    set(LIGHTRT_HIP_HIPCUB_OK OFF)
    find_package(hipcub QUIET)
    if(hipcub_FOUND OR EXISTS "${ROCM_PATH}/include/hipcub/hipcub.hpp")
        set(LIGHTRT_HIP_HIPCUB_OK ON)
    endif()

    # Static library exposing the HIP backend to other targets. All three TUs
    # are always compiled — the WMMA and LBVH files self-stub via #ifdef (their
    # #else branches define NOT_BUILT versions of the public symbols), so the
    # test/benchmark always link even when rocWMMA / hipCUB are absent. Only the
    # feature -D defines below are conditional.
    set(LIGHTRT_HIP_SOURCES lightrt_c_hip.hip lightrt_hip_wmma.hip
        lightrt_hip_lbvh.hip)
    add_library(lightrt_hip STATIC ${LIGHTRT_HIP_SOURCES})
    set_source_files_properties(${LIGHTRT_HIP_SOURCES} PROPERTIES LANGUAGE HIP)
    target_include_directories(lightrt_hip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_include_directories(lightrt_hip PRIVATE ${ROCM_PATH}/include)
    # -ffp-contract=off keeps the GPU kernel bit-faithful to the scalar C kernel.
    target_compile_options(lightrt_hip PRIVATE -ffp-contract=off)
    if(LIGHTRT_HIP_WMMA_OK)
        target_compile_definitions(lightrt_hip PRIVATE LIGHTRT_HIP_HAVE_WMMA)
        message(STATUS "  HIP: rocWMMA found (matrix-core kernels enabled)")
    else()
        message(STATUS "  HIP: rocWMMA NOT found (WMMA kernels stubbed out)")
    endif()
    if(LIGHTRT_HIP_HIPCUB_OK)
        target_compile_definitions(lightrt_hip PRIVATE LIGHTRT_HIP_HAVE_HIPCUB)
        message(STATUS "  HIP: hipCUB found (full-GPU LBVH enabled)")
    else()
        message(STATUS "  HIP: hipCUB NOT found (full-GPU LBVH stubbed out)")
    endif()

    if(BUILD_TESTING)
        add_executable(lightrt_c_hip_test
            lightrt_c.c lightrt_c_tri.c tests/test_lightrt_c_hip.c)
        set_source_files_properties(lightrt_c.c lightrt_c_tri.c
            tests/test_lightrt_c_hip.c PROPERTIES LANGUAGE C)
        target_include_directories(lightrt_c_hip_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        if(LIGHTRT_C_TRI_SIMD_FLAGS)
            target_compile_options(lightrt_c_hip_test PRIVATE
                $<$<COMPILE_LANGUAGE:C>:${LIGHTRT_C_TRI_SIMD_FLAGS}>)
        endif()
        target_link_libraries(lightrt_c_hip_test lightrt_hip)
        if(NOT MSVC)
            target_link_libraries(lightrt_c_hip_test m)
        endif()
        add_test(NAME lightrt_c_hip_test COMMAND lightrt_c_hip_test)
    endif()

    install(FILES lightrt_c_hip.h DESTINATION include)
endif()

# --- CUDA (NVIDIA) GPU backend (opt-in) -----------------------------------
# Enables the CUDA triangle-BVH trace/build backend (lightrt_c_cuda.{h,cu}) and
# its self-test. A port of the HIP backend's fp32 build+trace path; the WMMA /
# integer-quantized leaf kernels and the full-GPU LBVH builder are HIP-only for
# now (stubbed in the .cu). Requires nvcc + CMake >= 3.18 for the CUDA language.
# The test skips (exit 0) when no CUDA device is present, so GPU-less CI stays
# green.
option(LIGHTRT_BUILD_CUDA "Build the CUDA (NVIDIA) GPU backend" OFF)
if(LIGHTRT_BUILD_CUDA)
    if(CMAKE_VERSION VERSION_LESS 3.18)
        message(FATAL_ERROR "LIGHTRT_BUILD_CUDA requires CMake >= 3.18 for the CUDA language")
    endif()
    if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
        # Default to Blackwell (sm_120, e.g. RTX 50-series); override with
        # -DCMAKE_CUDA_ARCHITECTURES=90 etc. for other GPUs.
        set(CMAKE_CUDA_ARCHITECTURES 120 CACHE STRING "CUDA target archs")
    endif()
    enable_language(CUDA)

    # Static library exposing the CUDA backend to other targets. lightrt_c_cuda.cu
    # carries the fp32 trace/build/refit kernels plus #ifdef-free NOT_BUILT
    # stubs for the Phase-2 WMMA / full-GPU-LBVH entry points (HIP-only so far);
    # lightrt_c_cuda_curves.cu carries moving round curves (lrt_cuda_curves_*).
    add_library(lightrt_cuda STATIC lightrt_c_cuda.cu lightrt_c_cuda_curves.cu)
    target_include_directories(lightrt_cuda PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    # -fmad=false keeps the GPU kernel bit-faithful to the scalar C kernel
    # (matches the HIP backend's -ffp-contract=off).
    target_compile_options(lightrt_cuda PRIVATE
        $<$<COMPILE_LANGUAGE:CUDA>:--fmad=false>)

    if(BUILD_TESTING)
        add_executable(lightrt_c_cuda_test
            lightrt_c.c lightrt_c_tri.c tests/test_lightrt_c_cuda.c)
        set_source_files_properties(lightrt_c.c lightrt_c_tri.c
            tests/test_lightrt_c_cuda.c PROPERTIES LANGUAGE C)
        target_include_directories(lightrt_c_cuda_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        if(LIGHTRT_C_TRI_SIMD_FLAGS)
            target_compile_options(lightrt_c_cuda_test PRIVATE
                $<$<COMPILE_LANGUAGE:C>:${LIGHTRT_C_TRI_SIMD_FLAGS}>)
        endif()
        target_link_libraries(lightrt_c_cuda_test lightrt_cuda)
        if(NOT MSVC)
            target_link_libraries(lightrt_c_cuda_test m)
        endif()
        add_test(NAME lightrt_c_cuda_test COMMAND lightrt_c_cuda_test)

        # Moving curves: refits and rebuilds on the device against CPU scenes
        add_executable(lightrt_c_cuda_curves_test
            lightrt_c.c lightrt_c_tri.c tests/test_lightrt_c_cuda_curves.c)
        set_source_files_properties(tests/test_lightrt_c_cuda_curves.c PROPERTIES LANGUAGE C)
        target_include_directories(lightrt_c_cuda_curves_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        if(LIGHTRT_C_TRI_SIMD_FLAGS)
            target_compile_options(lightrt_c_cuda_curves_test PRIVATE
                $<$<COMPILE_LANGUAGE:C>:${LIGHTRT_C_TRI_SIMD_FLAGS}>)
        endif()
        target_link_libraries(lightrt_c_cuda_curves_test lightrt_cuda)
        if(NOT MSVC)
            target_link_libraries(lightrt_c_cuda_curves_test m)
        endif()
        add_test(NAME lightrt_c_cuda_curves_test COMMAND lightrt_c_cuda_curves_test)
    endif()

    install(FILES lightrt_c_cuda.h DESTINATION include)
endif()

option(LIGHTRT_BUILD_D3D11 "Build the Direct3D 11 compute backend (Windows only)" OFF)
if(LIGHTRT_BUILD_D3D11)
    if(NOT WIN32)
        message(WARNING "LIGHTRT_BUILD_D3D11 is Windows-only; lightrt_c_d3d11.cpp is "
                        "an empty translation unit elsewhere. Skipping the target.")
    else()
        # Static library exposing the D3D11 compute trace backend. Mirrors the
        # Vulkan "Path A" (CPU build -> GPU trace) on a D3D11 compute shader
        # (d3d/shaders/trace_bvh.hlsl, decompiled from the trace_bvh SPIR-V) and
        # walks the same serialized BVH4/BVH8 scene. d3d11 + d3dcompiler + dxgi
        # ship with the OS, so no SDK is required.
        add_library(lightrt_d3d11 STATIC lightrt_c_d3d11.cpp)
        target_include_directories(lightrt_d3d11 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(lightrt_d3d11 PUBLIC d3d11 d3dcompiler dxgi)
        install(FILES lightrt_c_d3d11.h DESTINATION include)
    endif()
endif()

# Optional: regenerate the checked-in SPIR-V headers (developers with glslang
# only; never part of the default build / ALL target).
find_program(LIGHTRT_GLSLANG glslangValidator)
if(LIGHTRT_GLSLANG)
    add_custom_target(shaders
        COMMAND ${CMAKE_COMMAND} -E env GLSLANG=${LIGHTRT_GLSLANG}
                bash ${CMAKE_CURRENT_SOURCE_DIR}/scripts/compile_shaders.sh
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Regenerating checked-in SPIR-V headers (optional)"
        VERBATIM)
endif()

if(LIGHTRT_BUILD_FUZZERS)
    if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "LIGHTRT_BUILD_FUZZERS requires Clang/libFuzzer")
    endif()

    add_executable(lightrt_c_fuzzer lightrt_c.c tests/fuzz_lightrt_c.c)
    target_compile_options(lightrt_c_fuzzer PRIVATE
        -fsanitize=fuzzer,address,undefined
        -fno-omit-frame-pointer
    )
    target_link_options(lightrt_c_fuzzer PRIVATE
        -fsanitize=fuzzer,address,undefined
    )
    if(NOT MSVC)
        target_link_libraries(lightrt_c_fuzzer m)
    endif()
endif()

option(LIGHTRT_BUILD_WEBGPU "Build WebGPU software backend targets" OFF)
if(LIGHTRT_BUILD_WEBGPU)
    add_subdirectory(webgpu)
endif()

# Build viewer_windows by default on Windows
if(WIN32)
    option(LIGHTRT_BUILD_VIEWER_WINDOWS "Build Windows viewer" ON)
    if(LIGHTRT_BUILD_VIEWER_WINDOWS)
        add_subdirectory(viewer_windows)
    endif()
endif()

# Installation
install(TARGETS lightrt
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
)

install(FILES lightrt.hh lightrt_c.h lightrt_c_tri.h
    DESTINATION include
)
if(LIGHTRT_BUILD_VK)
    install(FILES lightrt_c_vk.h lightrt_vkew.h DESTINATION include)
endif()

# Spectral OBJ/MTL path tracer (examples/spectral_pt/README.md). Needs a
# tinyobjloader checkout (SPT_TINYOBJ_DIR) and tinyexr (SPT_TINYEXR_DIR).
option(LIGHTRT_BUILD_SPECTRAL_PT "Build the spectral_pt example" OFF)
if(LIGHTRT_BUILD_SPECTRAL_PT)
    set(SPT_CUDA ${LIGHTRT_BUILD_CUDA} CACHE BOOL "spectral_pt: CUDA backend")
    set(SPT_VK ${LIGHTRT_BUILD_VK} CACHE BOOL "spectral_pt: Vulkan backend")
    add_subdirectory(examples/spectral_pt)
endif()

# Standalone C11 benchmark vs Embree (benchmark_c/README.md)
option(LIGHTRT_BUILD_BENCHMARK_C "Build the C11 lightrt-vs-Embree benchmark" OFF)
if(LIGHTRT_BUILD_BENCHMARK_C)
    add_subdirectory(benchmark_c)
endif()

# HIP (ROCm/AMD) GPU benchmark (benchmark_hip/). Implies LIGHTRT_BUILD_HIP.
option(LIGHTRT_BUILD_BENCHMARK_HIP "Build the HIP GPU ray-tracing benchmark" OFF)
if(LIGHTRT_BUILD_BENCHMARK_HIP)
    if(NOT LIGHTRT_BUILD_HIP)
        message(FATAL_ERROR "LIGHTRT_BUILD_BENCHMARK_HIP requires LIGHTRT_BUILD_HIP=ON")
    endif()
    add_subdirectory(benchmark_hip)
endif()

# Print configuration summary
message(STATUS "")
message(STATUS "LightRT Configuration Summary:")
message(STATUS "  Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "  C++ standard: ${CMAKE_CXX_STANDARD}")
message(STATUS "  Compiler flags: ${CMAKE_CXX_FLAGS}")
message(STATUS "  System processor: ${CMAKE_SYSTEM_PROCESSOR}")
message(STATUS "  Build WebGPU: ${LIGHTRT_BUILD_WEBGPU}")
if(WIN32)
    message(STATUS "  Build Windows viewer: ${LIGHTRT_BUILD_VIEWER_WINDOWS}")
endif()
message(STATUS "")
