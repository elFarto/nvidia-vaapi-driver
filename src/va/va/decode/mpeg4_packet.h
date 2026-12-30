#ifndef NV_VA_MPEG4_PACKET_H
#define NV_VA_MPEG4_PACKET_H

#include "video/mpeg4.h"
#include <stdint.h>
#include <va/va.h>

VAStatus nv_va_mpeg4_repack(nv_picture_mpeg4* pic, uint32_t header_bits, uint32_t quant, bool reversible, bool h263);

#endif
