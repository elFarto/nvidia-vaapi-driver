#ifndef NV_VA_GPU_SELECT_H
#define NV_VA_GPU_SELECT_H

#include <stdint.h>
#include "video/presentation.h"

typedef struct nv_gpu_selection {
   const rm_card_info* card;
   nv_presentation_mode presentation;
   const char* source;
} nv_gpu_selection;

int32_t nv_gpu_select(const rm_inventory* inventory, const nv_drm_device_info* drm_info, const char* nvd_gpu, nv_gpu_selection* out);
const char* nv_presentation_mode_name(nv_presentation_mode mode);

#endif
