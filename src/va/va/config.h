#ifndef NV_VA_CONFIG_H
#define NV_VA_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

#include <va/va.h>

#include "rm/decode_caps.h"
#include "rm/profile.h"

#define NV_VA_MAX_PROFILES 32u

typedef struct nv_va_profile_desc {
   VAProfile profile;
   VAEntrypoint entrypoint;
   enum nv_decode_codec codec;
   uint8_t bit_depth;
   uint32_t chroma;
   uint32_t rt_formats;
} nv_va_profile_desc;

typedef struct nv_va_profiles {
   nv_decode_caps hardware;
   const struct nv_va_codec_ops* frontend[NV_DECODE_CODEC_COUNT];
   const struct nv_decoder_ops* backend[NV_DECODE_CODEC_COUNT];
   VAProfile list[NV_VA_MAX_PROFILES];
   uint32_t count;
} nv_va_profiles;

int32_t nv_va_profiles_resolve(nv_va_profiles* out, const rm_profile* profile, const nv_decode_caps* decode_caps, bool cross_gpu);
bool nv_va_profiles_contains(const nv_va_profiles* profiles, VAProfile profile);
const nv_va_profile_desc* nv_va_profile_find(VAProfile profile, VAEntrypoint entrypoint);
VAStatus nv_va_profiles_check_surface(const nv_va_profiles* profiles, uint32_t drm_fourcc, uint32_t width, uint32_t height);
int32_t nv_va_config_attrib_value(const nv_va_profile_desc* desc, const rm_profile* profile, const nv_decode_caps* decode_caps, VAConfigAttribType type,
                                  uint32_t* value);

typedef struct nv_va_config {
   nv_va_profile_desc desc;
} nv_va_config;

typedef struct nv_driver nv_driver;

VAStatus nv_va_config_pool_create(nv_driver* drv, VAProfile profile, VAEntrypoint entrypoint, const VAConfigAttrib* attrib_list, uint32_t num_attribs,
                                  VAConfigID* config_id);
VAStatus nv_va_config_pool_destroy(nv_driver* drv, VAConfigID config_id);
VAStatus nv_va_config_pool_get(nv_driver* drv, VAConfigID id, nv_va_config* out);

#endif
