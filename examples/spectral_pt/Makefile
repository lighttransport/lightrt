# spectral_pt - spectral path tracer for OBJ/MTL/EXR scenes.
#
#   make                 CPU backend               -> build/spectral_pt
#   make CUDA=1          + CUDA traversal (nvcc)   -> build-cuda/spectral_pt
#   make VK=1            + Vulkan traversal        -> build-vk/spectral_pt
#   make CUDA=1 VK=1     all three
#
# Dependencies (not vendored here):
#   TINYOBJ  tinyobjloader checkout with src/tobj_spectral.c
#   TINYEXR  tinyexr v3 sources; defaults to mtlxrender's vendored copy
#            (../mtlxrender/vendor_deps.sh)

CC       ?= cc
NVCC     ?= nvcc
CUDA_ARCH ?= sm_86
LIGHTRT   = ../..
TINYOBJ  ?= ../../../tinyobjloader
TINYEXR  ?= ../mtlxrender/deps/tinyexr

BUILD = build$(if $(CUDA),-cuda,)$(if $(VK),-vk,)
DEFS  = -D_POSIX_C_SOURCE=200809L -DTINYGLTF3_ENABLE_FS -DTOBJ_ENABLE_FILE_IO -DEXR_NO_ZSTD -DTINYVDB_NO_ZSTD $(if $(CUDA),-DSPT_HAVE_CUDA,) $(if $(VK),-DSPT_HAVE_VK,)
INC   = -I. -I$(LIGHTRT) -I../mtlxrender -I../mtlxrender/deps -I../mtlxrender/deps/tinyvdb -I$(TINYOBJ)/src -I$(TINYEXR)/include
OPT  ?= -O2
CFLAGS = -std=c11 $(OPT) -fopenmp $(DEFS) $(INC)
WARN   = -Wall -Wextra
LDLIBS = -lm $(if $(VK),-ldl,)
# with CUDA, nvcc links so that its own cudart is used
LINK   = $(if $(CUDA),$(NVCC) -Xcompiler -fopenmp,$(CC) -fopenmp)

APP = main.c spt_scene.c spt_tracer.c spt_host.c spt_graph.c spt_mtlx.c spt_graph_check.c spt_glass_check.c $(if $(VK),spt_vk.c,)
TP  = $(LIGHTRT)/lightrt_c_tri.c $(LIGHTRT)/lightrt_c.c \
      $(TINYOBJ)/src/tiny_obj_c.c $(TINYOBJ)/src/tobj_tess.c $(TINYOBJ)/src/tobj_spectral.c \
      $(wildcard $(TINYEXR)/src/*.c) \
      $(if $(VK),$(LIGHTRT)/lightrt_vkew.c $(LIGHTRT)/lightrt_c_subd.c,)
# the BSDF that spt_kernel.h includes
LB_H = $(wildcard ../mtlxrender/lightbsdf*.h ../mtlxrender/wave_lobes.*) $(addprefix ../mtlxrender/,spectral.h roulette_grid.h light_volume.h vdb_volume.h) spt_volume.h spt_scatter.h
# MaterialX documents, geometry and images are read by mtlxrender's sources
MTLX = $(addprefix ../mtlxrender/,mtlx_doc.c mtlx_xml.c mtlx_eval.c texture.c color.c gltf_load.c mesh_build.c \
         obj_load.c material_bind.c spectrum_parse.c spectrum_fit.c spectral_texture.c vdb_volume.c vdb_material.c third_party_impl.c \
         deps/tiny_gltf_v3.c)
# with VK, spt_vk.c includes lightrt_c_vk.c (for its internal helpers), which
# calls into lightrt_c_subd.c

TP += $(MTLX) $(wildcard ../mtlxrender/deps/tinyvdb/*.c)
APP_O = $(patsubst %.c,$(BUILD)/%.o,$(APP))
TP_O  = $(patsubst %.c,$(BUILD)/tp/%.o,$(notdir $(TP)))
CU_O  = $(if $(CUDA),$(BUILD)/lightrt_c_cuda.o $(BUILD)/spt_cuda.o,)

vpath %.c $(sort $(dir $(TP)))

$(BUILD)/spectral_pt: $(APP_O) $(TP_O) $(CU_O)
	$(LINK) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: %.c spt.h spt_kernel.h spt_light.h spt_graph.h spt_graph_ops.h spt_graph_build.h spt_media_check.h generated/nested_media.inc generated/media_absorb.inc $(LB_H) | $(BUILD)/tp
	$(CC) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/tp/%.o: %.c | $(BUILD)/tp
	$(CC) $(CFLAGS) -w -c $< -o $@

$(BUILD)/lightrt_c_cuda.o: $(LIGHTRT)/lightrt_c_cuda.cu | $(BUILD)/tp
	$(NVCC) -O2 -arch=$(CUDA_ARCH) --fmad=false -I$(LIGHTRT) -c $< -o $@

$(BUILD)/spt_cuda.o: spt_cuda.cu spt_media_check.h spt_kernel.h spt_light.h spt_graph.h spt_graph_ops.h spt.h $(LB_H) | $(BUILD)/tp
	$(NVCC) -O2 -arch=$(CUDA_ARCH) --fmad=false -DSPT_HAVE_CUDA $(INC) -c $< -o $@

$(BUILD)/spt_vk.o: spt_vk.c $(wildcard vk/*.spv.inc) spt.h spt_kernel.h spt_light.h spt_scatter.h vk/spt_shade.spv.h vk/spt_shade_lb.spv.h vk/spt_shade_glass.spv.h vk/spt_light.spv.h vk/spt_light_lb.spv.h vk/spt_light_glass.spv.h vk/spt_volume.spv.h vk/spt_graph.spv.h vk/spt_media_check.spv.h spt_volume.h ../mtlxrender/light_volume.h ../mtlxrender/vdb_volume.h ../../lightrt_c_vk.c | $(BUILD)/tp
	$(CC) $(CFLAGS) -w -c $< -o $@

$(BUILD)/tp:
	mkdir -p $@

# Prague Sky Model baker (run sky/fetch_prague.sh first)
CXX ?= c++
SKY_TP_O = $(patsubst %.c,$(BUILD)/tp/%.o,$(notdir $(wildcard $(TINYEXR)/src/*.c)))
.PHONY: sky
sky: $(BUILD)/bake_sky
$(BUILD)/bake_sky: sky/bake_sky.cc sky/deps/PragueSkyModel.cpp $(SKY_TP_O)
	$(CXX) -std=c++17 -O2 -fopenmp -DEXR_NO_ZSTD -Isky/deps -I$(TINYEXR)/include -o $@ \
		sky/bake_sky.cc sky/deps/PragueSkyModel.cpp $(SKY_TP_O) -lm

# skin medium spectra for the .mtl, from ../mtlxrender/skin.h
skin: $(BUILD)/skin_mtl
$(BUILD)/skin_mtl: skin/skin_mtl.c ../mtlxrender/skin.h
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -I../mtlxrender -o $@ skin/skin_mtl.c -lm

# per-texel skin boundary maps from an RGB albedo texture
skin: $(BUILD)/skin_maps
$(BUILD)/skin_maps: skin/skin_maps.c ../mtlxrender/skin.h $(SKY_TP_O)
	@mkdir -p $(BUILD)
	$(CC) -std=c11 -O2 -Wall -Wextra -I../mtlxrender -I$(TINYEXR)/include -o $@ \
		skin/skin_maps.c $(SKY_TP_O) -lm

.PHONY: clean
clean:
	rm -rf build build-cuda build-vk build-cuda-vk
