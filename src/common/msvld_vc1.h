#ifndef NV_MSVLD_VC1_H
#define NV_MSVLD_VC1_H

#include <stdint.h>
#include <classes/video/nvdec_drv.h>

/* R470 GK104 VC-1. MSVLD takes the compact sequence/entry
 * header and MSPDEC shares the packed picture flags with the newer ABI. */
struct vc1_bsp {
    uint16_t width, height;
    uint8_t profile, postprocflag, pulldown, interlaced;
    uint8_t tfcntrflag, finterpflag, psf, tile;
    uint8_t multires, syncmarker, rangered, maxbframes;
    uint8_t dquant, panscan_flag, refdist_flag, quantizer;
    uint8_t extended_mv, extended_dmv, overlap, vstransform;
};

struct vc1_vp {
    uint32_t bucket_size, coloc_size, ring_size, stride1, stride2, ofs[6];
    uint16_t width, height;
    uint8_t profile, loopfilter, fastuvmc, dquant;
    uint8_t overlap, quantizer, u36, pad2;
};

_Static_assert(sizeof(struct vc1_bsp) == 24, "VC-1 MSVLD header");
_Static_assert(sizeof(struct vc1_vp) == 56, "VC-1 MSPDEC descriptor");

/* R470 0x1dc78. Store 192 bytes per macroblock for an even row count.
 * The descriptor reports the allocation in 256-byte units. */
static inline uint32_t mspdec_vc1_coloc_units(uint32_t width_mb, uint32_t height_mb)
{
    return (192 * width_mb * ((height_mb + 1) & ~1u) + 255) / 256;
}

static inline struct vc1_bsp msvld_vc1_header(const nvdec_vc1_pic_s *p)
{
    return (struct vc1_bsp){
        .width = p->FrameWidth, .height = p->FrameHeight,
        .profile = p->profile, .postprocflag = p->postprocflag,
        .pulldown = p->pulldown, .interlaced = p->interlace,
        .tfcntrflag = p->tfcntrflag, .finterpflag = p->finterpflag,
        .psf = p->psf, .tile = 0,
        .multires = p->multires, .syncmarker = p->syncmarker,
        .rangered = p->rangered, .maxbframes = p->maxbframes,
        .dquant = p->dquant, .panscan_flag = p->panscan_flag,
        .refdist_flag = p->refdist_flag, .quantizer = p->quantizer,
        .extended_mv = p->extended_mv, .extended_dmv = p->extended_dmv,
        .overlap = p->overlap, .vstransform = p->vstransform,
    };
}

#endif
