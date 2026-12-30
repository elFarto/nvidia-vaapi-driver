#include "surface.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "drm/device.h"
#include "drm/dmabuf.h"
#include "drm/fourcc.h"

void surface_storage_ref(nv_surface_storage* storage) {
   atomic_fetch_add_explicit(&storage->refs, 1, memory_order_relaxed);
}

void surface_storage_unref(nv_surface_storage* storage) {
   if (!storage || atomic_fetch_sub_explicit(&storage->refs, 1, memory_order_acq_rel) != 1) {
      return;
   }
   nv_fence_clear(&storage->last_write);
   if (storage->cpu.base) {
      rm_memory_cpu_unmap(storage->objects[0].memory, &storage->cpu);
   }
   uint32_t count = storage->spec.placement.split_planes ? 2 : 1;
   rm_device* dev = nullptr;
   for (uint32_t i = 0; i < count; ++i) {
      nv_surface_object* obj = &storage->objects[i];
      if (obj->prime_fd >= 0) {
         close(obj->prime_fd);
      }
      if (obj->gpu.va) {
         dev = obj->memory->dev;
         rm_memory_gpu_unmap(dev, &obj->gpu);
      }
   }
   if (dev) {
      rm_tlb_invalidate_if_pending(dev);
   }
   rm_va_range_free(&storage->range);
   for (uint32_t i = 0; i < count; ++i) {
      rm_memory_unref(storage->objects[i].memory);
   }
   free(storage);
}

static int32_t allocate_object(rm_device* dev, nv_surface_storage* storage, uint32_t index, uint64_t offset, uint64_t size) {
   const nv_surface_alloc* req = &storage->spec;
   nv_surface_object* obj = &storage->objects[index];
   uint64_t alignment = req->placement.alignment ? req->placement.alignment : NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT;
   uint32_t flags = req->placement.memory_flags;
   if (req->placement.cpu_map) {
      flags |= RM_MEMORY_MAP_REQUIRED;
   }

   /* Vulkan imports each whole object. Map only the requested span so
    * padding at the end of Y never changes the decoder's UV offset. */
   uint64_t bytes = req->placement.split_planes ? (size + 0xffffu) & ~0xffffull : size;
   int32_t rc = rm_memory_alloc(dev, req->placement.kind, bytes, alignment, flags, &obj->memory);
   if (rc) {
      return rc;
   }
   rm_region region = {.memory = obj->memory, .size = size};
   uint32_t map_flags = RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB;
   if (obj->memory->system_backed || req->placement.kind != RM_MEMORY_KIND_LOCAL) {
      map_flags |= RM_GPU_MAP_COHERENT;
   }
   return rm_memory_gpu_map_range(dev, req->placement.split_planes ? &storage->range : nullptr, offset, region, map_flags, &obj->gpu);
}

static int32_t allocate_split(rm_device* dev, nv_surface_storage* storage) {
   const nv_surface_alloc* req = &storage->spec;
   const nv_layout* layout = &req->layout;
   uint64_t uv = layout->planes[1].offset;
   if (!dev->profile.virtual_ranges || req->placement.cpu_map || req->placement.kind != RM_MEMORY_KIND_LOCAL || layout->plane_count != 2 || layout->planes[0].offset || !uv ||
       (uv & 0xfff) || uv >= layout->image_size || layout->allocation_size > UINT32_MAX - 0xffffu) {
      return -ENOTSUP;
   }

   int32_t rc = rm_va_range_alloc(dev, &storage->range, layout->allocation_size, req->placement.alignment, dev->client, true);
   if (!rc) {
      rc = allocate_object(dev, storage, 0, 0, uv);
   }
   if (!rc) {
      rc = allocate_object(dev, storage, 1, uv, layout->allocation_size - uv);
   }
   if (!rc && storage->objects[1].gpu.va != storage->objects[0].gpu.va + uv) {
      return -EINVAL;
   }
   return rc;
}

int32_t surface_storage_alloc(rm_device* dev, const nv_surface_alloc* req, nv_surface_storage** out) {
   const nv_layout* layout = &req->layout;
   if (!nv_layout_valid(layout)) {
      return -EINVAL;
   }
   nv_surface_storage* storage = calloc(1, sizeof *storage);
   if (!storage) {
      return -ENOMEM;
   }
   atomic_init(&storage->refs, 1);
   storage->spec = *req;
   for (uint32_t i = 0; i < NV_SURFACE_MAX_OBJECTS; ++i) {
      storage->objects[i].prime_fd = -1;
   }
   int32_t rc = req->placement.split_planes ? allocate_split(dev, storage) : allocate_object(dev, storage, 0, 0, layout->allocation_size);
   if (!rc && req->placement.cpu_map) {
      rc = rm_memory_cpu_map(storage->objects[0].memory, 0, layout->allocation_size, &storage->cpu);
   }
   if (rc) {
      surface_storage_unref(storage);
      return rc;
   }
   *out = storage;
   return 0;
}

static int32_t map_import_object(rm_device* dev, nv_surface_storage* storage, uint32_t index, uint32_t flags) {
   const nv_surface_import* req = &storage->spec_import;
   nv_surface_object* obj = &storage->objects[index];
   rm_region region = {
       .memory = obj->memory,
       .offset = 0,
       .size = req->objects[index].map_size,
   };
   if (req->split_planes) {
      return rm_memory_gpu_map_range(dev, &storage->range, req->objects[index].map_offset, region, flags, &obj->gpu);
   }
   return rm_memory_gpu_map(dev, region, flags, &obj->gpu);
}

enum rm_memory_kind nv_surface_import_placement_kind(const rm_device* dev, enum rm_memory_kind kind, enum nv_image_kind image_kind) {
   if (dev && dev->unified_memory && kind == RM_MEMORY_KIND_SYSTEM && image_kind == NV_IMAGE_BLOCK_LINEAR) {
      return RM_MEMORY_KIND_LOCAL;
   }
   return kind;
}

int32_t surface_storage_import(rm_device* dev, const nv_surface_import* req, nv_surface_storage** out) {
   if (!dev || !req || !out || !nv_layout_valid(&req->layout) || !req->object_count || req->object_count > NV_SURFACE_MAX_OBJECTS ||
       req->layout.object_count != 1 || (req->split_planes && req->object_count != 2)) {
      return -EINVAL;
   }
   int32_t drm_fd = -1;
   int32_t rc = nv_drm_open_render_node(&dev->card.pci, dev->card.gpu_id, dev->driver.major, dev->driver.minor, &drm_fd);
   if (rc) {
      return rc;
   }
   if (req->layout.image_kind == NV_IMAGE_BLOCK_LINEAR) {
      nv_drm_device_info info;
      rc = nv_drm_device_info_query(drm_fd, dev->driver.major, dev->driver.minor, &info);
      if (!rc) {
         uint64_t expected = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, info.sector_layout, info.page_kind_generation, info.generic_page_kind,
                                                                   req->layout.gob_height);
         if (req->layout.modifier != expected) {
            rc = -ENOTSUP;
         }
      }
      if (rc) {
         close(drm_fd);
         return rc;
      }
   }
   nv_surface_storage* storage = calloc(1, sizeof *storage);
   if (!storage) {
      close(drm_fd);
      return -ENOMEM;
   }
   atomic_init(&storage->refs, 1);
   for (uint32_t i = 0; i < NV_SURFACE_MAX_OBJECTS; ++i) {
      storage->objects[i].prime_fd = -1;
   }
   storage->spec = (nv_surface_alloc){
       .layout = req->layout,
       .placement = {
           .alignment = 0,
           .exportable = true,
           .split_planes = req->split_planes,
           .cpu_map = false,
       },
   };
   storage->spec_import = *req;
   rc = -EINVAL;
   enum rm_memory_kind imported_kind = RM_MEMORY_KIND_SHARED;
   for (uint32_t i = 0; i < req->object_count; ++i) {
      const nv_surface_import_object* src = &req->objects[i];
      if (src->fd < 0 || !src->size || !src->map_size || src->map_size > src->size || src->map_offset > UINT64_MAX - src->map_size ||
          src->map_offset + src->map_size > req->layout.allocation_size) {
         goto err;
      }
      nv_surface_object* obj = &storage->objects[i];
      int32_t dup = fcntl(src->fd, F_DUPFD_CLOEXEC, 0);
      if (dup < 0) {
         rc = -errno;
         goto err;
      }
      obj->prime_fd = dup;
      rc = nv_drm_import_memory(dev, drm_fd, src->fd, src->size, &obj->memory);
      if (rc) {
         goto err;
      }
      enum rm_memory_kind placement_kind = nv_surface_import_placement_kind(dev, obj->memory->kind, req->layout.image_kind);
      if (i == 0) {
         imported_kind = obj->memory->kind;
         storage->spec.placement.kind = placement_kind;
      } else if (obj->memory->kind != imported_kind || storage->spec.placement.kind != placement_kind) {
         rc = -ENOTSUP;
         goto err;
      }
   }
   storage->spec.placement.memory_flags = storage->spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR && storage->spec.placement.kind == RM_MEMORY_KIND_LOCAL ? RM_MEMORY_BLOCK_LINEAR : 0;
   if (req->split_planes) {
      rc = rm_va_range_alloc(dev, &storage->range, req->layout.allocation_size, 0x1000, dev->client, true);
      if (rc) {
         goto err;
      }
   }
   for (uint32_t i = 0; i < req->object_count; ++i) {
      uint32_t flags = RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB;
      if (storage->spec.placement.kind != RM_MEMORY_KIND_LOCAL || storage->objects[i].memory->system_backed) {
         flags |= RM_GPU_MAP_COHERENT;
      }
      rc = map_import_object(dev, storage, i, flags);
      if (rc) {
         goto err;
      }
   }
   if (req->split_planes && storage->objects[1].gpu.va != storage->objects[0].gpu.va + req->objects[1].map_offset) {
      rc = -EINVAL;
      goto err;
   }
   close(drm_fd);
   *out = storage;
   return 0;

err:
   close(drm_fd);
   surface_storage_unref(storage);
   return rc;
}

bool surface_spec_matches(const nv_surface_alloc* spec, const nv_surface_alloc* req) {
   return spec->placement.split_planes == req->placement.split_planes && spec->layout.image_kind == req->layout.image_kind &&
          spec->layout.gob_height == req->layout.gob_height && spec->placement.kind == req->placement.kind &&
          spec->placement.alignment == req->placement.alignment && spec->placement.memory_flags == req->placement.memory_flags &&
          spec->placement.exportable == req->placement.exportable && (!req->placement.cpu_map || spec->placement.cpu_map) &&
          spec->layout.modifier == req->layout.modifier && nv_layout_covers(&spec->layout, req->layout.width, req->layout.height) &&
          nv_layout_same_geometry(&spec->layout, &req->layout);
}

bool surface_allows_modifier(const nv_surface* surface, uint64_t modifier) {
   for (uint32_t i = 0; i < surface->modifier_count; ++i) {
      if (surface->modifiers[i] == modifier) {
         return true;
      }
   }
   return !surface->modifier_count;
}

int32_t surface_create(rm_device* dev, const nv_surface_desc* desc, nv_surface** out) {
   if (!dev || !desc || !out || !desc->width || !desc->height || (desc->modifier_count && !desc->modifiers)) {
      return -EINVAL;
   }
   if ((dev->profile.max_surface_width && desc->width > dev->profile.max_surface_width) ||
       (dev->profile.max_surface_height && desc->height > dev->profile.max_surface_height)) {
      return -ERANGE;
   }
   if (!rm_profile_supports_fourcc(&dev->profile, desc->fourcc)) {
      return -ENOTSUP;
   }

   nv_surface* surface = calloc(1, sizeof *surface);
   if (!surface) {
      return -ENOMEM;
   }
   if (pthread_mutex_init(&surface->lock, nullptr) != 0) {
      free(surface);
      return -ENOMEM;
   }
   surface->dev = dev;
   surface->width = desc->width;
   surface->height = desc->height;
   surface->fourcc = desc->fourcc;
   surface->usage = desc->usage;
   if (desc->modifier_count) {
      surface->modifiers = calloc(desc->modifier_count, sizeof *surface->modifiers);
      if (!surface->modifiers) {
         pthread_mutex_destroy(&surface->lock);
         free(surface);
         return -ENOMEM;
      }
      surface->modifier_count = desc->modifier_count;
      memcpy(surface->modifiers, desc->modifiers, desc->modifier_count * sizeof *surface->modifiers);
   }
   surface->generation = 1;
   surface->content = NV_CONTENT_EMPTY;
   atomic_init(&surface->refs, 1);
   *out = surface;
   return 0;
}

int32_t surface_import(rm_device* dev, const nv_surface_import* req, nv_surface** out) {
   if (!dev || !req || !out) {
      return -EINVAL;
   }
   nv_surface_desc desc = {
       .width = req->layout.width,
       .height = req->layout.height,
       .fourcc = req->layout.fourcc,
       .usage = req->usage,
       .modifier_count = req->modifier_count,
       .modifiers = req->modifiers,
   };
   nv_surface* surface = nullptr;
   int32_t rc = surface_create(dev, &desc, &surface);
   if (rc) {
      return rc;
   }
   rc = surface_storage_import(dev, req, &surface->presentation);
   if (rc) {
      surface_unref(surface);
      return rc;
   }
   *out = surface;
   return 0;
}

void surface_set_write_fences(nv_surface* surface, const nv_fence* decode_fence, const nv_fence* display_fence, const nv_fence* presentation_fence) {
   if (!surface) {
      return;
   }
   nv_surface_storage* slots[3] = {surface->decode, surface->display, surface->presentation};
   const nv_fence* fences[3] = {decode_fence, display_fence, presentation_fence};
   for (uint32_t i = 0; i < 3; ++i) {
      nv_surface_storage* storage = slots[i];
      if (!storage) {
         continue;
      }
      bool duplicate = false;
      for (uint32_t j = 0; j < i; ++j) {
         if (slots[j] == storage) {
            duplicate = true;
            break;
         }
      }
      if (duplicate) {
         continue;
      }
      const nv_fence* chosen = nullptr;
      for (uint32_t j = i; j < 3; ++j) {
         if (slots[j] == storage && fences[j] && nv_fence_valid(fences[j])) {
            chosen = fences[j];
         }
      }
      if (!chosen || nv_fence_copy(&storage->last_write, chosen)) {
         nv_fence_clear(&storage->last_write);
      }
   }
}

void surface_set_write_fence(nv_surface* surface, const nv_fence* fence) {
   surface_set_write_fences(surface, fence, fence, fence);
}

void surface_ref(nv_surface* surface) {
   if (surface) {
      atomic_fetch_add_explicit(&surface->refs, 1, memory_order_relaxed);
   }
}

void surface_unref(nv_surface* surface) {
   if (!surface || atomic_fetch_sub_explicit(&surface->refs, 1, memory_order_acq_rel) != 1) {
      return;
   }
   surface_storage_unref(surface->decode);
   surface_storage_unref(surface->display);
   surface_storage_unref(surface->presentation);
   nv_decode_history_set(&surface->history, nullptr);
   free(surface->modifiers);
   pthread_mutex_destroy(&surface->lock);
   free(surface);
}

void nv_decode_history_set(nv_decode_history** slot, nv_decode_history* history) {
   nv_decode_history* old = *slot;
   if (old == history) {
      return;
   }
   if (history) {
      atomic_fetch_add_explicit(&history->refs, 1, memory_order_relaxed);
   }
   *slot = history;
   if (old && atomic_fetch_sub_explicit(&old->refs, 1, memory_order_acq_rel) == 1) {
      free(old);
   }
}
