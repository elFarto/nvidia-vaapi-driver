#ifndef NV_PICTURE_H264_H
#define NV_PICTURE_H264_H

#include <classes/video/nvdec_drv.h>
#include <stdint.h>

#include "picture.h"

typedef struct nv_picture_h264 {
   nv_picture base;
   nvdec_h264_pic_s setup;
   uint32_t max_refs;
   uint8_t bit_depth;
   bool intra_pic_flag;
   bool mbaff_stream;
   nvdec_dpb_entry_s first_field; /* reference on the current target, if present */
} nv_picture_h264;

#endif
