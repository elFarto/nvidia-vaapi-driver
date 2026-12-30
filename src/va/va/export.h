#ifndef NV_VA_EXPORT_H
#define NV_VA_EXPORT_H

#include <stdint.h>

#include <va/va.h>

#include "driver.h"

VAStatus nv_va_export_surface(nv_driver* drv, VASurfaceID surface_id, uint32_t mem_type, uint32_t flags, void* descriptor);

#endif
