#ifndef NV_VC1_NVDEC_H
#define NV_VC1_NVDEC_H

#include "video/decoder.h"

typedef struct vc1_workspace {
   uint32_t scratch_bytes, history_units;
   uint64_t coloc_offset, bytes;
} vc1_workspace;

vc1_workspace vc1_nvdec_workspace(uint32_t width_mb, uint32_t height_mb);

extern const nv_decoder_ops nv_vc1_nvdec_ops;

#endif
