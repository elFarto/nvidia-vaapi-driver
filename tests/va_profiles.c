#include <errno.h>
#include <stdint.h>
#include <stdio.h>

#include <drm_fourcc.h>

#include <class/cl2080.h>
#include <class/cla06f.h>
#include <class/clc06f.h>
#include <class/clc2b0.h>

#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clcab5.h>
#include "config.h"
#include "drm/fourcc.h"
#include "video/decoder.h"
#include "video/presentation.h"
#include "rm/video_classes.h"
#include "rm/decode_caps.h"
#include "rm/device.h"
#include "rm/profile.h"

static int32_t failures;

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,  \
                    #cond);                                           \
            ++failures;                                               \
        }                                                             \
    } while (0)

static bool has_profile(const nv_va_profiles *profiles, VAProfile profile)
{
    return nv_va_profiles_contains(profiles, profile);
}

static void check_no_duplicates(const nv_va_profiles *profiles)
{
    for (uint32_t i = 0; i < profiles->count; ++i) {
        for (uint32_t j = i + 1; j < profiles->count; ++j) {
            CHECK(profiles->list[i] != profiles->list[j]);
        }
    }
}

int32_t main(void)
{
    rm_device dev = {0};
    nv_decode_caps caps = {0};
    nv_va_profiles profiles = {0};

    CHECK(rm_decode_caps_query(nullptr, &caps) == -EINVAL);
    CHECK(rm_decode_caps_query(&dev, nullptr) == -EINVAL);
    CHECK(rm_decode_caps_resolve(0, nullptr, 0, &caps) == -ENOTSUP);
    CHECK(rm_decode_caps_resolve(2, nullptr, 0, &caps) == -ENOTSUP);
    CHECK(rm_decode_caps_resolve(0xdeadbeef, nullptr, 0, &caps) == -ENOTSUP);
    CHECK(rm_decode_caps_resolve(GK104_MSVLD, nullptr, 0, nullptr) == -EINVAL);

    for (const nv_video_class *video = nv_video_classes; video->decoder; ++video) {
        CHECK(rm_decode_caps_resolve(video->decoder, nullptr, 0, &caps) == 0);
        for (uint32_t i = 0; i < NV_DECODE_CODEC_COUNT; ++i) {
            const nv_decode_codec_caps *c = &caps.codecs[i];
            if (!c->supported)
                continue;
            CHECK(c->max_mbs && c->max_width <= c->max_surface_width && c->max_height <= c->max_surface_height);
            CHECK(c->max_surface_width == video->max_surface_size);
        }
    }
    CHECK(rm_decode_caps_resolve(NVC1B0_VIDEO_DECODER, nullptr, 0, &caps) == 0);
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].max_width == 4096);
    CHECK(caps.codecs[NV_DECODE_CODEC_VP9].max_bit_depth == 8);
    CHECK(caps.codecs[NV_DECODE_CODEC_VP9].max_surface_width == 4096);
    CHECK(nv_decode_picture_fits(&caps.codecs[NV_DECODE_CODEC_VC1], 2016, 1040));
    CHECK(!nv_decode_picture_fits(&caps.codecs[NV_DECODE_CODEC_VC1], 2017, 1040));
    CHECK(!nv_decode_picture_fits(&caps.codecs[NV_DECODE_CODEC_VC1], 2048, 1024));

    CHECK(rm_decode_caps_resolve(GK104_MSVLD, nullptr, 0, &caps) == 0);
    CHECK(caps.codecs[NV_DECODE_CODEC_MPEG2].supported);
    CHECK(caps.codecs[NV_DECODE_CODEC_MPEG2].max_width == 4032);
    CHECK(caps.codecs[NV_DECODE_CODEC_MPEG2].max_height == 4048);
    CHECK(caps.codecs[NV_DECODE_CODEC_MPEG2].max_surface_width == 4096);
    CHECK(caps.codecs[NV_DECODE_CODEC_MPEG2].max_surface_height == 4096);
    CHECK(caps.codecs[NV_DECODE_CODEC_H264].max_width == 4032);
    CHECK(caps.codecs[NV_DECODE_CODEC_H264].max_height == 4080);
    CHECK(!caps.codecs[NV_DECODE_CODEC_HEVC].supported);
    CHECK(!caps.codecs[NV_DECODE_CODEC_VP9].supported);
    CHECK(!caps.codecs[NV_DECODE_CODEC_AV1].supported);

    dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12);
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(!profiles.count);
    rm_capabilities kepler = {
        .architecture = 0xe0, .implementation = 4,
        .classes = { KEPLER_CHANNEL_GPFIFO_A, GK104_MSVLD, GK104_MSPDEC, GF100_MSPPP },
        .class_count = 4,
        .engines = {
            { NV2080_ENGINE_TYPE_BSP, 1, { GK104_MSVLD } },
            { NV2080_ENGINE_TYPE_VP, 1, { GK104_MSPDEC } },
            { NV2080_ENGINE_TYPE_PPP, 1, { GF100_MSPPP } },
        },
        .engine_count = 2,
    };
    CHECK(rm_profile_select(&kepler, &dev.profile) == 0);
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &caps, false);
    CHECK(!dev.profile.presentation_class);
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(!profiles.count);
    kepler.engine_count = 3;
    CHECK(rm_profile_select(&kepler, &dev.profile) == 0);
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &caps, false);
    CHECK(dev.profile.presentation_class == GF100_MSPPP);
    CHECK(dev.profile.presentation_engine == NV2080_ENGINE_TYPE_PPP);
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, true) == 0);
    CHECK(profiles.count == 11);
    CHECK(has_profile(&profiles, VAProfileH263Baseline));
    CHECK(has_profile(&profiles, VAProfileVC1Advanced));
    CHECK(has_profile(&profiles, VAProfileVC1Simple));
    CHECK(has_profile(&profiles, VAProfileVC1Main));
    CHECK(profiles.hardware.codecs[NV_DECODE_CODEC_MPEG2].max_width == 4032);
    CHECK(profiles.hardware.codecs[NV_DECODE_CODEC_MPEG2].max_height == 4048);
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(profiles.count == 11);
    CHECK(has_profile(&profiles, VAProfileH263Baseline));
    CHECK(has_profile(&profiles, VAProfileVC1Advanced));
    CHECK(has_profile(&profiles, VAProfileMPEG2Simple));
    CHECK(has_profile(&profiles, VAProfileMPEG2Main));
    CHECK(has_profile(&profiles, VAProfileMPEG4Simple));
    CHECK(has_profile(&profiles, VAProfileH264ConstrainedBaseline));
    CHECK(has_profile(&profiles, VAProfileH264Main));
    CHECK(has_profile(&profiles, VAProfileH264High));
    check_no_duplicates(&profiles);

    {
        const nv_va_profile_desc *hevc = nv_va_profile_find(VAProfileHEVCMain,
                                                            VAEntrypointVLD);
        uint32_t value = 0;
        CHECK(hevc != nullptr);
        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureWidth,
                                        &value) == 0);
        CHECK(value == VA_ATTRIB_NOT_SUPPORTED);
        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribRTFormat,
                                        &value) == 0);
        CHECK(value == VA_ATTRIB_NOT_SUPPORTED);
    }

    dev.profile = (rm_profile){ .decoder = NVC2B0_VIDEO_DECODER };
    dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12);
    CHECK(rm_decode_caps_resolve(NVC2B0_VIDEO_DECODER, nullptr, 0, &caps) == 0);
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, true) == 0);
    CHECK(!profiles.count);
    dev.profile.copy_class = PASCAL_DMA_COPY_B;
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, true) == 0);
    CHECK(profiles.count == 14);
    dev.profile.copy_class = BLACKWELL_DMA_COPY_B;
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, true) == 0);
    CHECK(profiles.count == 14);
    CHECK(has_profile(&profiles, VAProfileHEVCMain));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain10));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain12));
    CHECK(has_profile(&profiles, VAProfileH263Baseline));
    CHECK(has_profile(&profiles, VAProfileMPEG4Simple));
    CHECK(has_profile(&profiles, VAProfileMPEG4AdvancedSimple));
    CHECK(has_profile(&profiles, VAProfileVC1Advanced));
    CHECK(has_profile(&profiles, VAProfileVC1Simple));
    CHECK(has_profile(&profiles, VAProfileVC1Main));
    CHECK(has_profile(&profiles, VAProfileVP8Version0_3));
    CHECK(has_profile(&profiles, VAProfileVP9Profile0));
    CHECK(!has_profile(&profiles, VAProfileVP9Profile2));
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].max_width == 8192);
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].max_height == 8192);
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].max_surface_width == 8192);
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].max_surface_height == 8192);
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].max_bit_depth == 12);
    CHECK(caps.codecs[NV_DECODE_CODEC_VP9].max_width == 8192);
    CHECK(caps.codecs[NV_DECODE_CODEC_VP9].max_height == 8192);
    CHECK(caps.codecs[NV_DECODE_CODEC_VP9].max_bit_depth == 12);
    CHECK(caps.codecs[NV_DECODE_CODEC_VP8].supported);
    CHECK(caps.codecs[NV_DECODE_CODEC_VP8].max_width == 4096);
    CHECK(caps.codecs[NV_DECODE_CODEC_VP8].max_height == 4096);
    CHECK(!caps.codecs[NV_DECODE_CODEC_AV1].supported);

    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(profiles.count == 14);
    CHECK(has_profile(&profiles, VAProfileH263Baseline));
    CHECK(has_profile(&profiles, VAProfileMPEG4Simple));
    CHECK(has_profile(&profiles, VAProfileMPEG4AdvancedSimple));
    CHECK(has_profile(&profiles, VAProfileVC1Advanced));
    CHECK(has_profile(&profiles, VAProfileVC1Simple));
    CHECK(has_profile(&profiles, VAProfileVC1Main));
    CHECK(has_profile(&profiles, VAProfileMPEG2Simple));
    CHECK(has_profile(&profiles, VAProfileMPEG2Main));
    CHECK(has_profile(&profiles, VAProfileH264ConstrainedBaseline));
    CHECK(has_profile(&profiles, VAProfileH264Main));
    CHECK(has_profile(&profiles, VAProfileH264High));
    CHECK(has_profile(&profiles, VAProfileVP8Version0_3));
    CHECK(has_profile(&profiles, VAProfileVP9Profile0));
    CHECK(!has_profile(&profiles, VAProfileH264High10));
    check_no_duplicates(&profiles);

    {
        const nv_va_profile_desc *vp9 = nv_va_profile_find(VAProfileVP9Profile2,
                                                           VAEntrypointVLD);
        uint32_t value = 0;
        CHECK(vp9 != nullptr);
        CHECK(nv_va_config_attrib_value(vp9, &dev.profile, &caps,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == 0);
    }

    CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, nullptr, 0, &caps) == 0);
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].chroma ==
          (NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_444));
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].max_width == 8192);
    CHECK(!caps.codecs[NV_DECODE_CODEC_AV1].supported);

    dev.profile = (rm_profile){ .decoder = NVC6B0_VIDEO_DECODER };
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &caps, false);
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(profiles.count == 20);
    CHECK(profiles.hardware.codecs[NV_DECODE_CODEC_HEVC].chroma == caps.codecs[NV_DECODE_CODEC_HEVC].chroma);
    CHECK(has_profile(&profiles, VAProfileHEVCMain));
    CHECK(has_profile(&profiles, VAProfileHEVCMain10));
    CHECK(has_profile(&profiles, VAProfileHEVCMain12));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain422_10));
    CHECK(has_profile(&profiles, VAProfileHEVCMain444));
    CHECK(has_profile(&profiles, VAProfileHEVCMain444_10));
    CHECK(has_profile(&profiles, VAProfileHEVCMain444_12));
    CHECK(has_profile(&profiles, VAProfileH263Baseline));
    CHECK(has_profile(&profiles, VAProfileMPEG4Simple));
    CHECK(has_profile(&profiles, VAProfileMPEG4AdvancedSimple));
    CHECK(has_profile(&profiles, VAProfileVC1Advanced));
    CHECK(has_profile(&profiles, VAProfileVC1Simple));
    CHECK(has_profile(&profiles, VAProfileVC1Main));
    CHECK(has_profile(&profiles, VAProfileMPEG2Simple));
    CHECK(has_profile(&profiles, VAProfileMPEG2Main));
    CHECK(has_profile(&profiles, VAProfileH264ConstrainedBaseline));
    CHECK(has_profile(&profiles, VAProfileH264Main));
    CHECK(has_profile(&profiles, VAProfileH264High));
    CHECK(has_profile(&profiles, VAProfileVP8Version0_3));
    CHECK(has_profile(&profiles, VAProfileVP9Profile0));
    CHECK(has_profile(&profiles, VAProfileVP9Profile2));
    CHECK(!has_profile(&profiles, VAProfileH264High10));
    CHECK(!has_profile(&profiles, VAProfileH264High422));
    check_no_duplicates(&profiles);

    {
        const nv_va_profile_desc *hevc = nv_va_profile_find(VAProfileHEVCMain,
                                                            VAEntrypointVLD);
        const nv_va_profile_desc *vp9 = nv_va_profile_find(VAProfileVP9Profile2,
                                                           VAEntrypointVLD);
        const nv_va_profile_desc *h264 = nv_va_profile_find(VAProfileH264High,
                                                            VAEntrypointVLD);
        uint32_t value = 0;

        CHECK(hevc != nullptr);
        CHECK(vp9 != nullptr);
        CHECK(h264 != nullptr);
        CHECK(nv_va_profile_find(VAProfileHEVCMain,
                                 VAEntrypointEncSlice) == nullptr);
        CHECK(nv_va_profile_find(VAProfileNone, VAEntrypointVLD) == nullptr);

        CHECK(nv_va_config_attrib_value(nullptr, &dev.profile, &caps,
                                        VAConfigAttribRTFormat, &value) == -EINVAL);
        CHECK(nv_va_config_attrib_value(hevc, nullptr, &caps,
                                        VAConfigAttribRTFormat, &value) == -EINVAL);
        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, nullptr,
                                        VAConfigAttribRTFormat, &value) == -EINVAL);
        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribRTFormat, nullptr) == -EINVAL);

        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == VA_RT_FORMAT_YUV420);
        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureWidth, &value) == 0);
        CHECK(value == 8192);
        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureHeight, &value) == 0);
        CHECK(value == 8192);

        CHECK(nv_va_config_attrib_value(vp9, &dev.profile, &caps,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == (VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12));
        CHECK(nv_va_config_attrib_value(vp9, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureWidth, &value) == 0);
        CHECK(value == 8192);

        CHECK(nv_va_config_attrib_value(h264, &dev.profile, &caps,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == VA_RT_FORMAT_YUV420);
        CHECK(nv_va_config_attrib_value(h264, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureWidth, &value) == 0);
        CHECK(value == 4096);
        CHECK(nv_va_config_attrib_value(h264, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureHeight, &value) == 0);
        CHECK(value == 4096);

        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribDecSliceMode, &value) == 0);
        CHECK(value == VA_DEC_SLICE_MODE_NORMAL);
        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribDecProcessing, &value) == 0);
        CHECK(value == VA_DEC_PROCESSING_NONE);
        CHECK(nv_va_config_attrib_value(hevc, &dev.profile, &caps,
                                        VAConfigAttribEncryption, &value) == 0);
        CHECK(value == VA_ATTRIB_NOT_SUPPORTED);
    }

    CHECK(rm_decode_caps_resolve(NVC7B0_VIDEO_DECODER, nullptr, 0, &caps) == 0);
    CHECK(caps.codecs[NV_DECODE_CODEC_AV1].supported);
    CHECK(caps.codecs[NV_DECODE_CODEC_H264].max_width == 4096);
    CHECK(caps.codecs[NV_DECODE_CODEC_H264].max_bit_depth == 8);
    CHECK(caps.codecs[NV_DECODE_CODEC_H264].max_surface_width == 8192);
    dev.profile.decoder = NVC7B0_VIDEO_DECODER;
    /* Restrict 4:4:4 to a planar target to exercise the copy requirement. */
    dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12) | nv_format_bit(DRM_FORMAT_YUV444);
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(profiles.hardware.codecs[NV_DECODE_CODEC_HEVC].chroma == caps.codecs[NV_DECODE_CODEC_HEVC].chroma);
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444_10));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444_12));

    dev.profile.copy_class = PASCAL_DMA_COPY_B;
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(has_profile(&profiles, VAProfileHEVCMain444));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444_10));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain422_10));
    dev.profile.copy_caps_known = true;
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &caps, false);
    CHECK(rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_NV24));
    CHECK(rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_P410));
    CHECK(rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_P412));
    CHECK(!rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_YUV444));
    CHECK(!rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_S416));
    CHECK(!rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_NV16));
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(has_profile(&profiles, VAProfileHEVCMain444));
    CHECK(has_profile(&profiles, VAProfileHEVCMain444_10));
    CHECK(has_profile(&profiles, VAProfileHEVCMain444_12));
    dev.profile.copy_nonpipelined_bl = true;
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &caps, false);
    CHECK(rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_YUV444));
    CHECK(rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_S416));
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &caps, true);
    CHECK(!rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_YUV444));
    dev.profile.copy_sysmem = true;
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &caps, true);
    CHECK(rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_YUV444));
    nv_decode_caps shallow = caps;
    shallow.codecs[NV_DECODE_CODEC_HEVC].max_bit_depth = 8;
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &shallow, false);
    CHECK(rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_NV24));
    CHECK(rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_P010));
    CHECK(!rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_P410));
    CHECK(!rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_S416));
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &shallow, false) == 0);
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444_10));
    shallow.codecs[NV_DECODE_CODEC_HEVC].supported = false;
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &shallow, false);
    CHECK(!rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_NV24));
    CHECK(!rm_profile_supports_fourcc(&dev.profile, DRM_FORMAT_YUV444));

    dev.profile.decoder = NVCFB0_VIDEO_DECODER;
    CHECK(rm_decode_caps_resolve(NVCFB0_VIDEO_DECODER, nullptr, 0, &caps) == 0);
    dev.profile.surface_formats = nv_presentation_formats(&dev.profile, &caps, false);
    CHECK(caps.codecs[NV_DECODE_CODEC_H264].max_width == 8192);
    CHECK(nv_decode_picture_fits(&caps.codecs[NV_DECODE_CODEC_H264], 8192, 8192));
    CHECK(!nv_decode_picture_fits(&caps.codecs[NV_DECODE_CODEC_H264], 8193, 16));
    CHECK(caps.codecs[NV_DECODE_CODEC_H264].chroma ==
          (NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422));
    CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].chroma ==
          (NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422 | NV_DECODE_CHROMA_444));
    CHECK(caps.codecs[NV_DECODE_CODEC_AV1].supported);
    CHECK(caps.codecs[NV_DECODE_CODEC_AV1].max_width == 8192);
    CHECK(caps.codecs[NV_DECODE_CODEC_AV1].max_bit_depth == 10);
    CHECK(caps.codecs[NV_DECODE_CODEC_AV1].chroma == NV_DECODE_CHROMA_420);
    CHECK(caps.codecs[NV_DECODE_CODEC_H264].max_bit_depth == 10);

    nv_decode_caps limited = caps;
    limited.codecs[NV_DECODE_CODEC_H264].chroma = NV_DECODE_CHROMA_420;
    limited.codecs[NV_DECODE_CODEC_HEVC].chroma = NV_DECODE_CHROMA_420;
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &limited, false) == 0);
    CHECK(profiles.count == 19);
    CHECK(has_profile(&profiles, VAProfileHEVCMain));
    CHECK(has_profile(&profiles, VAProfileHEVCMain10));
    CHECK(has_profile(&profiles, VAProfileHEVCMain12));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444_10));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444_12));
    CHECK(has_profile(&profiles, VAProfileH263Baseline));
    CHECK(has_profile(&profiles, VAProfileMPEG4Simple));
    CHECK(has_profile(&profiles, VAProfileMPEG4AdvancedSimple));
    CHECK(has_profile(&profiles, VAProfileVC1Advanced));
    CHECK(has_profile(&profiles, VAProfileVC1Simple));
    CHECK(has_profile(&profiles, VAProfileVC1Main));
    CHECK(has_profile(&profiles, VAProfileMPEG2Simple));
    CHECK(has_profile(&profiles, VAProfileMPEG2Main));
    CHECK(has_profile(&profiles, VAProfileH264ConstrainedBaseline));
    CHECK(has_profile(&profiles, VAProfileH264Main));
    CHECK(has_profile(&profiles, VAProfileH264High));
    CHECK(has_profile(&profiles, VAProfileVP8Version0_3));
    CHECK(has_profile(&profiles, VAProfileVP9Profile0));
    CHECK(has_profile(&profiles, VAProfileVP9Profile2));
    CHECK(has_profile(&profiles, VAProfileH264High10));
    CHECK(has_profile(&profiles, VAProfileAV1Profile0));
    CHECK(!has_profile(&profiles, VAProfileAV1Profile1));
    CHECK(!has_profile(&profiles, VAProfileH264High422));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain422_10));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain422_12));
    check_no_duplicates(&profiles);
    {
        const nv_va_profile_desc *av1 = nv_va_profile_find(VAProfileAV1Profile0,
                                                           VAEntrypointVLD);
        const nv_va_profile_desc *high = nv_va_profile_find(VAProfileH264High, VAEntrypointVLD);
        uint32_t value = 0;
        CHECK(nv_va_config_attrib_value(high, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureWidth, &value) == 0);
        CHECK(value == 8192);
        CHECK(nv_va_config_attrib_value(high, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureHeight, &value) == 0);
        CHECK(value == 8192);
        CHECK(av1 != nullptr);
        CHECK(nv_va_config_attrib_value(av1, &dev.profile, &caps,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == (VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10));
        CHECK(nv_va_config_attrib_value(av1, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureWidth, &value) == 0);
        CHECK(value == 8192);
        CHECK(nv_va_config_attrib_value(av1, &dev.profile, &caps,
                                        VAConfigAttribMaxPictureHeight, &value) == 0);
        CHECK(value == 8192);
    }

    limited = caps;
    limited.codecs[NV_DECODE_CODEC_HEVC].chroma &= ~NV_DECODE_CHROMA_444;
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &limited, false) == 0);
    CHECK(profiles.count == 22);
    CHECK(profiles.hardware.codecs[NV_DECODE_CODEC_H264].chroma ==
          (NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422));
    CHECK(profiles.hardware.codecs[NV_DECODE_CODEC_HEVC].chroma ==
          (NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422));
    CHECK(has_profile(&profiles, VAProfileH264High422));
    CHECK(has_profile(&profiles, VAProfileAV1Profile0));
    CHECK(has_profile(&profiles, VAProfileHEVCMain422_10));
    CHECK(has_profile(&profiles, VAProfileHEVCMain422_12));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444_10));
    CHECK(!has_profile(&profiles, VAProfileHEVCMain444_12));
    check_no_duplicates(&profiles);
    {
        const nv_va_profile_desc* hevc422_10 = nv_va_profile_find(VAProfileHEVCMain422_10, VAEntrypointVLD);
        const nv_va_profile_desc* hevc422_12 = nv_va_profile_find(VAProfileHEVCMain422_12, VAEntrypointVLD);
        const nv_va_profile_desc* h264_422 = nv_va_profile_find(VAProfileH264High422, VAEntrypointVLD);
        uint32_t value = 0;
        CHECK(hevc422_10 != nullptr && hevc422_12 != nullptr && h264_422 != nullptr);
        CHECK(nv_va_config_attrib_value(hevc422_10, &dev.profile, &profiles.hardware,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == (VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10));
        CHECK(nv_va_config_attrib_value(hevc422_12, &dev.profile, &profiles.hardware,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == VA_RT_FORMAT_YUV422_12);
        CHECK(nv_va_config_attrib_value(h264_422, &dev.profile, &profiles.hardware,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == (VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10));
    }

    /* High 10 needs 10-bit 4:2:0; High 4:2:2 can be advertised with
     * either its 8-bit or 10-bit 4:2:2 surface format. */
    {
        nv_decode_caps depth8 = caps;
        depth8.codecs[NV_DECODE_CODEC_H264].max_bit_depth = 8;
        CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &depth8, false) == 0);
        CHECK(!has_profile(&profiles, VAProfileH264High10));
        CHECK(has_profile(&profiles, VAProfileH264High422));
        const nv_va_profile_desc* h264_422 = nv_va_profile_find(VAProfileH264High422, VAEntrypointVLD);
        uint32_t value = 0;
        CHECK(h264_422 != nullptr);
        CHECK(nv_va_config_attrib_value(h264_422, &dev.profile, &profiles.hardware,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == VA_RT_FORMAT_YUV422);
    }
    {
        rm_profile saved = dev.profile;
        dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12) | nv_format_bit(DRM_FORMAT_NV16);
        CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
        CHECK(!has_profile(&profiles, VAProfileH264High10));
        CHECK(has_profile(&profiles, VAProfileH264High422));
        const nv_va_profile_desc* h264_422 = nv_va_profile_find(VAProfileH264High422, VAEntrypointVLD);
        uint32_t value = 0;
        CHECK(h264_422 != nullptr);
        CHECK(nv_va_config_attrib_value(h264_422, &dev.profile, &profiles.hardware,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == VA_RT_FORMAT_YUV422);
        dev.profile = saved;
        dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12);
        CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
        CHECK(!has_profile(&profiles, VAProfileH264High422));
        dev.profile = saved;
    }

    /* Restore the full HEVC chroma mask. */
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, &caps, false) == 0);
    CHECK(profiles.count == 25);
    CHECK(profiles.hardware.codecs[NV_DECODE_CODEC_HEVC].chroma ==
          (NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422 | NV_DECODE_CHROMA_444));
    CHECK(has_profile(&profiles, VAProfileHEVCMain444));
    CHECK(has_profile(&profiles, VAProfileHEVCMain444_10));
    CHECK(has_profile(&profiles, VAProfileHEVCMain444_12));
    check_no_duplicates(&profiles);
    {
        const nv_va_profile_desc* hevc444 = nv_va_profile_find(VAProfileHEVCMain444, VAEntrypointVLD);
        const nv_va_profile_desc* hevc444_10 = nv_va_profile_find(VAProfileHEVCMain444_10, VAEntrypointVLD);
        const nv_va_profile_desc* hevc444_12 = nv_va_profile_find(VAProfileHEVCMain444_12, VAEntrypointVLD);
        uint32_t value = 0;
        CHECK(hevc444 != nullptr && hevc444_10 != nullptr && hevc444_12 != nullptr);
        CHECK(nv_va_config_attrib_value(hevc444, &dev.profile, &profiles.hardware,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == VA_RT_FORMAT_YUV444);
        CHECK(nv_va_config_attrib_value(hevc444_10, &dev.profile, &profiles.hardware,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == (VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10));
        CHECK(nv_va_config_attrib_value(hevc444_12, &dev.profile, &profiles.hardware,
                                        VAConfigAttribRTFormat, &value) == 0);
        CHECK(value == VA_RT_FORMAT_YUV444_12);
    }

    {
        uint8_t flags[5] = {1, 0, 0, 1, 0x14};
        CHECK(rm_decode_caps_resolve(NVC9B0_VIDEO_DECODER, flags, sizeof flags, &caps) == 0);
        CHECK(!caps.codecs[NV_DECODE_CODEC_AV1].supported && caps.codecs[NV_DECODE_CODEC_VP9].supported);
        flags[3] = 2;
        CHECK(rm_decode_caps_resolve(NVCFB0_VIDEO_DECODER, flags, sizeof flags, &caps) == 0);
        CHECK(caps.codecs[NV_DECODE_CODEC_AV1].supported && !caps.codecs[NV_DECODE_CODEC_VP9].supported);
        flags[3] = 3;
        CHECK(rm_decode_caps_resolve(NVC7B0_VIDEO_DECODER, flags, sizeof flags, &caps) == 0);
        CHECK(caps.codecs[NV_DECODE_CODEC_AV1].supported && caps.codecs[NV_DECODE_CODEC_VP9].supported);
        flags[0] = flags[3] = 0;
        CHECK(rm_decode_caps_resolve(NVCFB0_VIDEO_DECODER, flags, sizeof flags, &caps) == 0);
        CHECK(!caps.codecs[NV_DECODE_CODEC_VP9].supported);

        const uint8_t bsp_all[5] = {0x01, 0x00, 0x00, 0x00, 0x14};
        const uint8_t bsp_no_h264[5] = {0x01, 0x00, 0x01, 0x00, 0x14};
        const uint8_t bsp_no_hevc[5] = {0x01, 0x01, 0x00, 0x00, 0x14};
        const uint8_t bsp_no_vp9_high[5] = {0x00, 0x00, 0x00, 0x00, 0x14};
        const uint8_t bsp_no_vp9_high_caps4[5] = {0x01, 0x00, 0x00, 0x00, 0x04};
        const uint8_t bsp_vp8[5] = {0x01, 0x00, 0x00, 0x00, 0x04};
        const uint8_t bsp_no_vp8[5] = {0x01, 0x00, 0x00, 0x00, 0x10};
        const uint8_t bsp_no_vp8_base[5] = {0x00, 0x00, 0x00, 0x00, 0x14};

        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_all, sizeof bsp_all, &caps) == 0);
        CHECK(caps.codecs[NV_DECODE_CODEC_H264].supported);
        CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].supported);
        CHECK(caps.codecs[NV_DECODE_CODEC_VP8].supported);
        CHECK(caps.codecs[NV_DECODE_CODEC_VP9].max_bit_depth == 12);
        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_vp8, sizeof bsp_vp8, &caps) == 0);
        CHECK(caps.codecs[NV_DECODE_CODEC_VP8].supported);
        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_no_vp8, sizeof bsp_no_vp8, &caps) == 0);
        CHECK(!caps.codecs[NV_DECODE_CODEC_VP8].supported);
        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_no_vp8_base, sizeof bsp_no_vp8_base, &caps) == 0);
        CHECK(!caps.codecs[NV_DECODE_CODEC_VP8].supported);
        CHECK(rm_decode_caps_resolve(NVC2B0_VIDEO_DECODER, bsp_vp8, sizeof bsp_vp8, &caps) == 0);
        CHECK(caps.codecs[NV_DECODE_CODEC_VP8].supported);
        CHECK(rm_decode_caps_resolve(NVC2B0_VIDEO_DECODER, bsp_no_vp8, sizeof bsp_no_vp8, &caps) == 0);
        CHECK(!caps.codecs[NV_DECODE_CODEC_VP8].supported);

        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_no_h264, sizeof bsp_no_h264, &caps) == 0);
        CHECK(!caps.codecs[NV_DECODE_CODEC_H264].supported);
        CHECK(caps.codecs[NV_DECODE_CODEC_HEVC].supported);

        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_no_hevc, sizeof bsp_no_hevc, &caps) == 0);
        CHECK(caps.codecs[NV_DECODE_CODEC_H264].supported);
        CHECK(!caps.codecs[NV_DECODE_CODEC_HEVC].supported);

        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_no_vp9_high,
                                     sizeof bsp_no_vp9_high, &caps) == 0);
        CHECK(caps.codecs[NV_DECODE_CODEC_VP9].supported);
        CHECK(caps.codecs[NV_DECODE_CODEC_VP9].max_bit_depth == 8);
        CHECK(caps.codecs[NV_DECODE_CODEC_VP9].chroma == NV_DECODE_CHROMA_420);

        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_no_vp9_high_caps4,
                                     sizeof bsp_no_vp9_high_caps4, &caps) == 0);
        CHECK(caps.codecs[NV_DECODE_CODEC_VP9].max_bit_depth == 8);

        CHECK(rm_decode_caps_resolve(NVC6B0_VIDEO_DECODER, bsp_all, 4, &caps) == -EINVAL);
    }

    CHECK(nv_va_profiles_resolve(nullptr, &dev.profile, &caps, false) == -EINVAL);
    CHECK(nv_va_profiles_resolve(&profiles, nullptr, &caps, false) == -EINVAL);
    CHECK(nv_va_profiles_resolve(&profiles, &dev.profile, nullptr, false) == -EINVAL);
    CHECK(!nv_va_profiles_contains(nullptr, VAProfileAV1Profile0));

    {
        rm_capabilities gpu_caps = {0};
        rm_profile profile = {0};
        gpu_caps.classes[gpu_caps.class_count++] = PASCAL_CHANNEL_GPFIFO_A;
        gpu_caps.classes[gpu_caps.class_count++] = NVC2B0_VIDEO_DECODER;
        gpu_caps.engines[gpu_caps.engine_count++] = (rm_engine_caps){ NV2080_ENGINE_TYPE_NVDEC0, 1, { NVC2B0_VIDEO_DECODER } };
        CHECK(rm_profile_select(&gpu_caps, &profile) == 0);
        CHECK(profile.fifo == PASCAL_CHANNEL_GPFIFO_A);
        CHECK(profile.decoder == NVC2B0_VIDEO_DECODER);
        CHECK(rm_decode_caps_resolve(profile.decoder, nullptr, 0, &caps) == 0);
        profile.surface_formats = nv_presentation_formats(&profile, &caps, false);
        CHECK(nv_va_profiles_resolve(&profiles, &profile, &caps, false) == 0);
        CHECK(has_profile(&profiles, VAProfileHEVCMain10));
        CHECK(has_profile(&profiles, VAProfileHEVCMain12));
    }

    if (failures) {
        fprintf(stderr, "va_profiles: %d failure(s)\n", failures);
        return 1;
    }
    printf("va_profiles: PASS\n");
    return 0;
}
