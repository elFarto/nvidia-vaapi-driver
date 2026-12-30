#ifndef NV_VA_DRM_NV_DRM_H
#define NV_VA_DRM_NV_DRM_H

/* NVIDIA renamed the DRM UAPI header between R580 and R615. */
#if __has_include(<nv_drm_common_ioctl.h>)
#include <nv_drm_common_ioctl.h>
#else
#include <nvidia-drm-ioctl.h>
#endif

#endif
