#ifndef NV_H264_NVDEC_H
#define NV_H264_NVDEC_H

#include <stdint.h>
#include "video/decoder.h"
#include "h264.h"
#include "nvdec.h"

typedef struct h264_nvdec_job {
   nvdec_status_check check;
   nvdec_h264_pic_s p;
   h264_state next;
   uint32_t sequence;
} h264_nvdec_job;

extern const nv_decoder_ops nv_h264_nvdec_ops;
int32_t nv_h264_nvdec_job_retire(nv_decoder* dec, nv_job* job);

#endif
