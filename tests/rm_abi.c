/* Print Linux RM wire sizes using one NVIDIA source checkout at a time. */
#include <stddef.h>
#include <nvos.h>
#include <nv-ioctl.h>
#include <nvlimits.h>
#include <class/cl2080.h>
#include <ctrl/ctrl0080/ctrl0080gpu.h>
#include <ctrl/ctrl2080/ctrl2080gpu.h>
#include <ctrl/ctrl2080/ctrl2080mc.h>
#include <stdint.h>
#include <stdio.h>
#if __has_include(<alloc/alloc_channel.h>)
#include <alloc/alloc_channel.h>
#else
/* R515 and R520 keep the channel definition in nvos.h. */
typedef NV_CHANNELGPFIFO_ALLOCATION_PARAMETERS NV_CHANNEL_ALLOC_PARAMS;
#endif
#include <class/cl0080.h>
#include <class/clc06f.h>
#if __has_include(<class/clca6f.h>)
#include <class/clca6f.h>
#endif
#include <ctrl/ctrl0000/ctrl0000gpu.h>
#include <ctrl/ctrl0000/ctrl0000unix.h>
#include <class/cl0070.h>
#if __has_include(<ctrl/ctrl0080/ctrl0080nvdec.h>)
#include <ctrl/ctrl0080/ctrl0080nvdec.h>
#else
#include <ctrl/ctrl0080/ctrl0080bsp.h>
#endif
#include <ctrl/ctrl2080/ctrl2080gsp.h>
#include <nv-unix-nvos-params-wrappers.h>
#include <nvkms-kapi-private.h>
#include "../src/va/drm/nv_drm.h"

#define SIZE(t) printf("%-46s %#zx\n", #t, sizeof(t))
#define FIELD(t, f) printf("%-46s %#zx\n", #t "." #f, offsetof(t, f))

int32_t main(void)
{
    SIZE(nv_ioctl_card_info_t[NV_MAX_DEVICES]);
    SIZE(nv_ioctl_card_info_t);
    SIZE(nv_ioctl_rm_api_version_t);
    SIZE(NVOS64_PARAMETERS);
    FIELD(NVOS64_PARAMETERS, status);
    SIZE(NVOS54_PARAMETERS);
    SIZE(NVOS00_PARAMETERS);
    SIZE(NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS);
    SIZE(NV0080_ALLOC_PARAMETERS);
    SIZE(NV2080_ALLOC_PARAMETERS);
    SIZE(NV2080_CTRL_GPU_GET_NAME_STRING_PARAMS);
    SIZE(NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS);
    SIZE(NV2080_CTRL_GSP_GET_FEATURES_PARAMS);
    SIZE(NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS);
    SIZE(NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS);
#ifdef NV0080_CTRL_CMD_NVDEC_GET_CAPS_V2
    SIZE(NV0080_CTRL_NVDEC_GET_CAPS_PARAMS_V2);
#else
    SIZE(NV0080_CTRL_BSP_GET_CAPS_PARAMS_V2);
#endif
    SIZE(nv_ioctl_nvos02_parameters_with_fd);
    SIZE(nv_ioctl_nvos33_parameters_with_fd);
    SIZE(NVOS46_PARAMETERS);
    FIELD(NVOS46_PARAMETERS, dmaOffset);
    FIELD(NVOS46_PARAMETERS, status);
    SIZE(NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS);
    SIZE(NV_MEMORY_ALLOCATION_PARAMS);
    FIELD(NV_MEMORY_ALLOCATION_PARAMS, size);
    FIELD(NV_MEMORY_ALLOCATION_PARAMS, alignment);
    SIZE(NV_CHANNEL_ALLOC_PARAMS);
    FIELD(NV_CHANNEL_ALLOC_PARAMS, gpFifoOffset);
    FIELD(NV_CHANNEL_ALLOC_PARAMS, gpFifoEntries);
    FIELD(NV_CHANNEL_ALLOC_PARAMS, hVASpace);
    FIELD(NV_CHANNEL_ALLOC_PARAMS, hUserdMemory);
    FIELD(NV_CHANNEL_ALLOC_PARAMS, userdOffset);
    FIELD(NV_CHANNEL_ALLOC_PARAMS, engineType);
#ifdef NV0080_CTRL_CMD_NVDEC_GET_CAPS_V2
    SIZE(NV_NVDEC_ALLOCATION_PARAMETERS);
#else
    SIZE(NV_BSP_ALLOCATION_PARAMETERS);
#endif
    FIELD(Nvc06fControl, GPPut);
#if __has_include(<class/clca6f.h>)
    FIELD(Nvca6fControl, GPPut);
#endif
    SIZE(NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS);
    SIZE(NV0000_CTRL_OS_UNIX_IMPORT_OBJECT_FROM_FD_PARAMS);
    SIZE(nv_ioctl_export_to_dma_buf_fd_t);
    SIZE(struct NvKmsKapiPrivImportMemoryParams);
    SIZE(struct drm_nvidia_get_dev_info_params);
    SIZE(struct drm_nvidia_gem_import_nvkms_memory_params);
    SIZE(struct drm_nvidia_gem_export_nvkms_memory_params);
}
