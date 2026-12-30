#ifndef NV_VIDEO_PRESENTATION_H
#define NV_VIDEO_PRESENTATION_H

#include <stdint.h>
#include "drm/device.h"
#include "rm/decode_caps.h"
#include "video/surface.h"

typedef enum nv_presentation_mode {
   NV_PRESENTATION_SAME_GPU,
   NV_PRESENTATION_OTHER_NVIDIA,
   NV_PRESENTATION_FOREIGN,
} nv_presentation_mode;

/* Fixed at display creation. This is a consumer hint, not a complete list of
 * what the eventual importer supports. The decoder owns its output layouts;
 * a fixed presentation allocation or the client modifier list constrains
 * the planner. */
typedef struct nv_presentation_policy {
   enum rm_memory_kind kind;   /* placement for allocated presentation storage */
   uint64_t default_modifier;  /* preferred layout when the surface is unconstrained */
   bool nvidia;                /* NVIDIA EGL layer naming for linear 8-bit chroma */
   bool linear_only;           /* reject tiled candidates even in client modifier lists */
   bool split_planes;          /* same-GPU Vulkan import workaround */
} nv_presentation_policy;

uint32_t nv_presentation_formats(const rm_profile* profile, const nv_decode_caps* caps, bool system_memory);
void nv_presentation_init(nv_presentation_policy* policy, const rm_device* dev, nv_presentation_mode mode, const nv_drm_device_info* consumer,
                          bool split_planes);
/* Build the candidate at index. A non-empty surface modifier list is used
 * directly in client order; otherwise the hint's default modifier and then
 * linear are tried. Returns -ENOENT past the end, or another negative error
 * when that entry is not representable. */
int32_t nv_presentation_candidate(const nv_presentation_policy* policy, const nv_surface* surface, uint32_t index, nv_surface_alloc* out);
int32_t nv_presentation_default(const nv_presentation_policy* policy, const nv_surface* surface, nv_surface_alloc* out);
uint32_t nv_presentation_chroma(const nv_presentation_policy* policy, const nv_layout* layout);

typedef struct nv_export_object {
   int32_t fd;
   uint32_t size;
} nv_export_object;

/* Caller holds surface->lock. On success the caller owns one fd per object.
 * Translate the planned layout to object-relative offsets in the caller's copy. */
int32_t nv_presentation_export_locked(nv_surface_storage* storage, int32_t drm_fd, nv_layout* layout, nv_export_object* objects);

#endif
