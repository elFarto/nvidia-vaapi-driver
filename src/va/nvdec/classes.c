#include "rm/video_classes.h"

#include <stddef.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clc3b5.h>
#include <classes/dma-copy/clc5b5.h>
#include <classes/dma-copy/clc6b5.h>
#include <classes/dma-copy/clc7b5.h>
#include <classes/dma-copy/clc8b5.h>
#include <classes/dma-copy/clc9b5.h>
#include <classes/dma-copy/clcab5.h>

#include "copy.h"
#include "nvdec.h"

/* Preferred classes first. Keep allocation limits separate from coded picture limits. */
const nv_video_class nv_video_classes[] = {
    {.decoder = NVCFB0_VIDEO_DECODER, .max_surface_size = 8192},
    {.decoder = NVC9B0_VIDEO_DECODER, .max_surface_size = 8192},
    {.decoder = NVC7B0_VIDEO_DECODER, .max_surface_size = 8192},
    {.decoder = NVC6B0_VIDEO_DECODER, .max_surface_size = 8192},
    {.decoder = NVB8B0_VIDEO_DECODER, .max_surface_size = 8192},
    {.decoder = NVC4B0_VIDEO_DECODER, .max_surface_size = 8192},
    {.decoder = NVC3B0_VIDEO_DECODER, .max_surface_size = 8192},
    {.decoder = NVC2B0_VIDEO_DECODER, .max_surface_size = 8192},
    {.decoder = NVC1B0_VIDEO_DECODER, .max_surface_size = 4096},
    {.decoder = GK104_MSVLD, .reconstruction = GK104_MSPDEC, .presentation = GF100_MSPPP, .max_surface_size = 4096},
    {0},
};

const uint32_t nv_copy_classes[] = {
    BLACKWELL_DMA_COPY_B, BLACKWELL_DMA_COPY_A, HOPPER_DMA_COPY_A,
    AMPERE_DMA_COPY_B, AMPERE_DMA_COPY_A, TURING_DMA_COPY_A,
    VOLTA_DMA_COPY_A, PASCAL_DMA_COPY_B, KEPLER_DMA_COPY_A, 0,
};

bool nv_copy_class_supported(uint32_t cls) {
   for (const uint32_t* copy = nv_copy_classes; *copy; ++copy) {
      if (*copy == cls) {
         return true;
      }
   }
   return false;
}

const nv_video_class* nv_video_class_find(uint32_t cls) {
   for (const nv_video_class* video = nv_video_classes; video->decoder; ++video) {
      if (video->decoder == cls) {
         return video;
      }
   }
   return nullptr;
}

bool nvdec_class_supported(uint32_t cls) {
   const nv_video_class* video = nv_video_class_find(cls);
   return video && !video->reconstruction;
}

const nvdec_features* nvdec_features_for_class(uint32_t decoder) {
   static const nvdec_features base = {0};
   static const nvdec_features intra = {.intra_top = true};
   static const nvdec_features extended = {
       .new_h264 = true,
       .extended_setup = true,
       .wide_addresses = true,
       .scratch_4dc = true,
       .intra_top = true,
       .always_set_display = true,
       .layout_8bit = 9,
       .layout_high_depth = 2,
   };
   switch (decoder) {
      case NVCFB0_VIDEO_DECODER:
         return &extended;
      case NVB8B0_VIDEO_DECODER:
      case NVC6B0_VIDEO_DECODER:
      case NVC7B0_VIDEO_DECODER:
      case NVC9B0_VIDEO_DECODER:
         return &intra;
      default:
         return &base;
   }
}
