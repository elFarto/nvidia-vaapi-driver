#include "presentation.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <unistd.h>

#include <drm_fourcc.h>

#include "drm/dmabuf.h"
#include "rm/video_classes.h"
#include "nvdec/copy.h"

uint32_t nv_presentation_formats(const rm_profile* profile, const nv_decode_caps* caps, bool system_memory) {
   uint32_t formats = 0;
   const bool planar = nv_copy_can_present(profile, system_memory);
   for (uint32_t i = 0; i < NV_DECODE_CODEC_COUNT; ++i) {
      const nv_decode_codec_caps* codec = &caps->codecs[i];
      if (!codec->supported) {
         continue;
      }
      /* Keep each codec's chroma and depth paired before taking the union. */
      for (uint32_t depth = 8; depth <= 12 && depth <= codec->max_bit_depth; depth += 2) {
         if (codec->chroma & NV_DECODE_CHROMA_420) {
            formats |= nv_format_bit(nv_fourcc_for_420_depth(depth));
         }
         if (codec->chroma & NV_DECODE_CHROMA_422) {
            formats |= nv_format_bit(nv_fourcc_for_422_depth(depth));
         }
         if (codec->chroma & NV_DECODE_CHROMA_444) {
            formats |= nv_format_bit(nv_fourcc_for_444_decode_depth(depth));
            /* The copy backend can split interleaved UV into two linear planes. */
            if (planar) {
               formats |= nv_format_bit(nv_fourcc_for_444_surface_depth(depth));
            }
         }
      }
   }
   return formats;
}

static enum rm_memory_kind mode_memory_kind(nv_presentation_mode mode) {
   switch (mode) {
      case NV_PRESENTATION_SAME_GPU:
         return RM_MEMORY_KIND_LOCAL;
      case NV_PRESENTATION_OTHER_NVIDIA:
         return RM_MEMORY_KIND_SYSTEM;
      case NV_PRESENTATION_FOREIGN:
      default:
         return RM_MEMORY_KIND_SHARED;
   }
}

void nv_presentation_init(nv_presentation_policy* policy, const rm_device* dev, nv_presentation_mode mode, const nv_drm_device_info* consumer,
                          bool split_planes) {
   const rm_profile* profile = &dev->profile;
   *policy = (nv_presentation_policy){
       .kind = mode_memory_kind(mode),
       .default_modifier = DRM_FORMAT_MOD_LINEAR,
       /* R470 can read back tiled system memory but sampling it on the
        * other GPU faults with Xid 13 (TEX LAYOUT). */
       .linear_only = mode == NV_PRESENTATION_OTHER_NVIDIA && dev->driver.major == 470,
       .nvidia = mode != NV_PRESENTATION_FOREIGN,
   };
   if (policy->linear_only) {
      return;
   }
   bool same_gpu = consumer && mode == NV_PRESENTATION_SAME_GPU && consumer->gpu_id == dev->card.gpu_id;
   bool other_nvidia = consumer && mode == NV_PRESENTATION_OTHER_NVIDIA && consumer->gpu_id != dev->card.gpu_id;
   bool native = (same_gpu || other_nvidia) && profile->decoder &&
                 (!profile->reconstruction_class || profile->presentation_class == GF100_MSPPP);
   if (native) {
      policy->default_modifier =
          DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, consumer->sector_layout, consumer->page_kind_generation, consumer->generic_page_kind, 1);
      /* Split-plane export is a same-GPU Vulkan import workaround. */
      policy->split_planes = split_planes && profile->virtual_ranges && same_gpu;
   }
}

static uint32_t presentation_memory_flags(enum rm_memory_kind kind, bool block) {
   switch (kind) {
      case RM_MEMORY_KIND_LOCAL:
         return RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT | RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK |
                (block ? RM_MEMORY_BLOCK_LINEAR : 0);
      case RM_MEMORY_KIND_SYSTEM:
         /* RM rejects block-linear format on system memory. The copy/MSPPP
          * destination setup and exported modifier describe the layout. */
         return RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED;
      case RM_MEMORY_KIND_SHARED:
      default:
         return 0;
   }
}

static int32_t build_candidate(const nv_presentation_policy* policy, const nv_surface* surface, uint64_t modifier, nv_surface_alloc* out) {
   bool block = modifier != DRM_FORMAT_MOD_LINEAR;
   uint8_t gob_height = 0;
   if (block && (policy->linear_only || !nv_nvidia_block_modifier_h(modifier, &gob_height) || !gob_height ||
                 !nv_format_is_yuv_semiplanar(surface->fourcc))) {
      return -ENOTSUP;
   }

   nv_layout_params params = *nv_layout_default_params();
   uint32_t rows = surface->height;
   if (block || surface->fourcc == DRM_FORMAT_NV12) {
      /* Pad both fields independently, preserving the advertised extent. */
      params.pitch_alignment = 64;
      params.row_alignment = 32;
      params.plane_alignment = 256;
      params.allocation_alignment = 65536;
      uint32_t block_rows = block ? 8u << gob_height : 0;
      uint32_t round = block_rows > 64 ? block_rows : 64;
      if (rows > UINT32_MAX - (round - 1u)) {
         return -EOVERFLOW;
      }
      rows = (rows + round - 1u) & ~(round - 1u);
   }
   nv_surface_alloc req = {
       .placement = {
           .kind = policy->kind,
           .alignment = params.allocation_alignment,
           .memory_flags = presentation_memory_flags(policy->kind, block),
           .exportable = true,
       },
   };
   int32_t rc = nv_layout_build(&params, surface->width, rows, surface->fourcc, &req.layout);
   if (rc) {
      return rc;
   }
   rc = nv_layout_apply_modifier(&req.layout, modifier);
   if (rc) {
      return rc;
   }
   req.layout.height = surface->height;
   if (req.layout.allocation_size > UINT32_MAX - 0xffffu) {
      return -EOVERFLOW;
   }
   req.layout.allocation_size = (req.layout.allocation_size + 0xffffu) & ~0xffffull;
   if (block) {
      req.placement.split_planes = policy->split_planes && policy->kind == RM_MEMORY_KIND_LOCAL;
   }
   *out = req;
   return 0;
}

int32_t nv_presentation_candidate(const nv_presentation_policy* policy, const nv_surface* surface, uint32_t index, nv_surface_alloc* out) {
   if (!policy || !surface || !out) {
      return -EINVAL;
   }
   if (surface->modifier_count) {
      bool default_allowed = surface_allows_modifier(surface, policy->default_modifier);
      uint32_t pos = 0;
      if (default_allowed) {
         if (index == 0) {
            return build_candidate(policy, surface, policy->default_modifier, out);
         }
         --index;
      }
      for (uint32_t i = 0; i < surface->modifier_count; ++i) {
         if (surface->modifiers[i] == policy->default_modifier) {
            continue;
         }
         if (pos++ == index) {
            return build_candidate(policy, surface, surface->modifiers[i], out);
         }
      }
      return -ENOENT;
   }
   if (index == 0) {
      return build_candidate(policy, surface, policy->default_modifier, out);
   }
   if (index == 1 && policy->default_modifier != DRM_FORMAT_MOD_LINEAR) {
      return build_candidate(policy, surface, DRM_FORMAT_MOD_LINEAR, out);
   }
   return -ENOENT;
}

int32_t nv_presentation_default(const nv_presentation_policy* policy, const nv_surface* surface, nv_surface_alloc* out) {
   if (!policy || !surface || !out) {
      return -EINVAL;
   }
   int32_t last = -ENOTSUP;
   for (uint32_t i = 0;; ++i) {
      int32_t rc = nv_presentation_candidate(policy, surface, i, out);
      if (!rc) {
         return 0;
      }
      if (rc == -ENOENT) {
         return last;
      }
      last = rc;
   }
}

uint32_t nv_presentation_chroma(const nv_presentation_policy* policy, const nv_layout* layout) {
   /* NVIDIA EGL needs RG88/RG1616 for tiled 4:2:0 and R470 linear output.
    * Mesa imports the same linear chroma plane as GR88/GR1616. */
   const nv_format* format = nv_format_find(layout->fourcc);
   bool wide = format && format->container_bits > 8;
   bool nvidia = fourcc_mod_is_vendor(layout->modifier, NVIDIA) || (policy && !wide && policy->nvidia);
   if (wide) {
      return nvidia ? DRM_FORMAT_RG1616 : DRM_FORMAT_GR1616;
   }
   return nvidia ? DRM_FORMAT_RG88 : DRM_FORMAT_GR88;
}

static int32_t export_object(nv_surface_object* obj, int32_t drm_fd, uint32_t pitch, bool tiled) {
   rm_memory* memory = obj->memory;
   if (memory->shared) {
      return nv_drm_export_shared(drm_fd, memory->shared, memory->size, &obj->prime_fd);
   }
   int32_t rm_fd;
   int32_t rc = rm_memory_export_fd(memory, &rm_fd);
   if (rc) {
      return rc;
   }
   rc = nv_drm_export_memory(drm_fd, rm_fd, memory->size, pitch, tiled, memory->dev->unified_memory, memory->dev->driver.major, &obj->prime_fd);
   close(rm_fd);
   return rc;
}

int32_t nv_presentation_export_locked(nv_surface_storage* storage, int32_t drm_fd, nv_layout* layout, nv_export_object* objects) {
   if (!storage || !storage->spec.placement.exportable) {
      return -EINVAL;
   }
   bool tiled = storage->spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR;
   uint32_t count = storage->spec.placement.split_planes ? 2 : 1;
   for (uint32_t i = 0; i < count; ++i) {
      nv_surface_object* obj = &storage->objects[i];
      /* Re-registering the same pages would create independent reservations. */
      if (obj->prime_fd < 0) {
         int32_t rc = export_object(obj, drm_fd, layout->planes[i].pitch, tiled);
         if (rc) {
            return rc;
         }
      }
   }
   for (uint32_t i = 0; i < count; ++i) {
      const nv_surface_object* obj = &storage->objects[i];
      int32_t fd = fcntl(obj->prime_fd, F_DUPFD_CLOEXEC, 0);
      if (fd < 0) {
         int32_t rc = -errno;
         while (i) {
            close(objects[--i].fd);
         }
         return rc;
      }
      objects[i] = (nv_export_object){.fd = fd, .size = obj->memory->size};
   }
   if (storage->spec.placement.split_planes) {
      layout->object_count = count;
      layout->planes[1].object_index = 1;
      layout->planes[1].offset = 0;
   }
   return 0;
}
