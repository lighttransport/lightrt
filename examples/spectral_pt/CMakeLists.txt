# spectral_pt - spectral path tracer for OBJ/MTL/EXR scenes (README.md).
#
# Standalone:  cmake -S . -B build-cmake [-DSPT_CUDA=ON] [-DSPT_VK=ON] && cmake --build build-cmake -j
# From LightRT: -DLIGHTRT_BUILD_SPECTRAL_PT=ON (passes SPT_CUDA/SPT_VK from
#               LIGHTRT_BUILD_CUDA/LIGHTRT_BUILD_VK)
#
# Same sources and flags as the Makefile. Dependencies (not vendored):
#   SPT_TINYOBJ_DIR  tinyobjloader checkout with src/tobj_spectral.c
#   SPT_TINYEXR_DIR  tinyexr v3 sources (default: mtlxrender's vendored copy)
# Targets: spectral_pt, skin_mtl, skin_maps, and bake_sky when
# sky/fetch_prague.sh has fetched the Prague Sky Model sources.
cmake_minimum_required(VERSION 3.18)
project(spectral_pt LANGUAGES C CXX)

option(SPT_CUDA "spectral_pt: CUDA backend (nvcc)" OFF)
option(SPT_VK "spectral_pt: Vulkan backend" OFF)
set(SPT_TINYOBJ_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../tinyobjloader" CACHE PATH
    "tinyobjloader checkout")
set(SPT_TINYEXR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../mtlxrender/deps/tinyexr" CACHE PATH
    "tinyexr v3 sources")
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(SPT_LIGHTRT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
foreach(f ${SPT_TINYOBJ_DIR}/src/tobj_spectral.c ${SPT_TINYEXR_DIR}/include/exr.h)
    if(NOT EXISTS ${f})
        message(FATAL_ERROR "spectral_pt: ${f} not found (set SPT_TINYOBJ_DIR / SPT_TINYEXR_DIR)")
    endif()
endforeach()
find_package(OpenMP REQUIRED COMPONENTS C)

# tinyexr: shared by spectral_pt, skin_maps and bake_sky, compiled quietly
file(GLOB SPT_TINYEXR_SRC ${SPT_TINYEXR_DIR}/src/*.c)
add_library(spt_tinyexr STATIC ${SPT_TINYEXR_SRC})
target_include_directories(spt_tinyexr PUBLIC ${SPT_TINYEXR_DIR}/include)
target_compile_definitions(spt_tinyexr PUBLIC EXR_NO_ZSTD)
target_compile_options(spt_tinyexr PRIVATE -w)
target_link_libraries(spt_tinyexr PUBLIC OpenMP::OpenMP_C m)

# LightRT and tinyobjloader sources, compiled quietly
set(SPT_TP_SRC
    ${SPT_LIGHTRT}/lightrt_c_tri.c ${SPT_LIGHTRT}/lightrt_c.c
    ${SPT_TINYOBJ_DIR}/src/tiny_obj_c.c ${SPT_TINYOBJ_DIR}/src/tobj_tess.c
    ${SPT_TINYOBJ_DIR}/src/tobj_spectral.c)
if(SPT_VK)
    list(APPEND SPT_TP_SRC ${SPT_LIGHTRT}/lightrt_vkew.c)
endif()
# MaterialX documents, geometry and images are read by mtlxrender's sources
set(SPT_MTLXRENDER ${CMAKE_CURRENT_SOURCE_DIR}/../mtlxrender)
if(NOT EXISTS ${SPT_MTLXRENDER}/deps/tiny_gltf_v3.c OR NOT EXISTS ${SPT_MTLXRENDER}/deps/tinyvdb/tinyvdb_bricks.c)
    message(FATAL_ERROR "spectral_pt: run ../mtlxrender/vendor_deps.sh first")
endif()
foreach(f mtlx_doc mtlx_xml mtlx_eval texture color gltf_load mesh_build obj_load material_bind
          spectrum_parse spectrum_fit spectral_texture vdb_volume vdb_material third_party_impl deps/tiny_gltf_v3)
    list(APPEND SPT_TP_SRC ${SPT_MTLXRENDER}/${f}.c)
endforeach()
file(GLOB SPT_TINYVDB_SRC ${SPT_MTLXRENDER}/deps/tinyvdb/*.c)
list(APPEND SPT_TP_SRC ${SPT_TINYVDB_SRC})
set_source_files_properties(${SPT_TP_SRC} PROPERTIES COMPILE_OPTIONS -w)

set(SPT_APP_SRC main.c spt_scene.c spt_tracer.c spt_host.c spt_graph.c spt_mtlx.c spt_graph_check.c spt_glass_check.c)
if(SPT_VK)
    list(APPEND SPT_APP_SRC spt_vk.c ${SPT_LIGHTRT}/lightrt_c_subd.c) # spt_vk.c includes lightrt_c_vk.c
    set_source_files_properties(spt_vk.c PROPERTIES COMPILE_OPTIONS -w)
endif()

add_executable(spectral_pt ${SPT_APP_SRC} ${SPT_TP_SRC})
target_include_directories(spectral_pt PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${SPT_LIGHTRT} ${SPT_TINYOBJ_DIR}/src
    ${SPT_MTLXRENDER} ${SPT_MTLXRENDER}/deps ${SPT_MTLXRENDER}/deps/tinyvdb)
target_compile_definitions(spectral_pt PRIVATE TOBJ_ENABLE_FILE_IO _POSIX_C_SOURCE=200809L TINYGLTF3_ENABLE_FS TINYVDB_NO_ZSTD
    $<$<BOOL:${SPT_CUDA}>:SPT_HAVE_CUDA> $<$<BOOL:${SPT_VK}>:SPT_HAVE_VK>)
target_compile_options(spectral_pt PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra>)
target_link_libraries(spectral_pt PRIVATE spt_tinyexr OpenMP::OpenMP_C m)
if(SPT_VK)
    target_link_libraries(spectral_pt PRIVATE ${CMAKE_DL_LIBS})
endif()

if(SPT_CUDA)
    if(NOT DEFINED CMAKE_CUDA_ARCHITECTURES)
        set(CMAKE_CUDA_ARCHITECTURES 86 CACHE STRING "CUDA target archs")
    endif()
    enable_language(CUDA)
    # -fmad=false keeps the GPU kernels bit-faithful to the C kernels
    target_sources(spectral_pt PRIVATE spt_cuda.cu ${SPT_LIGHTRT}/lightrt_c_cuda.cu)
    set_target_properties(spectral_pt PROPERTIES CUDA_ARCHITECTURES "${CMAKE_CUDA_ARCHITECTURES}")
    set_source_files_properties(spt_cuda.cu ${SPT_LIGHTRT}/lightrt_c_cuda.cu PROPERTIES
        COMPILE_OPTIONS "--fmad=false")
endif()

# skin medium spectra and per-texel boundary maps (../mtlxrender/skin.h)
add_executable(skin_mtl skin/skin_mtl.c)
target_include_directories(skin_mtl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../mtlxrender)
target_link_libraries(skin_mtl PRIVATE m)
add_executable(skin_maps skin/skin_maps.c)
target_include_directories(skin_maps PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../mtlxrender)
target_link_libraries(skin_maps PRIVATE spt_tinyexr)

# Prague Sky Model baker (sky/fetch_prague.sh)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sky/deps/PragueSkyModel.cpp)
    add_executable(bake_sky sky/bake_sky.cc sky/deps/PragueSkyModel.cpp)
    set_target_properties(bake_sky PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    target_include_directories(bake_sky PRIVATE sky/deps)
    target_compile_options(bake_sky PRIVATE -fexceptions) # LightRT turns them off
    find_package(OpenMP REQUIRED COMPONENTS CXX)
    target_link_libraries(bake_sky PRIVATE spt_tinyexr OpenMP::OpenMP_CXX)
endif()
