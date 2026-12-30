#ifndef NV_DRM_FOURCC_H
#define NV_DRM_FOURCC_H

#include <drm_fourcc.h>

/* NVIDIA's kernel DRM driver defines this locally when libdrm lacks it. */
#ifndef DRM_FORMAT_P212
#define DRM_FORMAT_P212 fourcc_code('P', '2', '1', '2')
#endif
#ifndef DRM_FORMAT_P410
#define DRM_FORMAT_P410 fourcc_code('P', '4', '1', '0')
#endif
#ifndef DRM_FORMAT_P412
#define DRM_FORMAT_P412 fourcc_code('P', '4', '1', '2')
#endif

#endif
