#ifndef NV_VA_CONTEXT_H
#define NV_VA_CONTEXT_H

#include <pthread.h>
#include <stdint.h>

#include <va/va.h>

#include "buffer.h"
#include "config.h"
#include "video/decoder.h"

typedef struct nv_va_context nv_va_context;

typedef struct nv_va_codec_ops {
   size_t state_size;
   size_t picture_size;
   bool variable_reference_size;
   VAStatus (*surface_attributes)(const nv_decode_codec_caps* caps, VASurfaceAttrib* attrs, uint32_t* count);
   VAStatus (*begin)(nv_va_context* ctx);
   VAStatus (*process_buffer)(nv_va_context* ctx, const nv_va_buffer* buffer);
   VAStatus (*finish)(nv_va_context* ctx);
   void (*release)(nv_va_context* ctx, bool submitted);
} nv_va_codec_ops;

struct nv_va_context {
   nv_driver* drv;
   VAContextID id;
   nv_decoder decoder;
   pthread_mutex_t lock;
   uint32_t refs; /* protected by drv->lock */
   const nv_va_codec_ops* codec;
   void* state;
   nv_picture* picture;
   nv_va_config config;
   uint32_t width, height;
   int32_t flags;
};

VAStatus nv_va_set_display_target(nv_va_context* ctx, VASurfaceID id);
nv_surface* nv_va_reference(nv_va_context* ctx, VASurfaceID id, uint32_t fourcc);
nv_surface* nv_va_reference_alt(nv_va_context* ctx, VASurfaceID id, uint32_t fourcc, uint32_t alt_fourcc);
nv_surface* nv_va_nv12_reference(nv_va_context* ctx, VASurfaceID id);
VAStatus nv_va_nv12_attributes(const nv_decode_codec_caps* caps, VASurfaceAttrib* attrs, uint32_t* count);

void nv_va_context_free(void* object);
void nv_va_context_ref(nv_va_context* ctx);
void nv_va_context_unref(nv_va_context* ctx);
VAStatus nv_va_context_begin(nv_driver* drv, VAContextID id, VASurfaceID target);
VAStatus nv_va_context_render(nv_driver* drv, VAContextID id, const VABufferID* buffers, uint32_t count);
VAStatus nv_va_context_end(nv_driver* drv, VAContextID id);

VAStatus nv_va_context_pool_create(nv_driver* drv, VAConfigID config_id, uint32_t width, uint32_t height, int32_t flag, VAContextID* context);
VAStatus nv_va_context_pool_destroy(nv_driver* drv, VAContextID context);

#endif
