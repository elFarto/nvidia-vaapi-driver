#ifndef NV_MSVLD_MPEG4_H
#define NV_MSVLD_MPEG4_H

#include <stdint.h>

/* R470 GK104 MPEG-4 Part 2. MSVLD uses a compact BSP header and MSPDEC a
 * compact VP descriptor, matching the GTX 760 trace. */
struct mpeg4_bsp {
    uint16_t width, height;
    uint8_t vop_time_increment_bits, interlaced, resync_marker_disable;
};

struct mpeg4_vp {
    uint32_t width, height, stride1, stride2, ofs[6];
    uint32_t bucket_size, unknown1, unknown2, ring_size;
    uint32_t trd[2], trb[2], divx_flags;
    uint16_t fcode_forward, fcode_backward;
    uint8_t interlaced, quant_type, quarter_sample, short_video_header;
    uint8_t output_layout, ptype, rnd, alternate_scan, top_field;
    uint8_t reserved[3];
    uint8_t intra[64], nonintra[64];
};

_Static_assert(sizeof(struct mpeg4_bsp) == 8, "MPEG-4 MSVLD header");
_Static_assert(sizeof(struct mpeg4_vp) == 220, "MPEG-4 MSPDEC descriptor");

#endif
