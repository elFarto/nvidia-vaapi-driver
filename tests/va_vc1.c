#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>

#include <classes/dma-copy/clcab5.h>

#include "decode/vc1.h"
#include "driver.h"
#include "nvdec/vc1_nvdec.h"
#include "nvdec/vc1_mspdec.h"
#include "nvdec/mspdec.h"
#include "rm/video_classes.h"
#include "../src/common/msvld_vc1.h"
#include "video/vc1.h"

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static void check_workspace(void)
{
    /* libnvcuvid.so.620.85.02 on GB205, before RM allocation rounding. */
    static const struct {
        uint32_t width_mb, height_mb, history_units, coloc_bytes;
    } traces[] = {
        { 11, 9, 33, 21248 },
        { 20, 15, 60, 61440 },
        { 45, 30, 135, 259328 },
        { 44, 30, 132, 253440 },
    };
    for (uint32_t i = 0; i < sizeof traces / sizeof *traces; ++i) {
        vc1_workspace w = vc1_nvdec_workspace(traces[i].width_mb, traces[i].height_mb);
        CHECK(w.scratch_bytes == 768);
        CHECK(w.history_units == traces[i].history_units);
        CHECK(w.coloc_offset == w.scratch_bytes + 256 * w.history_units);
        CHECK(w.bytes == w.coloc_offset + traces[i].coloc_bytes);
    }
}

static VAStatus send_buffer(nv_va_context *ctx, VABufferType type,
                            void *data, uint32_t size, uint32_t count)
{
    nv_va_buffer buffer = { .type = type, .data = data, .size = size, .count = count };
    return ctx->codec->process_buffer(ctx, &buffer);
}

static void check_references(void)
{
    rm_device dev = {0};
    dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12);
    nv_driver drv = { .rm = &dev };
    drv.profiles.hardware.codecs[NV_DECODE_CODEC_VC1] = (nv_decode_codec_caps){
        .supported = true, .max_width = 2048, .max_height = 2048,
        .max_surface_width = 2048, .max_surface_height = 2048,
    };
    drv.profiles.frontend[NV_DECODE_CODEC_VC1] = &nv_va_vc1_ops;
    drv.profiles.backend[NV_DECODE_CODEC_VC1] = &nv_vc1_nvdec_ops;
    VASurfaceID ids[3];
    CHECK(!nv_va_surface_pool_init(&drv.surfaces, &drv));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV420,
                                     320, 240, nullptr, 0, 3, ids));
    nv_surface *past = nv_va_surface_pool_get(&drv.surfaces, ids[0]);
    nv_surface *future = nv_va_surface_pool_get(&drv.surfaces, ids[1]);
    nv_surface *target = nv_va_surface_pool_get(&drv.surfaces, ids[2]);
    CHECK(past && future && target);
    nv_va_context ctx = { .config.desc.profile = VAProfileVC1Advanced,
                          .drv = &drv, .codec = &nv_va_vc1_ops, .width = 320, .height = 240 };
    const struct {
        syntax_vc1_ptype_e type;
        VASurfaceID forward, backward;
        VAStatus status;
    } cases[] = {
        { PTYPE_B, ids[0], ids[1], VA_STATUS_SUCCESS },
        { PTYPE_B, VA_INVALID_ID, ids[1], VA_STATUS_ERROR_INVALID_SURFACE },
        { PTYPE_B, ids[0], VA_INVALID_ID, VA_STATUS_ERROR_INVALID_SURFACE },
        { PTYPE_B, ids[0], ids[2], VA_STATUS_ERROR_INVALID_SURFACE },
        { PTYPE_BI, ids[0], ids[1], VA_STATUS_SUCCESS },
        { PTYPE_BI, VA_INVALID_ID, VA_INVALID_ID, VA_STATUS_SUCCESS },
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        ctx.picture = calloc(1, ctx.codec->picture_size);
        CHECK(ctx.picture);
        ctx.picture->target = target;
        VAPictureParameterBufferVC1 params = {
            .coded_width = 320, .coded_height = 240,
            .sequence_fields.bits.profile = 3,
            .picture_fields.bits.picture_type = cases[i].type,
            .forward_reference_picture = cases[i].forward,
            .backward_reference_picture = cases[i].backward,
        };
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
              == cases[i].status);
        if (!cases[i].status) {
            bool b = cases[i].type == PTYPE_B;
            CHECK(ctx.picture->refs[VC1_FORWARD] == (b ? past : nullptr));
            CHECK(ctx.picture->refs[VC1_BACKWARD] == (b ? future : nullptr));
        }
        ctx.codec->release(&ctx, false);
        surface_unref(ctx.picture->refs[VC1_FORWARD]);
        surface_unref(ctx.picture->refs[VC1_BACKWARD]);
        free(ctx.picture);
    }
    surface_unref(target);
    surface_unref(future);
    surface_unref(past);
    nv_va_surface_pool_fini(&drv.surfaces);
}

static void check_wmv3(VAProfile profile, uint32_t sequence)
{
    nv_surface target = { .width = 320, .height = 240, .fourcc = DRM_FORMAT_NV12 };
    nv_va_context ctx = { .config.desc.profile = profile, .codec = &nv_va_vc1_ops,
                          .width = 320, .height = 240 };
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.picture);
    ctx.picture->target = &target;
    CHECK(!ctx.codec->begin(&ctx));
    VAPictureParameterBufferVC1 params = {
        .coded_width = 320, .coded_height = 240,
        .sequence_fields.bits.profile = 3,
        .picture_fields.bits.picture_type = PTYPE_I,
    };
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.sequence_fields.bits.profile = sequence;
    params.sequence_fields.bits.max_b_frames = sequence;
    params.sequence_fields.bits.multires = sequence;
    params.sequence_fields.bits.rangered = 1;
    params.range_reduction_frame = 1;
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));

    /* A start-code lookalike is still part of the raw packet. */
    uint8_t data[] = { 0xff, 0, 0, 1, 0x0b, 7, 8 };
    VASliceParameterBufferVC1 slice = { .slice_data_offset = 1, .slice_data_size = 6 };
    CHECK(!send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1));
    CHECK(!send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1));
    CHECK(!ctx.codec->finish(&ctx));
    const nv_picture_vc1 *pic = (const nv_picture_vc1 *)ctx.picture;
    const nv_bitstream *stream = &ctx.picture->stream;
    CHECK(pic->setup.profile == 1 && pic->setup.maxbframes == sequence);
    CHECK(pic->setup.multires == sequence && pic->setup.explicitEOSPresentFlag);
    CHECK(pic->setup.rangered && pic->setup.rangeredfrm);
    const uint8_t prefix[] = { 0, 0, 1, 0x0d };
    const uint8_t eos[16] = { [2] = 1, [3] = 0x0a, [10] = 1, [11] = 0x0a };
    CHECK(!memcmp(pic->setup.prefixStartCode, prefix, sizeof prefix));
    CHECK(!memcmp(pic->setup.eos, eos, sizeof eos));
    CHECK(pic->setup.stream_len == 6 && pic->setup.slice_count == 1);
    CHECK(stream->offsets[0] == 0 && stream->offsets[1] == 6);
    CHECK(!memcmp(stream->data, data + 1, 6));
    ctx.codec->release(&ctx, false);
    free(stream->data);
    free(stream->offsets);
    free(ctx.picture);
}

static void check_interlace(void)
{
    nv_surface target = { .width = 720, .height = 480, .fourcc = DRM_FORMAT_NV12 };
    nv_va_context ctx = { .config.desc.profile = VAProfileVC1Advanced,
                          .codec = &nv_va_vc1_ops, .width = 720, .height = 480 };
    const struct {
        uint32_t mode, type;
        enum nv_picture_part part;
        syntax_vc1_ptype_e expected;
    } cases[] = {
        { 0, PTYPE_I, NV_FRAME, PTYPE_I },
        { 1, PTYPE_I, NV_FRAME, PTYPE_I },
        { 2, FPTYPE_I_P, NV_FIRST_FIELD, PTYPE_I },
        { 2, FPTYPE_I_P, NV_SECOND_FIELD, PTYPE_P },
        { 2, FPTYPE_P_P, NV_SECOND_FIELD, PTYPE_P }, /* FFmpeg's opening I/P */
        { 2, FPTYPE_BI_B, NV_FIRST_FIELD, PTYPE_BI },
        { 2, FPTYPE_B_BI, NV_SECOND_FIELD, PTYPE_BI },
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        ctx.picture = calloc(1, ctx.codec->picture_size);
        CHECK(ctx.picture);
        ctx.picture->target = &target;
        VAPictureParameterBufferVC1 params = {
            .coded_width = 720, .coded_height = 480,
            .sequence_fields.bits = { .profile = 3, .interlace = 1 },
            .picture_fields.bits = { .frame_coding_mode = cases[i].mode,
                                     .picture_type = cases[i].type,
                                     .is_first_field = cases[i].part != NV_SECOND_FIELD },
            .forward_reference_picture = VA_INVALID_SURFACE,
        };
        CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
        nv_picture_vc1 *pic = (nv_picture_vc1 *)ctx.picture;
        CHECK(pic->setup.interlace && pic->type == cases[i].expected);
        CHECK(ctx.picture->part == cases[i].part);
        uint8_t data[] = { 0xff, 0x80 };
        VASliceParameterBufferVC1 slice = { .slice_data_size = sizeof data };
        CHECK(!send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1));
        CHECK(!send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1));
        CHECK(!ctx.codec->finish(&ctx));
        CHECK(ctx.picture->stream.data[3] == (cases[i].part == NV_SECOND_FIELD ? 0x0c : 0x0d));
        ctx.codec->release(&ctx, false);
        free(ctx.picture->stream.data);
        free(ctx.picture->stream.offsets);
        free(ctx.picture);
    }
}

static void check_range_mapping(void)
{
    nv_surface_alloc dst = {
        .layout = {
            .width = 320, .height = 240, .fourcc = DRM_FORMAT_NV12,
            .plane_count = 2, .object_count = 1,
            .planes = { { .pitch = 320, .padded_rows = 256 },
                        { .pitch = 320, .padded_rows = 128, .offset = 320 * 256 } },
            .image_kind = NV_IMAGE_BLOCK_LINEAR, .gob_height = 1,
            .image_size = 320 * 384, .allocation_size = 131072,
            .modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 1),
        },
        .placement = {
            .kind = RM_MEMORY_KIND_LOCAL,
            .memory_flags = RM_MEMORY_BLOCK_LINEAR, .exportable = true,
        },
    };
    nv_picture_vc1 pic = { .base.coded = { 320, 240 } };
    nv_decode_plan plan;
    CHECK(!nv_vc1_nvdec_ops.plan(nullptr, &pic.base, &dst, nullptr, &plan));
    CHECK(plan.output == NV_OUTPUT_DIRECT && !plan.display.layout.fourcc);
    pic.setup.displayPara.VC1MapUVFlag = 1;
    CHECK(nv_vc1_nvdec_ops.plan(nullptr, &pic.base, &dst, nullptr, &plan) == -ENOTSUP);
    rm_profile copy_profile = { .copy_class = BLACKWELL_DMA_COPY_B };
    rm_device copy_dev = { .profile = copy_profile };
    nv_decoder copy_dec = { .dev = &copy_dev, .copy = (nv_copy_context*)1 };
    CHECK(!nv_vc1_nvdec_ops.plan(&copy_dec, &pic.base, &dst, nullptr, &plan));
    CHECK(plan.output == NV_OUTPUT_COMPOSITE &&
          surface_spec_matches(&plan.display, &dst));
    CHECK(!plan.reconstruction.placement.exportable);
    copy_profile.copy_class = 0;
    copy_dev.profile = copy_profile;
    CHECK(nv_vc1_nvdec_ops.plan(&copy_dec, &pic.base, &dst, nullptr, &plan) == -ENOTSUP);
    copy_dec.copy = nullptr;
    copy_dev.profile = (rm_profile){ .copy_class = BLACKWELL_DMA_COPY_B };
    CHECK(nv_vc1_nvdec_ops.plan(&copy_dec, &pic.base, &dst, nullptr, &plan) == -ENOTSUP);
    pic.setup.displayPara.VC1MapYFlag = 1;
    CHECK(!nv_vc1_nvdec_ops.plan(nullptr, &pic.base, &dst, nullptr, &plan));
    CHECK(plan.output == NV_OUTPUT_DIRECT && surface_spec_matches(&plan.display, &dst));
    CHECK(!plan.reconstruction.placement.exportable);

    /* Kepler can scale UV alone during the field weave. */
    rm_device dev = { .profile.presentation_class = GF100_MSPPP };
    nv_decoder dec = { .dev = &dev };
    dst.layout.image_kind = NV_IMAGE_LINEAR;
    dst.layout.modifier = DRM_FORMAT_MOD_LINEAR;
    dst.placement.memory_flags = 0;
    pic.setup.displayPara.VC1MapYFlag = 0;
    CHECK(!nv_vc1_mspdec_ops.plan(&dec, &pic.base, &dst, nullptr, &plan));
    CHECK(plan.output == NV_OUTPUT_MSPPP && !plan.display.layout.fourcc);
    CHECK(plan.reconstruction.layout.image_kind == NV_IMAGE_MSPDEC_FIELDS);
}

static void check_mspdec(void)
{
    /* R470 CUVID descriptors for SA00050 and ilaced_twomv. */
    CHECK(mspdec_vc1_coloc_units(20, 15) == 0xf0);
    CHECK(mspdec_vc1_coloc_units(120, 68) == 0x17e8);
    CHECK(mspdec_ring_bytes(20, 15) == 0x4c000);
    CHECK(mspdec_ring_bytes(120, 68) == 0x769400);
    nvdec_vc1_pic_s p = { .FrameWidth = 1920, .FrameHeight = 1080, .interlace = 1 };
    struct vc1_bsp bsp = msvld_vc1_header(&p);
    CHECK(bsp.width == 1920 && bsp.height == 1080 && bsp.interlaced);
}

int32_t main(void)
{
    check_mspdec();
    check_range_mapping();
    check_interlace();
    check_wmv3(VAProfileVC1Simple, 0);
    check_wmv3(VAProfileVC1Main, 0);
    check_wmv3(VAProfileVC1Main, 1);
    check_workspace();
    check_references();
    nv_surface target = { .width = 768, .height = 512, .fourcc = DRM_FORMAT_NV12 };
    nv_va_context ctx = { .config.desc.profile = VAProfileVC1Advanced,
                          .codec = &nv_va_vc1_ops, .width = 720, .height = 480 };
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.picture);
    ctx.picture->target = &target;
    CHECK(!ctx.codec->begin(&ctx));
    VAPictureParameterBufferVC1 params = {
        .coded_width = 720, .coded_height = 480,
        .sequence_fields.bits = { .profile = 3, .overlap = 1 },
        .picture_fields.bits.picture_type = 5, /* reserved */
    };
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.picture_fields.bits.picture_type = PTYPE_I;
    params.picture_fields.bits.frame_coding_mode = 2;
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.picture_fields.bits.frame_coding_mode = 0;
    params.range_mapping_fields.bits.chroma_flag = 1;
    params.range_mapping_fields.bits.luma_flag = 1;
    params.range_mapping_fields.bits.luma = 0;
    params.range_mapping_fields.bits.chroma = 7;
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
    CHECK(ctx.codec->finish(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    VASliceParameterBufferVC1 slices[] = {
        { .slice_data_offset = 1, .slice_data_size = 2 },
        { .slice_data_offset = 3, .slice_data_size = 8, .slice_vertical_position = 2 },
    };
    uint8_t data[] = { 0xff, 7, 8, 0, 0, 1, 0x0b, 0, 0, 3, 1 };
    CHECK(!send_buffer(&ctx, VASliceParameterBufferType, slices, sizeof *slices, 2));
    memset(slices, 0, sizeof slices);
    CHECK(!send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1));
    CHECK(!ctx.codec->finish(&ctx));
    const nv_picture_vc1 *pic = (const nv_picture_vc1 *)ctx.picture;
    CHECK(pic->setup.profile == 2 && pic->setup.overlap == 1);
    CHECK(pic->setup.displayPara.VC1MapYFlag && pic->setup.displayPara.MapYValue == 0);
    CHECK(pic->setup.displayPara.VC1MapUVFlag && pic->setup.displayPara.MapUVValue == 7);
    CHECK(pic->setup.FrameWidth == 720 && pic->setup.FrameHeight == 480);
    CHECK(pic->setup.CodedWidth == 720 && pic->setup.CodedHeight == 480);
    const uint8_t expected[14 + 16] = { 0, 0, 1, 0x0d, 7, 8, 0, 0, 1, 0x0b, 0, 0, 3, 1 };
    const nv_bitstream *stream = &ctx.picture->stream;
    CHECK(pic->setup.stream_len == sizeof expected && pic->setup.slice_count == 2);
    CHECK(stream->offsets[0] == 0 && stream->offsets[1] == 6 && stream->offsets[2] == 14);
    CHECK(!memcmp(stream->data, expected, sizeof expected));
    ctx.codec->release(&ctx, false);
    free(stream->data);
    free(stream->offsets);
    free(ctx.picture);
    return 0;
}
