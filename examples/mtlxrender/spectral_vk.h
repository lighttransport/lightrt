/*
 * spectral_vk.h - Vulkan spectral path tracer (EXT-004) for mtlxrender.
 *
 * Renders the loaded scene through LightRT's trace_materialx_path.comp in spectral mode
 * (lrt_vk_rtx_scene_render_materialx_path with desc.spectral = 1): the GPU counterpart of
 * pathtrace_spec.c render_spectral(). Materials are evaluated on the CPU once per material
 * (constant bake); lights, the illuminant table and the wavelength CDF are built host-side.
 */
#ifndef MTLXRENDER_SPECTRAL_VK_H_
#define MTLXRENDER_SPECTRAL_VK_H_

#include "pathtrace.h"

/* Render into `fb` (linear RGB in accum, nsamp = 1). Returns 0 on success, 1 when no Vulkan
 * ray-query device is available or the binary was built without Vulkan (the caller may fall
 * back to the CPU spectral tracer), -1 on an unsupported scene or render error (reported on
 * stderr). */
int render_spectral_vk(const Scene *scene, const MtlxDoc *doc, const MaterialBinding *bind,
                       TextureCache *tex, const Env *env, const Camera *cam,
                       const RenderConfig *cfg, Framebuffer *fb);

#endif /* MTLXRENDER_SPECTRAL_VK_H_ */
