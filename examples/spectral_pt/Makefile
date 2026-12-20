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
CUDA_LIB ?= /usr/local/cuda/lib64
LIGHTRT   = ../..
TINYOBJ  ?= ../../../tinyobjloader
TINYEXR  ?= ../mtlxrender/deps/tinyexr

BUILD = build$(if $(CUDA),-cuda,)$(if $(VK),-vk,)
DEFS  = -DTOBJ_ENABLE_FILE_IO -DEXR_NO_ZSTD $(if $(CUDA),-DSPT_HAVE_CUDA,) $(if $(VK),-DSPT_HAVE_VK,)
INC   = -I. -I$(LIGHTRT) -I$(TINYOBJ)/src -I$(TINYEXR)/include
OPT  ?= -O2
CFLAGS = -std=c11 $(OPT) -fopenmp $(DEFS) $(INC)
WARN   = -Wall -Wextra
LDLIBS = -lm -fopenmp $(if $(VK),-ldl,) $(if $(CUDA),-L$(CUDA_LIB) -lcudart -lstdc++,)

APP = main.c spt_scene.c spt_tracer.c
TP  = $(LIGHTRT)/lightrt_c_tri.c $(LIGHTRT)/lightrt_c.c \
      $(TINYOBJ)/src/tiny_obj_c.c $(TINYOBJ)/src/tobj_tess.c $(TINYOBJ)/src/tobj_spectral.c \
      $(wildcard $(TINYEXR)/src/*.c) \
      $(if $(VK),$(LIGHTRT)/lightrt_vkew.c $(LIGHTRT)/lightrt_c_vk.c,)

APP_O = $(patsubst %.c,$(BUILD)/%.o,$(APP))
TP_O  = $(patsubst %.c,$(BUILD)/tp/%.o,$(notdir $(TP)))
CU_O  = $(if $(CUDA),$(BUILD)/lightrt_c_cuda.o,)

vpath %.c $(sort $(dir $(TP)))

$(BUILD)/spectral_pt: $(APP_O) $(TP_O) $(CU_O)
	$(CC) -o $@ $^ $(LDLIBS)

$(BUILD)/%.o: %.c spt.h | $(BUILD)/tp
	$(CC) $(CFLAGS) $(WARN) -c $< -o $@

$(BUILD)/tp/%.o: %.c | $(BUILD)/tp
	$(CC) $(CFLAGS) -w -c $< -o $@

$(BUILD)/lightrt_c_cuda.o: $(LIGHTRT)/lightrt_c_cuda.cu | $(BUILD)/tp
	$(NVCC) -O2 -arch=$(CUDA_ARCH) --fmad=false -I$(LIGHTRT) -c $< -o $@

$(BUILD)/tp:
	mkdir -p $@

.PHONY: clean
clean:
	rm -rf build build-cuda build-vk build-cuda-vk
