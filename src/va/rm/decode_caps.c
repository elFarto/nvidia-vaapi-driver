#include "decode_caps.h"

#include <errno.h>
#include <stdint.h>

#include <class/cl2080.h>
#include <ctrl/ctrl0080/ctrl0080nvdec.h>

#include "../../common/nvdec_caps.h"
#include "device.h"
#include "transport.h"
#include "video_classes.h"

bool nv_decode_picture_fits(const nv_decode_codec_caps* caps, uint32_t width, uint32_t height) {
   if (!width || !height || width > caps->max_width || height > caps->max_height) {
      return false;
   }
   uint64_t columns = (width + 15ull) / 16;
   uint64_t rows = (height + 15ull) / 16;
   return !caps->max_mbs || columns * rows <= caps->max_mbs;
}

static nv_decode_codec_caps picture_limits(uint32_t width, uint32_t height, uint32_t mbs, uint8_t depth) {
   return (nv_decode_codec_caps){
       .supported = true,
       .max_width = width,
       .max_height = height,
       .max_mbs = mbs,
       .max_bit_depth = depth,
       .chroma = NV_DECODE_CHROMA_420,
   };
}

/* Class branches and the differences between CUVID and VDPAU are recorded
 * in docs/nvdec-capabilities.md. Keep the split decoder's tighter limits. */
static void class_limits(const nv_video_class* video, nv_decode_codec_caps* codecs) {
   codecs[NV_DECODE_CODEC_MPEG4] = picture_limits(2048, 2048, 8192, 8);
   codecs[NV_DECODE_CODEC_VC1] = picture_limits(2048, 2048, 8190, 8);
   if (video->reconstruction) {
      codecs[NV_DECODE_CODEC_MPEG1] = codecs[NV_DECODE_CODEC_MPEG2] = picture_limits(4032, 4048, 65536, 8);
      codecs[NV_DECODE_CODEC_H264] = picture_limits(4032, 4080, 65536, 8);
      return;
   }

   codecs[NV_DECODE_CODEC_MPEG1] = codecs[NV_DECODE_CODEC_MPEG2] = picture_limits(4080, 4080, 65280, 8);
   if (video->decoder == NVCFB0_VIDEO_DECODER) {
      codecs[NV_DECODE_CODEC_H264] = picture_limits(8192, 8192, 262144, 10);
      codecs[NV_DECODE_CODEC_H264].chroma |= NV_DECODE_CHROMA_422;
   } else {
      codecs[NV_DECODE_CODEC_H264] = picture_limits(4096, 4096, 65536, 8);
   }
   codecs[NV_DECODE_CODEC_VP8] = picture_limits(4096, 4096, 65536, 8);
   if (video->decoder == NVC1B0_VIDEO_DECODER) {
      codecs[NV_DECODE_CODEC_HEVC] = picture_limits(4096, 4096, 65536, 12);
      codecs[NV_DECODE_CODEC_VP9] = picture_limits(4096, 4096, 65536, 8);
   } else {
      codecs[NV_DECODE_CODEC_HEVC] = picture_limits(8192, 8192, 262144, 12);
      codecs[NV_DECODE_CODEC_VP9] = picture_limits(8192, 8192, 262144, 12);
   }
   if (video->decoder != NVC1B0_VIDEO_DECODER && video->decoder != NVC2B0_VIDEO_DECODER && video->decoder != NVC3B0_VIDEO_DECODER) {
      codecs[NV_DECODE_CODEC_HEVC].chroma |= NV_DECODE_CHROMA_444;
   }
   if (video->decoder == NVCFB0_VIDEO_DECODER) {
      codecs[NV_DECODE_CODEC_HEVC].chroma |= NV_DECODE_CHROMA_422;
   }
   if (video->decoder >= NVC7B0_VIDEO_DECODER) {
      codecs[NV_DECODE_CODEC_AV1] = picture_limits(8192, 8192, 262144, 10);
   }
}

static void apply_bsp_caps(const nv_video_class* video, nv_decode_codec_caps* codecs, const uint8_t* caps) {
   if (nvdec_caps_h264_disabled(caps)) {
      codecs[NV_DECODE_CODEC_H264] = (nv_decode_codec_caps){0};
   }
   if (nvdec_caps_hevc_disabled(caps)) {
      codecs[NV_DECODE_CODEC_HEVC] = (nv_decode_codec_caps){0};
   }
   if (video->decoder != NVC1B0_VIDEO_DECODER && !nvdec_caps_vp8_supported(caps)) {
      codecs[NV_DECODE_CODEC_VP8] = (nv_decode_codec_caps){0};
   }
   if (video->decoder >= NVC9B0_VIDEO_DECODER && nvdec_caps_av1_disabled(caps)) {
      codecs[NV_DECODE_CODEC_AV1] = (nv_decode_codec_caps){0};
   }
   if (video->decoder >= NVC9B0_VIDEO_DECODER && nvdec_caps_vp9_disabled(caps)) {
      codecs[NV_DECODE_CODEC_VP9] = (nv_decode_codec_caps){0};
   } else if (codecs[NV_DECODE_CODEC_VP9].supported && !nvdec_caps_vp9_high_supported(caps)) {
      codecs[NV_DECODE_CODEC_VP9].max_bit_depth = 8;
   }
}

int32_t rm_decode_caps_resolve(uint32_t decoder, const uint8_t* bsp_caps, size_t bsp_caps_size, nv_decode_caps* out) {
   if (!out) {
      return -EINVAL;
   }
   *out = (nv_decode_caps){0};
   const nv_video_class* video = nv_video_class_find(decoder);
   if (!video) {
      return -ENOTSUP;
   }
   if (bsp_caps && bsp_caps_size < 5) {
      return -EINVAL;
   }
   class_limits(video, out->codecs);
   if (bsp_caps) {
      apply_bsp_caps(video, out->codecs, bsp_caps);
   }
   for (size_t i = 0; i < NV_DECODE_CODEC_COUNT; ++i) {
      if (out->codecs[i].supported) {
         out->codecs[i].max_surface_width = video->max_surface_size;
         out->codecs[i].max_surface_height = video->max_surface_size;
      }
   }
   return 0;
}

int32_t rm_decode_caps_query(rm_device* dev, nv_decode_caps* out) {
   if (!dev || !out) {
      return -EINVAL;
   }

   NV0080_CTRL_NVDEC_GET_CAPS_PARAMS_V2 caps = {
       .instanceId = NV2080_ENGINE_TYPE_NVDEC_IDX(dev->profile.engine),
   };
   int32_t rc = rm_control(dev, dev->device, NV0080_CTRL_CMD_NVDEC_GET_CAPS_V2, &caps, sizeof caps);
   if (rc) {
      NV0080_CTRL_NVDEC_GET_CAPS_PARAMS legacy = {
          .capsTblSize = NV0080_CTRL_NVDEC_CAPS_TBL_SIZE,
          .capsTbl = (NvP64)caps.capsTbl,
          .instanceId = NV2080_ENGINE_TYPE_NVDEC_IDX(dev->profile.engine),
      };
      rc = rm_control(dev, dev->device, NV0080_CTRL_CMD_NVDEC_GET_CAPS, &legacy, sizeof legacy);
      if (rc) {
         return rc;
      }
   }

   return rm_decode_caps_resolve(dev->profile.decoder, caps.capsTbl, sizeof caps.capsTbl, out);
}
