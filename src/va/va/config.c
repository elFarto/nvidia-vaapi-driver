#include "config.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

#include "decode/av1.h"
#include "decode/h264.h"
#include "decode/hevc.h"
#include "decode/mpeg2.h"
#include "decode/mpeg4.h"
#include "decode/vc1.h"
#include "decode/vp8.h"
#include "decode/vp9.h"
#include "driver.h"
#include "drm/fourcc.h"

#include "drm/layout.h"
#include "nvdec/copy.h"

#define PROFILE_DESC(va_profile, nv_codec, depth, chroma_mask, formats) \
   {.profile = (va_profile), .entrypoint = VAEntrypointVLD, .codec = (nv_codec), .bit_depth = (depth), .chroma = (chroma_mask), .rt_formats = (formats)}

static const nv_va_profile_desc profile_descs[] = {
    PROFILE_DESC(VAProfileMPEG2Simple, NV_DECODE_CODEC_MPEG2, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileMPEG2Main, NV_DECODE_CODEC_MPEG2, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileH263Baseline, NV_DECODE_CODEC_MPEG4, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileMPEG4Simple, NV_DECODE_CODEC_MPEG4, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileMPEG4AdvancedSimple, NV_DECODE_CODEC_MPEG4, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileH264Main, NV_DECODE_CODEC_H264, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileH264High, NV_DECODE_CODEC_H264, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVC1Simple, NV_DECODE_CODEC_VC1, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVC1Main, NV_DECODE_CODEC_VC1, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVC1Advanced, NV_DECODE_CODEC_VC1, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileH264ConstrainedBaseline, NV_DECODE_CODEC_H264, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVP8Version0_3, NV_DECODE_CODEC_VP8, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileHEVCMain, NV_DECODE_CODEC_HEVC, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileHEVCMain10, NV_DECODE_CODEC_HEVC, 10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10),
    PROFILE_DESC(VAProfileVP9Profile0, NV_DECODE_CODEC_VP9, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420),
    PROFILE_DESC(VAProfileVP9Profile1, NV_DECODE_CODEC_VP9, 8, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444),
    PROFILE_DESC(VAProfileVP9Profile2, NV_DECODE_CODEC_VP9, 10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12),
    PROFILE_DESC(VAProfileVP9Profile3, NV_DECODE_CODEC_VP9, 10, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12),
    PROFILE_DESC(VAProfileHEVCMain12, NV_DECODE_CODEC_HEVC, 12, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_12),
    PROFILE_DESC(VAProfileHEVCMain422_10, NV_DECODE_CODEC_HEVC, 10, NV_DECODE_CHROMA_422, VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10),
    PROFILE_DESC(VAProfileHEVCMain422_12, NV_DECODE_CODEC_HEVC, 12, NV_DECODE_CHROMA_422, VA_RT_FORMAT_YUV422_12),
    PROFILE_DESC(VAProfileHEVCMain444, NV_DECODE_CODEC_HEVC, 8, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444),
    PROFILE_DESC(VAProfileHEVCMain444_10, NV_DECODE_CODEC_HEVC, 10, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10),
    PROFILE_DESC(VAProfileHEVCMain444_12, NV_DECODE_CODEC_HEVC, 12, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444_12),
    PROFILE_DESC(VAProfileAV1Profile0, NV_DECODE_CODEC_AV1, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10),
    PROFILE_DESC(VAProfileAV1Profile1, NV_DECODE_CODEC_AV1, 8, NV_DECODE_CHROMA_444, VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10),
    PROFILE_DESC(VAProfileH264High10, NV_DECODE_CODEC_H264, 10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10),
    PROFILE_DESC(VAProfileH264High422, NV_DECODE_CODEC_H264, 10, NV_DECODE_CHROMA_422, VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10),
};

#undef PROFILE_DESC

_Static_assert(sizeof profile_descs / sizeof *profile_descs <= NV_VA_MAX_PROFILES, "VA profile list does not fit the reported maximum");

static uint32_t rt_format_depth(uint32_t rt_format) {
   switch (rt_format) {
      case VA_RT_FORMAT_YUV420:
      case VA_RT_FORMAT_YUV422:
      case VA_RT_FORMAT_YUV444:
         return 8;
      case VA_RT_FORMAT_YUV420_10:
      case VA_RT_FORMAT_YUV422_10:
      case VA_RT_FORMAT_YUV444_10:
         return 10;
      case VA_RT_FORMAT_YUV420_12:
      case VA_RT_FORMAT_YUV422_12:
      case VA_RT_FORMAT_YUV444_12:
         return 12;
      default:
         return 0;
   }
}

static bool rt_format_supported(const rm_profile* profile, uint32_t rt_format, uint8_t max_bit_depth) {
   uint32_t depth = rt_format_depth(rt_format);
   if (!depth || max_bit_depth < depth) {
      return false;
   }
   size_t count;
   const nv_format* formats = nv_format_table(&count);
   for (size_t i = 0; i < count; ++i) {
      const nv_format* format = &formats[i];
      if (!(profile->surface_formats & (1u << i)) || format->plane_count < 2) {
         continue;
      }

      bool is_420 = format->plane_count >= 2 && format->planes[1].x_divisor == 2 && format->planes[1].y_divisor == 2;
      bool is_422 = format->plane_count >= 2 && format->planes[1].x_divisor == 2 && format->planes[1].y_divisor == 1;
      bool is_444 = format->planes[1].x_divisor == 1 && format->planes[1].y_divisor == 1;
      if (is_444 && nv_format_is_444_planar(format->fourcc) && !nv_copy_can_present(profile, false)) {
         continue;
      }
      switch (rt_format) {
         case VA_RT_FORMAT_YUV420:
            if (format->bit_depth == 8 && is_420) {
               return true;
            }
            break;
         case VA_RT_FORMAT_YUV422:
            if (format->bit_depth == 8 && is_422) {
               return true;
            }
            break;
         case VA_RT_FORMAT_YUV444:
            if (format->bit_depth == 8 && is_444) {
               return true;
            }
            break;
         case VA_RT_FORMAT_YUV420_10:
            if (format->bit_depth == 10 && is_420) {
               return true;
            }
            break;
         case VA_RT_FORMAT_YUV422_10:
            if (format->bit_depth == 10 && is_422) {
               return true;
            }
            break;
         case VA_RT_FORMAT_YUV444_10:
            if ((format->bit_depth == 10 || format->fourcc == DRM_FORMAT_S416) && is_444) {
               return true;
            }
            break;
         case VA_RT_FORMAT_YUV420_12:
            if (format->bit_depth == 12 && is_420) {
               return true;
            }
            break;
         case VA_RT_FORMAT_YUV422_12:
            if (format->bit_depth == 12 && is_422) {
               return true;
            }
            break;
         case VA_RT_FORMAT_YUV444_12:
            if ((format->bit_depth == 12 || format->fourcc == DRM_FORMAT_S416) && is_444) {
               return true;
            }
            break;
         default:
            break;
      }
   }
   return false;
}

static uint32_t supported_rt_formats(const rm_profile* profile, uint8_t max_bit_depth, uint32_t rt_formats) {
   uint32_t supported = 0;
   for (uint32_t bit = 1; bit; bit <<= 1) {
      if ((rt_formats & bit) && rt_format_supported(profile, bit, max_bit_depth)) {
         supported |= bit;
      }
   }
   return supported;
}

int32_t nv_va_profiles_resolve(nv_va_profiles* out, const rm_profile* profile, const nv_decode_caps* decode_caps, bool cross_gpu) {
   if (!out || !profile || !decode_caps) {
      return -EINVAL;
   }
   *out = (nv_va_profiles){.hardware = *decode_caps};
   static const nv_va_codec_ops* const adapters[NV_DECODE_CODEC_COUNT] = {
       [NV_DECODE_CODEC_MPEG2] = &nv_va_mpeg2_ops, [NV_DECODE_CODEC_MPEG4] = &nv_va_mpeg4_ops, [NV_DECODE_CODEC_VC1] = &nv_va_vc1_ops,
       [NV_DECODE_CODEC_H264] = &nv_va_h264_ops,   [NV_DECODE_CODEC_HEVC] = &nv_va_hevc_ops, [NV_DECODE_CODEC_VP8] = &nv_va_vp8_ops,
       [NV_DECODE_CODEC_VP9] = &nv_va_vp9_ops,   [NV_DECODE_CODEC_AV1] = &nv_va_av1_ops,
   };
   for (uint32_t i = 0; i < NV_DECODE_CODEC_COUNT; ++i) {
      if (!adapters[i] || !decode_caps->codecs[i].supported) {
         continue;
      }
      out->backend[i] = nv_decoder_select(i, profile, cross_gpu);
      if (out->backend[i]) {
         out->frontend[i] = adapters[i];
      }
   }

   for (size_t i = 0; i < sizeof profile_descs / sizeof *profile_descs; ++i) {
      const nv_va_profile_desc* desc = &profile_descs[i];
      const nv_decode_codec_caps* codec = &out->hardware.codecs[desc->codec];
      if (!out->frontend[desc->codec] || !codec->supported || (codec->chroma & desc->chroma) != desc->chroma ||
          !supported_rt_formats(profile, codec->max_bit_depth, desc->rt_formats)) {
         continue;
      }
      /* Main 4:4:4 10 also accepts 8-bit targets, which alone cannot carry 10-bit pictures. */
      if (desc->profile == VAProfileHEVCMain444_10 && !rt_format_supported(profile, VA_RT_FORMAT_YUV444_10, codec->max_bit_depth)) {
         continue;
      }
      if (nv_va_profiles_contains(out, desc->profile)) {
         continue;
      }
      if (out->count >= NV_VA_MAX_PROFILES) {
         return -EOVERFLOW;
      }
      out->list[out->count++] = desc->profile;
   }
   return 0;
}

bool nv_va_profiles_contains(const nv_va_profiles* profiles, VAProfile profile) {
   if (!profiles) {
      return false;
   }
   for (uint32_t i = 0; i < profiles->count && i < NV_VA_MAX_PROFILES; ++i) {
      if (profiles->list[i] == profile) {
         return true;
      }
   }
   return false;
}

const nv_va_profile_desc* nv_va_profile_find(VAProfile profile, VAEntrypoint entrypoint) {
   for (size_t i = 0; i < sizeof profile_descs / sizeof *profile_descs; ++i) {
      const nv_va_profile_desc* desc = &profile_descs[i];
      if (desc->profile == profile && desc->entrypoint == entrypoint) {
         return desc;
      }
   }
   return nullptr;
}

int32_t nv_va_config_attrib_value(const nv_va_profile_desc* desc, const rm_profile* profile, const nv_decode_caps* decode_caps, VAConfigAttribType type,
                                  uint32_t* value) {
   if (!desc || !profile || !decode_caps || !value || desc->codec >= NV_DECODE_CODEC_COUNT) {
      return -EINVAL;
   }
   const nv_decode_codec_caps* codec = &decode_caps->codecs[desc->codec];
   if (!codec->supported) {
      *value = VA_ATTRIB_NOT_SUPPORTED;
      return 0;
   }

   switch (type) {
      case VAConfigAttribRTFormat:
         *value = supported_rt_formats(profile, codec->max_bit_depth, desc->rt_formats);
         break;
      case VAConfigAttribMaxPictureWidth:
         *value = codec->max_width;
         break;
      case VAConfigAttribMaxPictureHeight:
         *value = codec->max_height;
         break;
      case VAConfigAttribDecSliceMode:
         *value = VA_DEC_SLICE_MODE_NORMAL;
         break;
      case VAConfigAttribDecProcessing:
         *value = VA_DEC_PROCESSING_NONE;
         break;
      default:
         *value = VA_ATTRIB_NOT_SUPPORTED;
         break;
   }
   return 0;
}

VAStatus nv_va_config_pool_create(nv_driver* drv, VAProfile profile, VAEntrypoint entrypoint, const VAConfigAttrib* attrib_list, uint32_t num_attribs,
                                  VAConfigID* config_id) {
   if (!nv_va_profiles_contains(&drv->profiles, profile)) {
      return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
   }
   const nv_va_profile_desc* desc = nv_va_profile_find(profile, entrypoint);
   if (!desc) {
      return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
   }
   if (num_attribs && !attrib_list) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }

   uint32_t formats = 0;
   if (nv_va_config_attrib_value(desc, &drv->rm->profile, &drv->profiles.hardware, VAConfigAttribRTFormat, &formats) || !formats ||
       formats == VA_ATTRIB_NOT_SUPPORTED) {
      return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
   }
   for (uint32_t i = 0; i < num_attribs; ++i) {
      switch (attrib_list[i].type) {
         case VAConfigAttribRTFormat:
            if (attrib_list[i].value && !(attrib_list[i].value & ~formats)) {
               formats = attrib_list[i].value;
               break;
            }
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
         case VAConfigAttribDecSliceMode:
            if (attrib_list[i].value == VA_DEC_SLICE_MODE_NORMAL) {
               break;
            }
            return VA_STATUS_ERROR_INVALID_VALUE;
         case VAConfigAttribDecProcessing:
            if (attrib_list[i].value == VA_DEC_PROCESSING_NONE) {
               break;
            }
            return VA_STATUS_ERROR_INVALID_VALUE;
         default:
            return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
      }
   }

   nv_va_config* config = malloc(sizeof *config);
   if (!config) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   config->desc = *desc;
   config->desc.rt_formats = formats;

   pthread_mutex_lock(&drv->lock);
   VAStatus status = nv_va_pool_insert(drv, &drv->configs, config, config_id);
   pthread_mutex_unlock(&drv->lock);
   if (status != VA_STATUS_SUCCESS) {
      free(config);
   }
   return status;
}

VAStatus nv_va_config_pool_destroy(nv_driver* drv, VAConfigID config_id) {
   pthread_mutex_lock(&drv->lock);
   nv_va_config* config = nv_va_pool_remove(&drv->configs, config_id);
   pthread_mutex_unlock(&drv->lock);
   if (!config) {
      return VA_STATUS_ERROR_INVALID_CONFIG;
   }
   free(config);
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_config_pool_get(nv_driver* drv, VAConfigID id, nv_va_config* out) {
   pthread_mutex_lock(&drv->lock);
   const nv_va_config* config = nv_va_pool_get(&drv->configs, id);
   if (!config) {
      pthread_mutex_unlock(&drv->lock);
      return VA_STATUS_ERROR_INVALID_CONFIG;
   }
   *out = *config;
   pthread_mutex_unlock(&drv->lock);
   return VA_STATUS_SUCCESS;
}
