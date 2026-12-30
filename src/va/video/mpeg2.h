#ifndef NV_PICTURE_MPEG2_H
#define NV_PICTURE_MPEG2_H

#include <classes/video/nvdec_drv.h>

#include "picture.h"

enum { MPEG2_FORWARD, MPEG2_BACKWARD };

typedef struct nv_picture_mpeg2 {
   nv_picture base;
   nvdec_mpeg2_pic_s setup;
} nv_picture_mpeg2;

#endif
