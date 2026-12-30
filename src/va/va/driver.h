#ifndef NV_VA_DRIVER_H
#define NV_VA_DRIVER_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include <va/va_backend.h>

#include "config.h"
#include "gpu_select.h"
#include "pool.h"
#include "nvdec/copy.h"
#include "rm/decode_caps.h"
#include "rm/device.h"
#include "surface.h"
#include "video/job.h"

struct nv_quarantine_node;

typedef struct nv_driver {
   int32_t drm_fd;
   uint32_t decode_minor_number;
   nv_drm_device_info decode_info;
   bool have_decode_info;
   bool wait_on_end_picture;
   nv_presentation_policy presentation;
   const char* gpu_source;

   rm_device* rm;
   nv_copy_context copy;
   nv_va_profiles profiles;
   nv_va_pool configs, contexts, buffers, images;
   nv_va_surface_pool surfaces;
   struct nv_quarantine_node* quarantine; /* released after RM teardown */
   nv_job_registry jobs;
   pthread_mutex_t export_lock;
   int32_t export_drm_fd;
   uint32_t next_id; /* monotonically increasing, 0xffffffff reserved */
   pthread_mutex_t lock;
} nv_driver;

int32_t nv_driver_open(VADriverContextP ctx, nv_driver** out);
int32_t nv_driver_export_drm_fd(nv_driver* drv);
void nv_driver_close(nv_driver* drv);
void nv_va_init_vtable(VADriverContextP ctx, nv_driver* drv);

__attribute__((visibility("default"))) VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

#endif
