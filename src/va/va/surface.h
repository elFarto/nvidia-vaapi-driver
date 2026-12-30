#ifndef NV_VA_SURFACE_H
#define NV_VA_SURFACE_H

#include <pthread.h>
#include <stdint.h>

#include <va/va.h>

#include "config.h"
#include "pool.h"
#include "rm/device.h"
#include "video/presentation.h"
#include "video/surface.h"

typedef struct nv_va_surface_error_slot nv_va_surface_error_slot;
typedef struct nv_driver nv_driver;

typedef struct nv_va_surface_pool {
   pthread_mutex_t lock;
   nv_va_pool objects;
   nv_va_surface_error_slot* errors;
   nv_driver* drv;
   int32_t (*retire_job)(nv_driver* drv, uint64_t job_id);
} nv_va_surface_pool;

int32_t nv_va_surface_pool_init(nv_va_surface_pool* pool, nv_driver* drv);
void nv_va_surface_pool_fini(nv_va_surface_pool* pool);

VAStatus nv_va_surface_desc_parse(const rm_profile* profile, uint32_t format, uint32_t width, uint32_t height, const VASurfaceAttrib* attribs,
                                  uint32_t num_attribs, uint32_t index, nv_surface_desc* out);
VAStatus nv_va_surface_import_parse(const rm_profile* profile, uint32_t format, uint32_t width, uint32_t height, const VASurfaceAttrib* attribs,
                                    uint32_t num_attribs, uint32_t index, nv_surface_import* out);
VAStatus nv_va_surface_pool_create(nv_va_surface_pool* pool, nv_driver* drv, uint32_t format, uint32_t width, uint32_t height, const VASurfaceAttrib* attribs,
                                   uint32_t num_attribs, uint32_t count, VASurfaceID* ids);
VAStatus nv_va_surface_pool_destroy(nv_va_surface_pool* pool, const VASurfaceID* ids, uint32_t count);
nv_surface* nv_va_surface_pool_get(nv_va_surface_pool* pool, VASurfaceID id);
uint32_t nv_va_fourcc_from_drm(uint32_t drm_fourcc);

VAStatus nv_va_surface_query_attributes(const rm_profile* profile, const nv_va_profiles* profiles, const nv_va_config* config,
                                        VASurfaceAttrib* attrib_list, uint32_t* num_attribs);
VAStatus nv_va_surface_get_attributes(const rm_profile* profile, const nv_va_profiles* profiles, const nv_va_config* config,
                                      VASurfaceAttrib* attrib_list, uint32_t num_attribs);
VAStatus nv_va_surface_query_error(nv_va_surface_pool* pool, VASurfaceID id, VAStatus error_status, void** error_info);
VAStatus nv_va_surface_wait(nv_va_surface_pool* pool, VASurfaceID id, uint64_t timeout_ns, VASurfaceStatus* status);
/* Wait/retire any pending write, then return with surface->lock held. */
VAStatus nv_va_surface_lock_ready(nv_va_surface_pool* pool, nv_surface* surface);

#endif
