#ifndef NV_H264_NEW_NVDEC_H
#define NV_H264_NEW_NVDEC_H

#include "video/decoder.h"
#include "video/h264.h"

enum { NV_H264_NEW_SETUP_BYTES = 0x200 + 224 };

void nv_h264_new_build_setup(uint8_t setup[NV_H264_NEW_SETUP_BYTES], const nv_picture_h264* pic, const nvdec_h264_pic_s* p, const nv_layout* layout,
                             uint32_t stream_len);
extern const nv_decoder_ops nv_h264_new_nvdec_ops;

#endif
