#ifndef NV_MPEG2_MSPDEC_H
#define NV_MPEG2_MSPDEC_H

#include <stdint.h>
#include "video/decoder.h"

/* Ring, setup and stream are byte offsets in the shared mapping. */
typedef struct mpeg2_mspdec_workspace {
   uint32_t width_mb, height_mb, parse_control;
   uint32_t bucket_bytes, ring, ring_bytes, setup, stream;
   uint64_t bytes;
} mpeg2_mspdec_workspace;

int32_t mpeg2_mspdec_layout(nv_dimensions coded, const nv_bitstream* stream, mpeg2_mspdec_workspace* out);

extern const nv_decoder_ops nv_mpeg2_mspdec_ops;

#endif
