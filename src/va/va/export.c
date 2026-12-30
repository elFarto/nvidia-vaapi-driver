#include "export.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <va/va_drmcommon.h>

#include "export_desc.h"
#include "log.h"
#include "surface.h"
#include "video/plan.h"

static VAStatus build_export(nv_driver* drv, nv_surface* surface, uint32_t mem_type, uint32_t flags, void* descriptor) {
   bool separate = (flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) != 0;
   bool composed = (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) != 0;
   if (separate == composed) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t va_fourcc = nv_va_fourcc_from_drm(surface->fourcc);
   if (!va_fourcc) {
      return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
   }

   int32_t drm_fd = nv_driver_export_drm_fd(drv);
   if (drm_fd < 0) {
      NV_LOG(NV_LOG_ERROR, "failed to open export render node: %s", strerror(-drm_fd));
      return VA_STATUS_ERROR_INVALID_DISPLAY;
   }

   VAStatus lock_status = nv_va_surface_lock_ready(&drv->surfaces, surface);
   if (lock_status != VA_STATUS_SUCCESS) {
      return lock_status;
   }
   nv_surface_plan plan;
   int32_t rc = nv_surface_plan_export(&drv->presentation, surface, &plan);
   if (rc) {
      pthread_mutex_unlock(&surface->lock);
      return rc == -EIO ? VA_STATUS_ERROR_DECODING_ERROR : rc == -ENOTSUP ? VA_STATUS_ERROR_UNIMPLEMENTED : VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   nv_surface_update update;
   rc = nv_surface_stage_locked(surface, &plan, &update);
   if (rc) {
      pthread_mutex_unlock(&surface->lock);
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   nv_export_object objects[NV_SURFACE_MAX_OBJECTS];
   nv_layout* layout = &plan.presentation.layout;
   rc = nv_presentation_export_locked(update.presentation, drm_fd, layout, objects);
   if (rc) {
      nv_surface_finish_locked(&update, false);
      pthread_mutex_unlock(&surface->lock);
      NV_LOG(NV_LOG_ERROR, "failed to export dma-buf: %s", rm_error_string(rc));
      return VA_STATUS_ERROR_OPERATION_FAILED;
   }

   VADRMPRIME3SurfaceDescriptor desc = {0};
   rc = nv_va_export_fill_descriptor(layout, va_fourcc, flags, objects, &drv->presentation, &desc);
   nv_surface_finish_locked(&update, !rc);
   if (!rc) {
      surface->exported = true;
   }
   pthread_mutex_unlock(&surface->lock);
   if (rc) {
      for (uint32_t i = 0; i < layout->object_count; ++i) {
         close(objects[i].fd);
      }
      return rc == -EINVAL ? VA_STATUS_ERROR_INVALID_PARAMETER : VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
   }
   if (mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3) {
      *(VADRMPRIME3SurfaceDescriptor*)descriptor = desc;
   } else {
      VADRMPRIMESurfaceDescriptor* out = descriptor;
      *out = (VADRMPRIMESurfaceDescriptor){0};
      out->fourcc = desc.fourcc;
      out->width = desc.width;
      out->height = desc.height;
      out->num_objects = desc.num_objects;
      for (uint32_t i = 0; i < desc.num_objects; ++i) {
         out->objects[i].fd = desc.objects[i].fd;
         out->objects[i].size = desc.objects[i].size;
         out->objects[i].drm_format_modifier = desc.objects[i].drm_format_modifier;
      }
      out->num_layers = desc.num_layers;
      for (uint32_t i = 0; i < desc.num_layers; ++i) {
         out->layers[i].drm_format = desc.layers[i].drm_format;
         out->layers[i].num_planes = desc.layers[i].num_planes;
         for (uint32_t p = 0; p < desc.layers[i].num_planes; ++p) {
            out->layers[i].object_index[p] = desc.layers[i].object_index[p];
            out->layers[i].offset[p] = desc.layers[i].offset[p];
            out->layers[i].pitch[p] = desc.layers[i].pitch[p];
         }
      }
   }
   /* READ_WRITE includes WRITE_ONLY. GStreamer also requests it for modifier probes. */
   static atomic_flag warned = ATOMIC_FLAG_INIT;
   if ((flags & VA_EXPORT_SURFACE_WRITE_ONLY) && !atomic_flag_test_and_set_explicit(&warned, memory_order_relaxed)) {
      NV_LOG(NV_LOG_WARN, "writable DMA-BUF exports may share decoder reference storage. Client writes can corrupt subsequent decoded frames");
   }
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_export_surface(nv_driver* drv, VASurfaceID surface_id, uint32_t mem_type, uint32_t flags, void* descriptor) {
   if (!drv || !descriptor) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 && mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3) {
      return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
   }
   nv_surface* surface = nv_va_surface_pool_get(&drv->surfaces, surface_id);
   if (!surface) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   VAStatus status = build_export(drv, surface, mem_type, flags, descriptor);
   surface_unref(surface);
   return status;
}
