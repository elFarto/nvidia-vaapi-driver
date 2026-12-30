#ifndef NV_PICTURE_MPEG4_H
#define NV_PICTURE_MPEG4_H

#include <classes/video/nvdec_drv.h>

#include "picture.h"

enum { MPEG4_FORWARD, MPEG4_BACKWARD };
enum { MPEG4_I, MPEG4_P, MPEG4_B };

typedef struct nv_picture_mpeg4 {
   nv_picture base;
   nvdec_mpeg4_pic_s setup;
} nv_picture_mpeg4;

#endif
