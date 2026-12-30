#ifndef NV_RM_DECODE_CAPS_H
#define NV_RM_DECODE_CAPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct rm_device rm_device;

enum nv_decode_codec {
   NV_DECODE_CODEC_MPEG1,
   NV_DECODE_CODEC_MPEG2,
   NV_DECODE_CODEC_MPEG4,
   NV_DECODE_CODEC_VC1,
   NV_DECODE_CODEC_H264,
   NV_DECODE_CODEC_HEVC,
   NV_DECODE_CODEC_VP8,
   NV_DECODE_CODEC_VP9,
   NV_DECODE_CODEC_AV1,
   NV_DECODE_CODEC_COUNT,
};

enum nv_decode_chroma {
   NV_DECODE_CHROMA_420 = 1u << 0,
   NV_DECODE_CHROMA_422 = 1u << 1,
   NV_DECODE_CHROMA_444 = 1u << 2,
};

typedef struct nv_decode_codec_caps {
   bool supported;
   uint32_t max_width;  /* maximum coded picture width */
   uint32_t max_height; /* maximum coded picture height */
   uint32_t max_mbs;    /* 16x16 blocks per coded picture, independent of surface padding */
   uint32_t max_surface_width;
   uint32_t max_surface_height;
   uint8_t max_bit_depth;
   uint32_t chroma;
} nv_decode_codec_caps;

typedef struct nv_decode_caps {
   nv_decode_codec_caps codecs[NV_DECODE_CODEC_COUNT];
} nv_decode_caps;

bool nv_decode_picture_fits(const nv_decode_codec_caps* caps, uint32_t width, uint32_t height);
int32_t rm_decode_caps_resolve(uint32_t decoder, const uint8_t* bsp_caps, size_t bsp_caps_size, nv_decode_caps* out);
int32_t rm_decode_caps_query(rm_device* dev, nv_decode_caps* out);

#endif
