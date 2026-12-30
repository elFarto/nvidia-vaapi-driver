#ifndef NV_PICTURE_VP8_H
#define NV_PICTURE_VP8_H

#include <classes/video/nvdec_drv.h>

#include "picture.h"

enum {
   VP8_REF_GOLDEN = VP8_GOLDEN_FRAME_SFC,
   VP8_REF_ALTREF = VP8_ALTREF_FRAME_SFC,
   VP8_REF_LAST = VP8_LAST_FRAME_SFC,
};

typedef struct nv_picture_vp8 {
   nv_picture base;
   nvdec_vp8_pic_s setup;
} nv_picture_vp8;

#endif
