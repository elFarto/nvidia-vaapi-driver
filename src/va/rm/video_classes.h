#ifndef NV_VA_RM_VIDEO_CLASSES_H
#define NV_VA_RM_VIDEO_CLASSES_H

#include <class/cla0b0.h>
#include <class/clb0b0.h>
#include <class/clb6b0.h>
#include <class/clb8b0.h>
#include <class/clc1b0.h>
#include <class/clc2b0.h>
#include <class/clc3b0.h>
#include <class/clc4b0.h>
#include <class/clc6b0.h>
#include <class/clc7b0.h>
#include <class/clc9b0.h>
#include <class/clcdb0.h>
#include <class/clceb0.h>
#include <class/clcfb0.h>
#include <class/cld1b0.h>
#include <class/cld2b0.h>

#include "profile.h"

enum {
   GK104_MSVLD = 0x95b1,
   GK104_MSPDEC = 0x95b2,
   GF100_MSPPP = 0x90b3,
};

typedef struct nv_video_class {
   uint32_t decoder, reconstruction, presentation;
   uint32_t max_surface_size;
} nv_video_class;

extern const nv_video_class nv_video_classes[];
extern const uint32_t nv_copy_classes[];
const nv_video_class* nv_video_class_find(uint32_t decoder);
bool nvdec_class_supported(uint32_t cls);

#endif
