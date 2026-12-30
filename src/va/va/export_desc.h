#ifndef NV_VA_EXPORT_DESC_H
#define NV_VA_EXPORT_DESC_H

#include <stdint.h>

#include <va/va_drmcommon.h>

#include "video/presentation.h"

int32_t nv_va_export_fill_descriptor(const nv_layout* layout, uint32_t va_fourcc, uint32_t flags, const nv_export_object* objects,
                                     const nv_presentation_policy* policy, VADRMPRIME3SurfaceDescriptor* out);

#endif
