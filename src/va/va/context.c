#include "context.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "driver.h"
#include "log.h"
#include "submit.h"

/* Called by the codec after setting the coded dimensions. */
VAStatus nv_va_set_display_target(nv_va_context* ctx, VASurfaceID id) {
   nv_picture* pic = ctx->picture;
   if (pic->display_target || !pic->coded.width || !pic->coded.height) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   nv_surface* display = nv_va_surface_pool_get(&ctx->drv->surfaces, id);
   if (!display || display == pic->target || display->fourcc != pic->target->fourcc || display->width < pic->coded.width ||
       display->height < pic->coded.height) {
      surface_unref(display);
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   pic->display_target = display;
   return VA_STATUS_SUCCESS;
}

nv_surface* nv_va_reference_alt(nv_va_context* ctx, VASurfaceID id, uint32_t fourcc, uint32_t alt_fourcc) {
   nv_surface* ref = nv_va_surface_pool_get(&ctx->drv->surfaces, id);
   if (!ref || ref == ctx->picture->target || (ref->fourcc != fourcc && ref->fourcc != alt_fourcc) ||
       (!ctx->codec->variable_reference_size &&
        (ref->width < ctx->picture->coded.width || ref->height < ctx->picture->coded.height))) {
      surface_unref(ref);
      return nullptr;
   }
   return ref;
}

nv_surface* nv_va_reference(nv_va_context* ctx, VASurfaceID id, uint32_t fourcc) {
   return nv_va_reference_alt(ctx, id, fourcc, fourcc);
}

nv_surface* nv_va_nv12_reference(nv_va_context* ctx, VASurfaceID id) {
   return nv_va_reference(ctx, id, DRM_FORMAT_NV12);
}

VAStatus nv_va_nv12_attributes(const nv_decode_codec_caps* caps, VASurfaceAttrib* attrs, uint32_t* count) {
   (void)caps;
   const VASurfaceAttrib supported[] = {
       {VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE, {VAGenericValueTypeInteger, {.i = VA_FOURCC_NV12}}},
   };
   uint32_t required = sizeof supported / sizeof *supported;
   if (attrs && *count < required) {
      *count = required;
      return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
   }
   if (attrs) {
      memcpy(attrs, supported, sizeof supported);
   }
   *count = required;
   return VA_STATUS_SUCCESS;
}

static void release_picture(nv_va_context* ctx, bool submitted) {
   nv_picture* pic = ctx->picture;
   if (!pic) {
      return;
   }
   ctx->codec->release(ctx, submitted);
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      surface_unref(pic->refs[i]);
   }
   surface_unref(pic->display_target);
   surface_unref(pic->target);
   free(pic->stream.data);
   free(pic->stream.offsets);
   free(pic);
   ctx->picture = nullptr;
}

void nv_va_context_free(void* object) {
   nv_va_context* ctx = object;
   nv_decoder_close(&ctx->decoder);
   release_picture(ctx, false);
   free(ctx->state);
   pthread_mutex_destroy(&ctx->lock);
   free(ctx);
}

/* Pin before taking the context lock. Never wait for a submission under
 * the driver lock, which also protects the buffer pool. */
static nv_va_context* context_lock(nv_driver* drv, VAContextID id) {
   pthread_mutex_lock(&drv->lock);
   nv_va_context* ctx = nv_va_pool_get(&drv->contexts, id);
   if (ctx) {
      ++ctx->refs;
   }
   pthread_mutex_unlock(&drv->lock);
   if (ctx) {
      pthread_mutex_lock(&ctx->lock);
   }
   return ctx;
}

void nv_va_context_ref(nv_va_context* ctx) {
   if (!ctx) {
      return;
   }
   nv_driver* drv = ctx->drv;
   pthread_mutex_lock(&drv->lock);
   ++ctx->refs;
   pthread_mutex_unlock(&drv->lock);
}

void nv_va_context_unref(nv_va_context* ctx) {
   if (!ctx) {
      return;
   }
   nv_driver* drv = ctx->drv;
   pthread_mutex_lock(&drv->lock);
   bool last = --ctx->refs == 0;
   pthread_mutex_unlock(&drv->lock);
   if (last) {
      nv_va_context_free(ctx);
   }
}

static void context_unlock(nv_va_context* ctx) {
   pthread_mutex_unlock(&ctx->lock);
   nv_va_context_unref(ctx);
}

VAStatus nv_va_context_pool_create(nv_driver* drv, VAConfigID config_id, uint32_t width, uint32_t height, int32_t flag, VAContextID* context) {
   nv_va_config config;
   VAStatus status = nv_va_config_pool_get(drv, config_id, &config);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   const nv_decode_codec_caps* caps = &drv->profiles.hardware.codecs[config.desc.codec];
   if (!nv_decode_picture_fits(caps, width, height)) {
      return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
   }

   nv_va_context* obj = calloc(1, sizeof *obj);
   if (!obj) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   if (pthread_mutex_init(&obj->lock, nullptr)) {
      free(obj);
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   obj->drv = drv;
   obj->refs = 1;
   obj->codec = drv->profiles.frontend[config.desc.codec];
   obj->decoder = (nv_decoder){
       .ops = drv->profiles.backend[config.desc.codec],
       .dev = drv->rm,
       .drm_info = drv->decode_info,
       .have_drm_info = drv->have_decode_info,
       .copy = &drv->copy,
   };
   if (!obj->codec || !obj->decoder.ops) {
      nv_va_context_free(obj);
      return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
   }
   NV_LOG(NV_LOG_DEBUG, "selected decoder %s", obj->decoder.ops->name);
   if (obj->codec->state_size) {
      obj->state = calloc(1, obj->codec->state_size);
      if (!obj->state) {
         nv_va_context_free(obj);
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
   }
   obj->config = config;
   obj->width = width;
   obj->height = height;
   obj->flags = flag;

   pthread_mutex_lock(&drv->lock);
   status = nv_va_pool_insert(drv, &drv->contexts, obj, context);
   if (status == VA_STATUS_SUCCESS) {
      obj->id = *context;
   }
   pthread_mutex_unlock(&drv->lock);
   if (status != VA_STATUS_SUCCESS) {
      nv_va_context_free(obj);
   }
   return status;
}

VAStatus nv_va_context_pool_destroy(nv_driver* drv, VAContextID context) {
   pthread_mutex_lock(&drv->lock);
   nv_va_context* obj = nv_va_pool_remove(&drv->contexts, context);
   pthread_mutex_unlock(&drv->lock);
   if (!obj) {
      return VA_STATUS_ERROR_INVALID_CONTEXT;
   }
   nv_va_drain_context_jobs(drv, obj);
   if (obj->decoder.ops && obj->decoder.ops->drain_worker) {
      obj->decoder.ops->drain_worker(&obj->decoder);
   }
   nv_va_context_unref(obj);
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_context_begin(nv_driver* drv, VAContextID id, VASurfaceID target) {
   nv_va_context* ctx = context_lock(drv, id);
   if (!ctx) {
      return VA_STATUS_ERROR_INVALID_CONTEXT;
   }
   VAStatus status = VA_STATUS_SUCCESS;
   if (ctx->picture) {
      status = VA_STATUS_ERROR_OPERATION_FAILED;
   } else {
      ctx->picture = calloc(1, ctx->codec->picture_size);
      if (!ctx->picture) {
         status = VA_STATUS_ERROR_ALLOCATION_FAILED;
      } else {
         ctx->picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
         status = ctx->picture->target ? ctx->codec->begin(ctx) : VA_STATUS_ERROR_INVALID_SURFACE;
         if (status != VA_STATUS_SUCCESS) {
            release_picture(ctx, false);
         }
      }
   }
   context_unlock(ctx);
   return status;
}

VAStatus nv_va_context_render(nv_driver* drv, VAContextID id, const VABufferID* buffers, uint32_t count) {
   nv_va_context* ctx = context_lock(drv, id);
   if (!ctx) {
      return VA_STATUS_ERROR_INVALID_CONTEXT;
   }
   if (!ctx->picture) {
      context_unlock(ctx);
      return VA_STATUS_ERROR_OPERATION_FAILED;
   }

   VAStatus status = VA_STATUS_SUCCESS;
   for (uint32_t i = 0; i < count; ++i) {
      nv_va_buffer* buffer = nv_va_buffer_pool_lock(drv, buffers[i]);
      if (!buffer) {
         status = VA_STATUS_ERROR_INVALID_BUFFER;
      } else {
         if (buffer->context != id || buffer->maps || !buffer->count) {
            status = VA_STATUS_ERROR_INVALID_BUFFER;
         } else {
            status = ctx->codec->process_buffer(ctx, buffer);
         }
         pthread_mutex_unlock(&buffer->lock);
      }
      if (status != VA_STATUS_SUCCESS) {
         release_picture(ctx, false);
         break;
      }
   }
   context_unlock(ctx);
   return status;
}

VAStatus nv_va_context_end(nv_driver* drv, VAContextID id) {
   nv_va_context* ctx = context_lock(drv, id);
   if (!ctx) {
      return VA_STATUS_ERROR_INVALID_CONTEXT;
   }
   if (!ctx->picture) {
      context_unlock(ctx);
      return VA_STATUS_ERROR_OPERATION_FAILED;
   }

   VAStatus status = ctx->codec->finish(ctx);
   if (status == VA_STATUS_SUCCESS) {
      status = nv_va_submit_picture(ctx, ctx->picture);
   }
   release_picture(ctx, status == VA_STATUS_SUCCESS);
   context_unlock(ctx);
   return status;
}
