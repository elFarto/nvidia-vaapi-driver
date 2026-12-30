#include "image.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "buffer.h"
#include "driver.h"
#include "drm/fourcc.h"
#include "drm/layout.h"
#include "fourcc.h"
#include "log.h"
#include "nvdec/copy.h"
#include "quarantine.h"
#include "rm/memory.h"

enum { NV_IMAGE_COPY_TIMEOUT_MS = 2000 };

typedef struct nv_va_image_format_desc {
   VAImageFormat format;
   uint32_t drm_fourcc;
} nv_va_image_format_desc;

static const nv_va_image_format_desc image_formats[] = {
    {{.fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12}, DRM_FORMAT_NV12},
    {{.fourcc = VA_FOURCC_P010, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24, .depth = 10}, DRM_FORMAT_P010},
    {{.fourcc = VA_FOURCC_P012, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24, .depth = 12}, DRM_FORMAT_P012},
    {{.fourcc = VA_FOURCC_P208, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 16, .depth = 8}, DRM_FORMAT_NV16},
    {{.fourcc = VA_FOURCC_P210, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24, .depth = 10}, DRM_FORMAT_P210},
    {{.fourcc = VA_FOURCC_P212, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24, .depth = 12}, DRM_FORMAT_P212},
    {{.fourcc = VA_FOURCC_444P, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24, .depth = 8}, DRM_FORMAT_YUV444},
    {{.fourcc = VA_FOURCC_Q416, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 48, .depth = 16}, DRM_FORMAT_S416},
    {{.fourcc = VA_FOURCC_NV24, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24, .depth = 8}, DRM_FORMAT_NV24},
    {{.fourcc = VA_FOURCC_P410, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 48, .depth = 10}, DRM_FORMAT_P410},
    {{.fourcc = VA_FOURCC_P412, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 48, .depth = 12}, DRM_FORMAT_P412},
};

static const nv_va_image_format_desc* find_image_format(uint32_t va_fourcc) {
   for (size_t i = 0; i < sizeof image_formats / sizeof *image_formats; ++i) {
      if (image_formats[i].format.fourcc == va_fourcc) {
         return &image_formats[i];
      }
   }
   return nullptr;
}

static VAStatus status_from_rc(int32_t rc) {
   switch (rc) {
      case 0:
         return VA_STATUS_SUCCESS;
      case -EINVAL:
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      case -ENOMEM:
      case -ENOSPC:
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      case -ENOTSUP:
         return VA_STATUS_ERROR_UNIMPLEMENTED;
      case -EIO:
         return VA_STATUS_ERROR_DECODING_ERROR;
      case -ERANGE:
      case -EOVERFLOW:
         return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
      case -ETIMEDOUT:
         return VA_STATUS_ERROR_TIMEDOUT;
      default:
         return VA_STATUS_ERROR_OPERATION_FAILED;
   }
}

uint32_t nv_va_image_format_count(void) {
   return (uint32_t)(sizeof image_formats / sizeof *image_formats);
}

VAStatus nv_va_image_query_formats(const rm_profile* profile, VAImageFormat* format_list, int32_t* num_formats) {
   if (!profile || !format_list || !num_formats) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   int32_t count = 0;
   for (size_t i = 0; i < sizeof image_formats / sizeof *image_formats; ++i) {
      if (rm_profile_supports_fourcc(profile, image_formats[i].drm_fourcc)) {
         format_list[count++] = image_formats[i].format;
      }
   }
   *num_formats = count;
   return VA_STATUS_SUCCESS;
}

static void image_ref(nv_va_image* image) {
   atomic_fetch_add_explicit(&image->refs, 1, memory_order_relaxed);
}

static void image_unref(nv_va_image* image) {
   if (image && atomic_fetch_sub_explicit(&image->refs, 1, memory_order_acq_rel) == 1) {
      nv_va_image_free(image);
   }
}

static nv_va_image* image_pool_get(nv_driver* drv, VAImageID id) {
   if (!drv || !id) {
      return nullptr;
   }
   pthread_mutex_lock(&drv->lock);
   nv_va_image* image = nv_va_pool_get(&drv->images, id);
   if (image) {
      image_ref(image);
   }
   pthread_mutex_unlock(&drv->lock);
   return image;
}

/* A VAImage is a tightly packed pitch-linear buffer: no row padding, no
 * gaps between planes. Allocation rounding remains outside data_size. */
static int32_t image_layout(uint32_t width, uint32_t height, uint32_t fourcc, nv_layout* layout) {
   nv_layout_params params = {
       .pitch_alignment = 1,
       .row_alignment = 1,
       .plane_alignment = 1,
       .allocation_alignment = NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT,
   };
   int32_t rc = nv_layout_build(&params, width, height, fourcc, layout);
   if (rc) {
      return rc;
   }
   layout->modifier = DRM_FORMAT_MOD_LINEAR;
   return 0;
}

VAStatus nv_va_image_create(nv_driver* drv, const VAImageFormat* format, int32_t width, int32_t height, VAImage* image) {
   if (!drv || !format || !image || width <= 0 || height <= 0 || width > UINT16_MAX || height > UINT16_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const nv_va_image_format_desc* entry = find_image_format(format->fourcc);
   if (!entry || !rm_profile_supports_fourcc(&drv->rm->profile, entry->drm_fourcc)) {
      return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
   }
   if ((drv->rm->profile.max_surface_width && (uint32_t)width > drv->rm->profile.max_surface_width) ||
       (drv->rm->profile.max_surface_height && (uint32_t)height > drv->rm->profile.max_surface_height)) {
      return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
   }

   nv_layout layout;
   int32_t rc = image_layout((uint32_t)width, (uint32_t)height, entry->drm_fourcc, &layout);
   if (rc) {
      return status_from_rc(rc);
   }
   if (layout.plane_count > 3 || layout.image_size > UINT32_MAX || layout.allocation_size > UINT32_MAX) {
      return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
   }

   nv_surface_alloc req = {
       .layout = layout,
       .placement = {
           .alignment = NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT,
           .kind = RM_MEMORY_KIND_SYSTEM,
           .memory_flags = RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED | RM_MEMORY_MAP_REQUIRED,
           .exportable = false,
           .split_planes = false,
           .cpu_map = true,
       },
   };
   nv_surface_storage* storage = nullptr;
   rc = surface_storage_alloc(drv->rm, &req, &storage);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "image allocation failed: %s", rm_error_string(rc));
      return status_from_rc(rc);
   }

   nv_va_image* obj = calloc(1, sizeof *obj);
   if (!obj) {
      surface_storage_unref(storage);
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   obj->drv = drv;
   obj->drm_fourcc = entry->drm_fourcc;
   obj->storage = storage;
   atomic_init(&obj->refs, 1);
   obj->desc.format = entry->format;
   obj->desc.width = (uint16_t)width;
   obj->desc.height = (uint16_t)height;
   obj->desc.data_size = (uint32_t)layout.image_size;
   obj->desc.num_planes = layout.plane_count;
   for (uint32_t i = 0; i < layout.plane_count && i < 3; ++i) {
      obj->desc.pitches[i] = layout.planes[i].pitch;
      obj->desc.offsets[i] = (uint32_t)layout.planes[i].offset;
   }

   VABufferID buf;
   VAStatus status = nv_va_buffer_pool_create_image(drv, storage, obj->desc.data_size, &buf);
   if (status != VA_STATUS_SUCCESS) {
      free(obj);
      surface_storage_unref(storage);
      return status;
   }
   obj->desc.buf = buf;

   pthread_mutex_lock(&drv->lock);
   status = nv_va_pool_insert(drv, &drv->images, obj, &obj->desc.image_id);
   pthread_mutex_unlock(&drv->lock);
   if (status != VA_STATUS_SUCCESS) {
      nv_va_buffer_pool_destroy(drv, buf);
      free(obj);
      surface_storage_unref(storage);
      return status;
   }
   *image = obj->desc;
   return VA_STATUS_SUCCESS;
}

void nv_va_image_free(void* object) {
   nv_va_image* image = object;
   if (!image) {
      return;
   }
   if (image->desc.buf && image->desc.buf != VA_INVALID_ID) {
      (void)nv_va_buffer_pool_destroy(image->drv, image->desc.buf);
   }
   nv_fence_clear(&image->last_write);
   surface_storage_unref(image->storage);
   free(image);
}

VAStatus nv_va_image_destroy(nv_driver* drv, VAImageID image_id) {
   if (!drv) {
      return VA_STATUS_ERROR_INVALID_CONTEXT;
   }
   pthread_mutex_lock(&drv->lock);
   nv_va_image* image = nv_va_pool_remove(&drv->images, image_id);
   pthread_mutex_unlock(&drv->lock);
   if (!image) {
      return VA_STATUS_ERROR_INVALID_IMAGE;
   }
   image_unref(image);
   return VA_STATUS_SUCCESS;
}

static uint32_t ceil_div(uint32_t value, uint32_t divisor) {
   return (uint32_t)(((uint64_t)value + divisor - 1) / divisor);
}

static int32_t copy_linear_rect(const nv_layout* src_layout, const void* src_base, const nv_layout* dst_layout, void* dst_base, uint32_t fourcc, nv_rect rect) {
   const nv_format* format = nv_format_find(fourcc);
   if (!format || src_layout->fourcc != fourcc || dst_layout->fourcc != fourcc || src_layout->plane_count != format->plane_count ||
       dst_layout->plane_count != format->plane_count || !rect.width || !rect.height || (uint64_t)rect.x + rect.width > src_layout->width ||
       (uint64_t)rect.y + rect.height > src_layout->height || rect.width > dst_layout->width || rect.height > dst_layout->height) {
      return -EINVAL;
   }
   const uint8_t* src = src_base;
   uint8_t* dst = dst_base;
   for (uint32_t i = 0; i < format->plane_count; ++i) {
      const nv_plane_format* pf = &format->planes[i];
      if (rect.x % pf->x_divisor || rect.y % pf->y_divisor) {
         return -EINVAL;
      }
      uint32_t sx = rect.x / pf->x_divisor;
      uint32_t sy = rect.y / pf->y_divisor;
      uint32_t rows = ceil_div(rect.height, pf->y_divisor);
      uint64_t sample_bytes = (uint64_t)pf->channels * pf->bytes_per_channel;
      uint64_t row_bytes = (uint64_t)ceil_div(rect.width, pf->x_divisor) * sample_bytes;
      const nv_plane* sp = &src_layout->planes[i];
      const nv_plane* dp = &dst_layout->planes[i];
      if (!sp->pitch || !dp->pitch || row_bytes > sp->pitch || row_bytes > dp->pitch || (uint64_t)sx * sample_bytes + row_bytes > sp->pitch ||
          (uint64_t)sy + rows > sp->padded_rows || rows > dp->padded_rows) {
         return -EINVAL;
      }
      if ((uint64_t)sp->offset + (uint64_t)sp->padded_rows * sp->pitch > src_layout->image_size ||
          (uint64_t)dp->offset + (uint64_t)dp->padded_rows * dp->pitch > dst_layout->image_size) {
         return -EINVAL;
      }
      for (uint32_t row = 0; row < rows; ++row) {
         memcpy(dst + dp->offset + (uint64_t)row * dp->pitch,
                src + sp->offset + (uint64_t)(sy + row) * sp->pitch + (uint64_t)sx * sample_bytes, (size_t)row_bytes);
      }
   }
   return 0;
}

static bool cpu_readable_source(const nv_surface_storage* source) {
   return source->spec.layout.image_kind == NV_IMAGE_LINEAR && source->spec.layout.modifier == DRM_FORMAT_MOD_LINEAR &&
          (source->spec.placement.kind == RM_MEMORY_KIND_SYSTEM || source->spec.placement.kind == RM_MEMORY_KIND_SHARED);
}

static int32_t map_source_cpu(const nv_surface_storage* source, const uint8_t** base, rm_cpu_mapping* temp, bool* mapped) {
   *temp = (rm_cpu_mapping){0};
   *mapped = false;
   if (source->cpu.ptr) {
      *base = source->cpu.ptr;
      return 0;
   }
   rm_memory* memory = source->objects[0].memory;
   if (source->spec.placement.kind == RM_MEMORY_KIND_SHARED && memory->shared) {
      *base = memory->shared;
      return 0;
   }
   int32_t rc = rm_memory_cpu_map(memory, 0, source->spec.layout.allocation_size, temp);
   if (rc) {
      return rc;
   }
   *base = temp->ptr;
   *mapped = true;
   return 0;
}

static void unmap_source_cpu(const nv_surface_storage* source, rm_cpu_mapping* temp, bool mapped) {
   if (mapped) {
      rm_memory_cpu_unmap(source->objects[0].memory, temp);
   }
}

static int32_t wait_storage(const nv_surface_storage* storage, uint32_t timeout_ms) {
   if (!storage || !nv_fence_valid(&storage->last_write)) {
      return 0;
   }
   return nv_fence_wait(&storage->last_write, timeout_ms);
}

static VAStatus image_get_locked(nv_driver* drv, nv_va_image* image, nv_surface* surface, nv_rect rect) {
   nv_surface_storage* source = surface->presentation ? surface->presentation : surface->display ? surface->display : surface->decode;
   if (!source || source->spec.layout.fourcc != image->drm_fourcc) {
      return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
   }
   if (source->spec.layout.width < surface->width || source->spec.layout.height < surface->height) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   if (cpu_readable_source(source)) {
      int32_t rc = wait_storage(source, NV_IMAGE_COPY_TIMEOUT_MS);
      if (rc) {
         return status_from_rc(rc);
      }
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      const uint8_t* base = nullptr;
      rm_cpu_mapping temp;
      bool mapped = false;
      rc = map_source_cpu(source, &base, &temp, &mapped);
      if (!rc) {
         rc = copy_linear_rect(&source->spec.layout, base, &image->storage->spec.layout, image->storage->cpu.ptr, image->drm_fourcc, rect);
      }
      unmap_source_cpu(source, &temp, mapped);
      if (!rc) {
         nv_fence_clear(&image->last_write);
      }
      return status_from_rc(rc);
   }

   nv_image_view src_view = {
       .va = source->objects[0].gpu.va,
       .size = source->spec.layout.allocation_size,
       .layout = &source->spec.layout,
   };
   nv_image_view dst_view = {
       .va = image->storage->objects[0].gpu.va,
       .size = image->storage->spec.layout.allocation_size,
       .layout = &image->storage->spec.layout,
   };
   nv_fence done;
   memset(&done, 0, sizeof done);
   int32_t rc = nv_copy_reserve_fence(&drv->copy, &done);
   if (rc) {
      return status_from_rc(rc);
   }
   nv_copy_region region = {
       .src = &src_view,
       .dst = &dst_view,
       .rect = rect,
   };
   const nv_fence* wait = nv_fence_valid(&source->last_write) ? &source->last_write : nullptr;
   rc = nv_copy_submit(&drv->copy, &region, 1, wait, &done);
   bool submitted = rc == 0;
   if (!rc) {
      rc = nv_fence_wait(&done, NV_IMAGE_COPY_TIMEOUT_MS);
   }
   if (!rc) {
      nv_fence_clear(&image->last_write);
      rc = nv_fence_assign(&image->last_write, done.semaphore, done.slot, done.value);
   }
   nv_fence_clear(&done);
   if (rc) {
      if (submitted) {
         int32_t cancel_rc = nv_copy_cancel(&drv->copy);
         if (cancel_rc) {
            nv_surface_storage* storages[2] = {source, image->storage};
            (void)nv_quarantine_add_storages(drv, storages, 2);
         }
      }
      return status_from_rc(rc);
   }
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_image_get(nv_driver* drv, VASurfaceID surface_id, int32_t x, int32_t y, uint32_t width, uint32_t height, VAImageID image_id) {
   if (!drv) {
      return VA_STATUS_ERROR_INVALID_CONTEXT;
   }
   if (x < 0 || y < 0 || !width || !height || width > UINT16_MAX || height > UINT16_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   nv_rect rect = {
       .x = (uint32_t)x,
       .y = (uint32_t)y,
       .width = width,
       .height = height,
   };
   nv_va_image* image = image_pool_get(drv, image_id);
   if (!image) {
      return VA_STATUS_ERROR_INVALID_IMAGE;
   }
   nv_surface* surface = nv_va_surface_pool_get(&drv->surfaces, surface_id);
   if (!surface) {
      image_unref(image);
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   VAStatus status = nv_va_surface_lock_ready(&drv->surfaces, surface);
   if (status != VA_STATUS_SUCCESS) {
      surface_unref(surface);
      image_unref(image);
      return status;
   }
   if (nv_surface_decode_failed(surface)) {
      status = VA_STATUS_ERROR_DECODING_ERROR;
   } else if (!surface->decode && !surface->display) {
      status = VA_STATUS_ERROR_INVALID_SURFACE;
   } else if ((uint64_t)rect.x + rect.width > surface->width || (uint64_t)rect.y + rect.height > surface->height ||
              rect.width > image->desc.width || rect.height > image->desc.height) {
      status = VA_STATUS_ERROR_INVALID_PARAMETER;
   } else if (surface->fourcc != image->drm_fourcc) {
      status = VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
   } else {
      status = image_get_locked(drv, image, surface, rect);
      if (status != VA_STATUS_SUCCESS) {
         NV_LOG(NV_LOG_WARN, "vaGetImage(%ux%u at %u,%u) failed: status %d", rect.width, rect.height, rect.x, rect.y, status);
      }
   }
   pthread_mutex_unlock(&surface->lock);
   surface_unref(surface);
   image_unref(image);
   return status;
}
