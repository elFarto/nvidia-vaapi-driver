#ifndef NV_PICTURE_VC1_H
#define NV_PICTURE_VC1_H

#include <classes/video/nvdec_drv.h>

#include "picture.h"

enum { VC1_FORWARD, VC1_BACKWARD };

typedef struct nv_picture_vc1 {
   nv_picture base;
   nvdec_vc1_pic_s setup;
   syntax_vc1_ptype_e type;
} nv_picture_vc1;

#endif
