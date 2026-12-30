#ifndef NV_VA_IMAGE_H
#define NV_VA_IMAGE_H

#include <stdatomic.h>
#include <stdint.h>

#include <va/va.h>

#include "rm/profile.h"
#include "video/fence.h"
#include "video/surface.h"

typedef struct nv_driver nv_driver;

typedef struct nv_va_image {
   nv_driver* drv;
   VAImage desc;
   uint32_t drm_fourcc;
   nv_surface_storage* storage;
   nv_fence last_write;
   _Atomic uint32_t refs;
} nv_va_image;

uint32_t nv_va_image_format_count(void);
VAStatus nv_va_image_query_formats(const rm_profile* profile, VAImageFormat* format_list, int32_t* num_formats);
VAStatus nv_va_image_create(nv_driver* drv, const VAImageFormat* format, int32_t width, int32_t height, VAImage* image);
VAStatus nv_va_image_destroy(nv_driver* drv, VAImageID image_id);
VAStatus nv_va_image_get(nv_driver* drv, VASurfaceID surface_id, int32_t x, int32_t y, uint32_t width, uint32_t height, VAImageID image_id);
void nv_va_image_free(void* object);

#endif
