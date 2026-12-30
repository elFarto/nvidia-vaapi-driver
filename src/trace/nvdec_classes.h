#ifndef COMPAT_NVDEC_CLASSES_H
#define COMPAT_NVDEC_CLASSES_H

#include <stdbool.h>
#include <stdint.h>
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

/* libvdpau_nvidia.so.580.196.11, table at 0x6ebe0. This is preference
 * order for discovery, not a list of supported firmware protocols. */
static const uint32_t vdpau_580_decoders[] = {
    NVD1B0_VIDEO_DECODER, NVCFB0_VIDEO_DECODER, NVCDB0_VIDEO_DECODER,
    NVC9B0_VIDEO_DECODER, NVB8B0_VIDEO_DECODER, NVC7B0_VIDEO_DECODER,
    NVC6B0_VIDEO_DECODER, NVC4B0_VIDEO_DECODER, NVC3B0_VIDEO_DECODER,
    NVC2B0_VIDEO_DECODER, NVC1B0_VIDEO_DECODER, NVB6B0_VIDEO_DECODER,
    NVB0B0_VIDEO_DECODER, NVA0B0_VIDEO_DECODER,
};

static inline bool decoder_class(uint32_t cls)
{
    for (uint32_t i = 0; i < sizeof vdpau_580_decoders / sizeof *vdpau_580_decoders; ++i)
        if (vdpau_580_decoders[i] == cls)
            return true;
    return cls == NVCEB0_VIDEO_DECODER || cls == NVD2B0_VIDEO_DECODER;
}

#endif
