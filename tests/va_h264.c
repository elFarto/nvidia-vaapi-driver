#include <drm_fourcc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "decode/h264.h"
#include "driver.h"
#include "fourcc.h"
#include "nvdec/h264.h"
#include "nvdec/h264_mspdec.h"
#include "nvdec/h264_new_nvdec.h"
#include "nvdec/h264_nvdec.h"
#include "video/h264.h"
#include "../src/common/msvld_h264.h"

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static VAStatus send_buffer(nv_va_context *ctx, VABufferType type,
                            void *data, uint32_t size, uint32_t count)
{
    nv_va_buffer buffer = { .type = type, .data = data, .size = size, .count = count };
    return ctx->codec->process_buffer(ctx, &buffer);
}

static void init_test_context(nv_va_context* ctx, nv_driver* drv, VAProfile profile,
                              uint8_t bit_depth, uint32_t chroma, uint32_t rt_formats,
                              uint32_t width, uint32_t height, VASurfaceID target)
{
    *ctx = (nv_va_context){
        .config.desc = {
            .profile = profile,
            .entrypoint = VAEntrypointVLD,
            .codec = NV_DECODE_CODEC_H264,
            .bit_depth = bit_depth,
            .chroma = chroma,
            .rt_formats = rt_formats,
        },
        .drv = drv,
        .codec = &nv_va_h264_ops,
        .width = width,
        .height = height,
    };
    ctx->state = calloc(1, ctx->codec->state_size);
    ctx->picture = calloc(1, ctx->codec->picture_size);
    CHECK(ctx->state && ctx->picture);
    ctx->picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
    CHECK(ctx->picture->target);
}

static void destroy_test_context(nv_va_context* ctx)
{
    if (ctx->picture) {
        ctx->codec->release(ctx, false);
        for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
            surface_unref(ctx->picture->refs[i]);
        }
        surface_unref(ctx->picture->target);
        free(ctx->picture->stream.data);
        free(ctx->picture->stream.offsets);
        free(ctx->picture);
        ctx->picture = nullptr;
    }
    free(ctx->state);
    ctx->state = nullptr;
}

static VAStatus send_params_case(nv_driver* drv, VAProfile profile, uint8_t config_depth,
                                 uint32_t config_chroma, uint32_t config_rt,
                                 VASurfaceID target, VAPictureParameterBufferH264* params)
{
    nv_va_context ctx;
    init_test_context(&ctx, drv, profile, config_depth, config_chroma, config_rt,
                      448, 288, target);
    VAStatus status = send_buffer(&ctx, VAPictureParameterBufferType, params, sizeof *params, 1);
    destroy_test_context(&ctx);
    return status;
}

static void check_workspace(void)
{
    h264_workspace w = h264_get_workspace(40, 23, 2);
    CHECK(w.history_units == 0x78 && w.mbhist_bytes == 0x1100);
    CHECK(w.coloc_offset == 0x8900 && w.coloc_stride == 0xf0 * 256);
    CHECK(msvld_h264_ring_bytes(40, 23) == 0xffb00);
    CHECK(4 * H264_INTER_BYTES_PER_SLICE == 0x800);
    CHECK(w.bytes == w.coloc_offset + 2 * 61440);
    w = h264_get_workspace(25, 17, 17);
    CHECK(w.bytes == w.coloc_offset + 17 * 28928);
    w = h264_get_workspace(120, 68, 5);
    CHECK(w.bytes == w.coloc_offset + 5 * 522240);
}

static void check_state_finalize(void)
{
    h264_state state = {
        .legacy = true,
        .field_slot = 0,
        .valid = { true },
        .sequence = { 5 },
    };
    nvdec_h264_pic_s p = {
        .CurrColIdx = 2,
        .field_pic_flag = 1,
        .ref_pic_flag = 1,
    };
    h264_state next = {0};
    h264_finalize_state(&next, &state, &p, 7);
    CHECK(next.legacy && next.field_slot == 2 && next.field[2]);
    CHECK(next.valid[2] && next.sequence[2] == 7);
    nv_decoder dec = { .private_data = &state };
    h264_commit_state(&dec, &next);
    CHECK(state.field_slot == 2 && state.valid[2] && state.sequence[2] == 7);
}

static void check_fields(nv_driver *drv, VASurfaceID target)
{
    nv_va_context ctx = { .config.desc.profile = VAProfileH264Main, .config.desc.bit_depth = 8,
                          .config.desc.chroma = NV_DECODE_CHROMA_420, .config.desc.rt_formats = VA_RT_FORMAT_YUV420,
                          .drv = drv, .codec = &nv_va_h264_ops, .width = 400, .height = 288 };
    ctx.state = calloc(1, ctx.codec->state_size);
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.state && ctx.picture);
    nv_surface *surface = nv_va_surface_pool_get(&drv->surfaces, target);
    CHECK(surface);
    nv_picture_h264 *pic = (nv_picture_h264 *)ctx.picture;
    VAPictureParameterBufferH264 params = {
        .picture_width_in_mbs_minus1 = 24, .picture_height_in_mbs_minus1 = 17,
        .seq_fields.bits = { .chroma_format_idc = 1, .mb_adaptive_frame_field_flag = 1 },
        .pic_fields.bits = { .reference_pic_flag = 1 },
        .CurrPic = { .picture_id = target, .TopFieldOrderCnt = 4, .BottomFieldOrderCnt = 5 },
        .num_ref_frames = 1, .frame_num = 2,
    };
    for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    ctx.picture->target = surface;
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
    CHECK(pic->base.part == NV_FRAME && pic->setup.MbaffFrameFlag && pic->mbaff_stream);
    CHECK(msvld_h264_header(&pic->setup).mbaff);
    ctx.codec->release(&ctx, true);

    /* A bottom-first pair still uses one target. Reject duplicate parity
     * and mismatched frame numbers without consuming the pending field. */
    params.pic_fields.bits.field_pic_flag = 1;
    for (uint32_t bottom = 0; bottom <= 1; ++bottom) {
        memset(ctx.picture, 0, ctx.codec->picture_size);
        ctx.picture->target = surface;
        params.ReferenceFrames[0].flags = VA_PICTURE_H264_INVALID;
        uint32_t first = bottom ? VA_PICTURE_H264_BOTTOM_FIELD : VA_PICTURE_H264_TOP_FIELD;
        params.CurrPic.flags = first;
        CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
        CHECK(pic->base.part == NV_FIRST_FIELD && !pic->setup.MbaffFrameFlag);
        CHECK(pic->setup.bottom_field_flag == bottom && !pic->setup.second_field);
        struct h264_bsp header = msvld_h264_header(&pic->setup);
        CHECK(!header.mbaff && header.field_pic_flag && header.bottom_field_flag == bottom);
        ctx.codec->release(&ctx, true);

        memset(ctx.picture, 0, ctx.codec->picture_size);
        ctx.picture->target = surface;
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
              == VA_STATUS_ERROR_INVALID_PARAMETER);
        ctx.codec->release(&ctx, false);
        params.ReferenceFrames[0] = params.CurrPic;
        params.ReferenceFrames[0].flags |= VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        params.ReferenceFrames[0].frame_idx = params.frame_num;
        params.CurrPic.flags = bottom ? VA_PICTURE_H264_TOP_FIELD : VA_PICTURE_H264_BOTTOM_FIELD;
        ++params.frame_num;
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
              == VA_STATUS_ERROR_INVALID_PARAMETER);
        ctx.codec->release(&ctx, false);
        --params.frame_num;
        CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
        CHECK(pic->base.part == NV_SECOND_FIELD && pic->setup.second_field);
        CHECK(pic->setup.bottom_field_flag != bottom && !pic->base.refs[0]);
        CHECK(pic->first_field.state == (1u << bottom) && pic->first_field.is_field);
        CHECK(pic->first_field.FieldOrderCnt[0] == 4 + bottom);
        CHECK(pic->first_field.FieldOrderCnt[1] == 4 + bottom);
        ctx.codec->release(&ctx, true);
    }
    surface_unref(surface);
    free(ctx.picture);
    free(ctx.state);
}

static void check_attributes(nv_driver* drv)
{
    VASurfaceAttrib attrs[8];
    uint32_t count = 8;
    CHECK(!nv_va_h264_ops.surface_attributes(&drv->profiles.hardware.codecs[NV_DECODE_CODEC_H264], attrs, &count));
    CHECK(count == 4);
    bool nv12 = false, p010 = false, p208 = false, p210 = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (attrs[i].type == VASurfaceAttribPixelFormat) {
            uint32_t fourcc = (uint32_t)attrs[i].value.value.i;
            nv12 |= fourcc == VA_FOURCC_NV12;
            p010 |= fourcc == VA_FOURCC_P010;
            p208 |= fourcc == VA_FOURCC_P208;
            p210 |= fourcc == VA_FOURCC_P210;
        }
    }
    CHECK(nv12 && p010 && p208 && p210);
    nv_decode_codec_caps low = drv->profiles.hardware.codecs[NV_DECODE_CODEC_H264];
    low.max_bit_depth = 8;
    count = 8;
    CHECK(!nv_va_h264_ops.surface_attributes(&low, attrs, &count));
    CHECK(count == 2);
    low.chroma = NV_DECODE_CHROMA_420;
    count = 8;
    CHECK(!nv_va_h264_ops.surface_attributes(&low, attrs, &count));
    CHECK(count == 1);
}

static void check_high10(nv_driver* drv, VASurfaceID target)
{
    nv_va_context ctx = { .config.desc.profile = VAProfileH264High10, .config.desc.bit_depth = 10,
                          .config.desc.chroma = NV_DECODE_CHROMA_420, .config.desc.rt_formats = VA_RT_FORMAT_YUV420_10,
                          .drv = drv, .codec = &nv_va_h264_ops, .width = 400, .height = 256 };
    ctx.state = calloc(1, ctx.codec->state_size);
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.state && ctx.picture);
    nv_surface* surface = nv_va_surface_pool_get(&drv->surfaces, target);
    CHECK(surface && surface->fourcc == DRM_FORMAT_P010);
    nv_picture_h264* pic = (nv_picture_h264*)ctx.picture;
    VAPictureParameterBufferH264 params = {
        .picture_width_in_mbs_minus1 = 24, .picture_height_in_mbs_minus1 = 15,
        .seq_fields.bits = { .chroma_format_idc = 1, .frame_mbs_only_flag = 1 },
        .pic_fields.bits = { .reference_pic_flag = 1 },
        .CurrPic = { .picture_id = target },
        .num_ref_frames = 1,
        .bit_depth_luma_minus8 = 2, .bit_depth_chroma_minus8 = 2,
    };
    for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    ctx.picture->target = surface;
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
    CHECK(pic->bit_depth == 10 && pic->intra_pic_flag && !pic->mbaff_stream);
    CHECK(pic->setup.pic_init_qp_minus26 == 0 && pic->setup.FrameHeightInMbs == 16);
    ctx.codec->release(&ctx, false);

    memset(ctx.picture, 0, ctx.codec->picture_size);
    ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
    CHECK(ctx.picture->target);
    params.seq_fields.bits.frame_mbs_only_flag = 0;
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
    ctx.codec->release(&ctx, false);
    surface_unref(ctx.picture->target);
    surface_unref(surface);
    free(ctx.picture);
    free(ctx.state);
}

static void check_high422_setup(void)
{
    nv_layout_params params = {
        .pitch_alignment = 64, .row_alignment = 32, .plane_alignment = 256, .allocation_alignment = 65536,
    };
    nv_picture_h264 pic = { .bit_depth = 10, .max_refs = 1 };
    nvdec_h264_pic_s p = { .PicWidthInMbs = 40, .FrameHeightInMbs = 23, .chroma_format_idc = 2 };
    p.pic_init_qp_minus26 = -3;
    p.chroma_qp_index_offset = -2;
    p.second_chroma_qp_index_offset = -2;
    p.entropy_coding_mode_flag = 1;
    p.deblocking_filter_control_present_flag = 1;
    p.transform_8x8_mode_flag = 1;
    nv_layout layout = {0};
    CHECK(nv_layout_build(&params, 640, 384, DRM_FORMAT_P210, &layout) == 0);
    uint8_t setup[NV_H264_NEW_SETUP_BYTES];
    nv_h264_new_build_setup(setup, &pic, &p, &layout, 8976);
    CHECK(setup[0x1c9] == 0x80 && setup[0x1ca] == 0);
    CHECK(setup[0x1ce] == 0x24);
    uint16_t pitch16 = 0;
    memcpy(&pitch16, setup + 0x1d0, sizeof pitch16);
    CHECK(pitch16 == 40);
    CHECK(setup[0x1d8] == 0xaa);
    CHECK(setup[0x1db] == 0x20);
    uint64_t syntax = 0;
    memcpy(&syntax, setup + 0x1de, sizeof syntax);
    CHECK(((syntax >> 36) & 0x7f) == 0x7d);

    /* 4:2:0 keeps the 6 * (bit_depth - 8) syntax adjustment. */
    pic.bit_depth = 10;
    p.chroma_format_idc = 1;
    CHECK(nv_layout_build(&params, 640, 384, DRM_FORMAT_P010, &layout) == 0);
    nv_h264_new_build_setup(setup, &pic, &p, &layout, 8976);
    CHECK(setup[0x1ce] == 0x1c);
    CHECK(setup[0x1db] == 0x10);
    memcpy(&syntax, setup + 0x1de, sizeof syntax);
    CHECK(((syntax >> 36) & 0x7f) == 0x71);
}

static void check_high422(nv_driver* drv, VASurfaceID nv16, VASurfaceID p210)
{
    for (uint32_t depth = 8; depth <= 10; depth += 2) {
        VASurfaceID target = depth == 8 ? nv16 : p210;
        nv_va_context ctx = { .config.desc.profile = VAProfileH264High422,
                              .config.desc.bit_depth = 10,
                              .config.desc.chroma = NV_DECODE_CHROMA_422,
                              .config.desc.rt_formats = VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10,
                              .drv = drv, .codec = &nv_va_h264_ops, .width = 400, .height = 256 };
        ctx.state = calloc(1, ctx.codec->state_size);
        ctx.picture = calloc(1, ctx.codec->picture_size);
        CHECK(ctx.state && ctx.picture);
        nv_surface* surface = nv_va_surface_pool_get(&drv->surfaces, target);
        CHECK(surface && surface->fourcc == (depth == 8 ? DRM_FORMAT_NV16 : DRM_FORMAT_P210));
        nv_picture_h264* pic = (nv_picture_h264*)ctx.picture;
        VAPictureParameterBufferH264 params = {
            .picture_width_in_mbs_minus1 = 24, .picture_height_in_mbs_minus1 = 15,
            .seq_fields.bits = { .chroma_format_idc = 2, .frame_mbs_only_flag = 1 },
            .pic_fields.bits = { .reference_pic_flag = 1 },
            .CurrPic = { .picture_id = target },
            .num_ref_frames = 1,
            .bit_depth_luma_minus8 = (uint8_t)(depth - 8),
            .bit_depth_chroma_minus8 = (uint8_t)(depth - 8),
        };
        for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
            params.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
        }
        ctx.picture->target = surface;
        CHECK(!ctx.codec->begin(&ctx));
        CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
        CHECK(pic->bit_depth == depth && pic->setup.chroma_format_idc == 2);
        CHECK(pic->intra_pic_flag && !pic->mbaff_stream);
        CHECK(pic->setup.pic_init_qp_minus26 == 0 && pic->setup.FrameHeightInMbs == 16);
        ctx.codec->release(&ctx, false);

        /* High 4:2:2 is progressive-only in this backend. */
        memset(ctx.picture, 0, ctx.codec->picture_size);
        ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
        CHECK(ctx.picture->target);
        params.seq_fields.bits.frame_mbs_only_flag = 0;
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
        params.seq_fields.bits.frame_mbs_only_flag = 1;
        params.bit_depth_luma_minus8 = 4;
        params.bit_depth_chroma_minus8 = 4;
        CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
        ctx.codec->release(&ctx, false);
        surface_unref(ctx.picture->target);
        surface_unref(surface);
        free(ctx.picture);
        free(ctx.state);
    }
}

static void check_dpb_stress(void)
{
    nv_surface surfaces[18] = {0};
    nv_picture_h264 pic = {0};
    h264_state state = {0}, next = {0};
    nv_bindings bindings = {.target.va = 0x100000};
    uint64_t bases[H264_SLOTS];
    nvdec_h264_pic_s p = {0};
    pic.max_refs = 16;
    pic.setup.ref_pic_flag = 1;
    for (uint32_t i = 0; i < 16; ++i) {
        state.valid[i] = true;
        state.sequence[i] = i + 100;
        state.dpb_position[i] = i;
        surfaces[i].writer_sequence = i + 100;
    }
    /* Evict slot 5 and keep slot 0 as a long-term reference. */
    uint32_t ref_count = 0;
    for (uint32_t slot = 0; slot < 16; ++slot) {
        if (slot == 5) {
            continue;
        }
        uint32_t i = ref_count++;
        pic.base.refs[i] = &surfaces[slot];
        bindings.refs[i] = (nv_image_view){.va = 0x200000 + i * 0x1000, .size = 0x1000};
        pic.setup.dpb[i] = (nvdec_dpb_entry_s){
            .state = 3,
            .is_long_term = slot == 0,
            .top_field_marking = slot == 0 ? 2 : 1,
            .bottom_field_marking = slot == 0 ? 2 : 1,
            .FieldOrderCnt = { (int32_t)slot * 4, (int32_t)slot * 4 },
            .FrameIdx = slot == 0 ? 7 : (int32_t)slot,
        };
    }
    CHECK(!h264_bind_slots(&state, &pic, &bindings, &p, bases, &next));
    CHECK(p.CurrPicIdx == 5 && p.CurrColIdx == 5);
    CHECK(next.dpb_position[5] == NV_MAX_REFERENCES);
    CHECK(p.dpb[0].is_long_term && p.dpb[0].FrameIdx == 7 && p.dpb[0].index == 0 && p.dpb[0].col_idx == 0);
    CHECK(p.dpb[5].state == 0);
    for (uint32_t i = 0; i < ref_count; ++i) {
        uint32_t slot = pic.setup.dpb[i].is_long_term ? 0 : (uint32_t)pic.setup.dpb[i].FrameIdx;
        /* FrameIdx equals the slot for the short-term entries above. */
        CHECK(slot < 16 && slot != 5);
        CHECK(bases[slot] == bindings.refs[i].va);
        CHECK(p.dpb[slot].index == slot && p.dpb[slot].col_idx == slot);
    }

    /* The new picture becomes reference slot 5 on retirement. */
    surfaces[16].writer_sequence = 500;
    p.ref_pic_flag = 1;
    h264_finalize_state(&next, &state, &p, 500);
    CHECK(next.valid[5] && next.sequence[5] == 500 && !next.field[5]);
    state = next;
    memset(&next, 0, sizeof next);
    memset(&pic.setup.dpb, 0, sizeof pic.setup.dpb);
    memset(pic.base.refs, 0, sizeof pic.base.refs);
    memset(bindings.refs, 0, sizeof bindings.refs);
    bindings.target.va = 0x300000;
    ref_count = 0;
    for (uint32_t slot = 0; slot < 16; ++slot) {
        uint32_t i = ref_count++;
        pic.base.refs[i] = slot == 5 ? &surfaces[16] : &surfaces[slot];
        bindings.refs[i] = (nv_image_view){.va = 0x400000 + i * 0x1000, .size = 0x1000};
        pic.setup.dpb[i] = (nvdec_dpb_entry_s){
            .state = 3,
            .is_long_term = slot == 0,
            .top_field_marking = slot == 0 ? 2 : 1,
            .bottom_field_marking = slot == 0 ? 2 : 1,
            .FieldOrderCnt = { (int32_t)slot * 4, (int32_t)slot * 4 },
            .FrameIdx = slot == 0 ? 7 : (slot == 5 ? 8 : (int32_t)slot),
        };
    }
    CHECK(!h264_bind_slots(&state, &pic, &bindings, &p, bases, &next));
    CHECK(p.CurrPicIdx == 16 && p.CurrColIdx == 16);
    CHECK(p.dpb[0].is_long_term && p.dpb[0].FrameIdx == 7);
    CHECK(p.dpb[5].state == 3 && p.dpb[5].index == 5 && p.dpb[5].col_idx == 5);
    CHECK(p.dpb[5].FrameIdx == 8);
    CHECK(bases[16] == bindings.target.va);
}

static void check_long_term_lists(void)
{
    nv_layout_params params = {
        .pitch_alignment = 64, .row_alignment = 32, .plane_alignment = 256, .allocation_alignment = 65536,
    };
    nv_layout layout = {0};
    CHECK(nv_layout_build(&params, 64, 64, DRM_FORMAT_NV12, &layout) == 0);
    nv_picture_h264 pic = { .bit_depth = 8, .max_refs = 4 };
    nvdec_h264_pic_s p = {
        .PicWidthInMbs = 4, .FrameHeightInMbs = 4,
        .frame_mbs_only_flag = 1, .direct_8x8_inference_flag = 1,
        .log2_max_frame_num_minus4 = 0, .CurrPicIdx = 3, .CurrColIdx = 3,
        .frame_num = 4, .CurrFieldOrderCnt = { 8, 8 },
    };
    p.dpb[0] = (nvdec_dpb_entry_s){
        .state = 3, .is_long_term = 1, .top_field_marking = 2, .bottom_field_marking = 2,
        .FieldOrderCnt = { 0, 0 }, .FrameIdx = 1,
    };
    p.dpb[1] = (nvdec_dpb_entry_s){
        .state = 3, .top_field_marking = 1, .bottom_field_marking = 1,
        .FieldOrderCnt = { 4, 4 }, .FrameIdx = 1,
    };
    p.dpb[2] = (nvdec_dpb_entry_s){
        .state = 3, .top_field_marking = 1, .bottom_field_marking = 1,
        .FieldOrderCnt = { 12, 12 }, .FrameIdx = 3,
    };
    uint8_t setup[NV_H264_NEW_SETUP_BYTES];
    nv_h264_new_build_setup(setup, &pic, &p, &layout, 0);
    CHECK(!memcmp(setup + 0x40, &p.dpb[0], sizeof p.dpb[0]));
    const uint8_t p_list[4] = { 2, 1, 0, 0x1f };
    const uint8_t list0[4] = { 1, 2, 0, 0x1f };
    const uint8_t list1[4] = { 2, 1, 0, 0x1f };
    CHECK(!memcmp(setup + 0x140, p_list, sizeof p_list));
    CHECK(!memcmp(setup + 0x160, list0, sizeof list0));
    CHECK(!memcmp(setup + 0x180, list1, sizeof list1));
}

static void check_config_boundaries(nv_driver* drv, VASurfaceID nv12, VASurfaceID p010,
                                    VASurfaceID nv16, VASurfaceID p210)
{
    const VAPictureH264 invalid = { .flags = VA_PICTURE_H264_INVALID };
    const VAPictureParameterBufferH264 base = {
        .picture_width_in_mbs_minus1 = 1, .picture_height_in_mbs_minus1 = 1,
        .seq_fields.bits = { .chroma_format_idc = 1, .frame_mbs_only_flag = 1 },
        .pic_fields.bits = { .reference_pic_flag = 1 },
        .num_ref_frames = 1,
    };
    VAPictureParameterBufferH264 params = base;
    for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i] = invalid;
    }
    params.CurrPic.picture_id = p010;
    params.bit_depth_luma_minus8 = params.bit_depth_chroma_minus8 = 2;
    CHECK(!send_params_case(drv, VAProfileH264High10, 10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10,
                            p010, &params));
    params.CurrPic.picture_id = nv12;
    params.bit_depth_luma_minus8 = params.bit_depth_chroma_minus8 = 0;
    CHECK(send_params_case(drv, VAProfileH264High10, 10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10,
                           nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.CurrPic.picture_id = p210;
    params.seq_fields.bits.chroma_format_idc = 2;
    params.bit_depth_luma_minus8 = params.bit_depth_chroma_minus8 = 2;
    CHECK(send_params_case(drv, VAProfileH264High10, 10, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420_10,
                           p210, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(!send_params_case(drv, VAProfileH264High422, 10, NV_DECODE_CHROMA_422,
                            VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10, p210, &params));
    params.CurrPic.picture_id = nv16;
    params.bit_depth_luma_minus8 = params.bit_depth_chroma_minus8 = 0;
    CHECK(!send_params_case(drv, VAProfileH264High422, 10, NV_DECODE_CHROMA_422,
                            VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10, nv16, &params));
    params.CurrPic.picture_id = p210;
    params.bit_depth_luma_minus8 = params.bit_depth_chroma_minus8 = 2;
    CHECK(send_params_case(drv, VAProfileH264High422, 10, NV_DECODE_CHROMA_422, VA_RT_FORMAT_YUV422,
                           p210, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.CurrPic.picture_id = p010;
    params.seq_fields.bits.chroma_format_idc = 1;
    CHECK(send_params_case(drv, VAProfileH264High422, 10, NV_DECODE_CHROMA_422,
                           VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10, p010, &params)
          == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.CurrPic.picture_id = p010;
    CHECK(send_params_case(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420,
                           p010, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
}

static void check_syntax_rejections(nv_driver* drv, VASurfaceID nv12, VASurfaceID nv16)
{
    const VAPictureH264 invalid = { .flags = VA_PICTURE_H264_INVALID };
    VAPictureParameterBufferH264 params = {
        .picture_width_in_mbs_minus1 = 1, .picture_height_in_mbs_minus1 = 1,
        .seq_fields.bits = { .chroma_format_idc = 1, .frame_mbs_only_flag = 1 },
        .pic_fields.bits = { .reference_pic_flag = 1 },
        .CurrPic = { .picture_id = nv12 },
        .num_ref_frames = 2,
    };
    for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i] = invalid;
    }
    VAStatus (*send)(nv_driver*, VAProfile, uint8_t, uint32_t, uint32_t, VASurfaceID, VAPictureParameterBufferH264*) = send_params_case;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_SUCCESS);
    params.seq_fields.bits.chroma_format_idc = 0;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.seq_fields.bits.chroma_format_idc = 3;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.seq_fields.bits.chroma_format_idc = 1;
    params.seq_fields.bits.residual_colour_transform_flag = 1;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.seq_fields.bits.residual_colour_transform_flag = 0;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    params.num_slice_groups_minus1 = 1;
#pragma GCC diagnostic pop
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_UNIMPLEMENTED);
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    params.num_slice_groups_minus1 = 0;
#pragma GCC diagnostic pop
    params.pic_fields.bits.redundant_pic_cnt_present_flag = 1;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.pic_fields.bits.redundant_pic_cnt_present_flag = 0;
    params.bit_depth_luma_minus8 = 2;
    params.bit_depth_chroma_minus8 = 2;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.bit_depth_luma_minus8 = params.bit_depth_chroma_minus8 = 4;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.bit_depth_luma_minus8 = 0;
    params.bit_depth_chroma_minus8 = 2;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.bit_depth_chroma_minus8 = 0;
    params.pic_fields.bits.field_pic_flag = 1;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.pic_fields.bits.field_pic_flag = 0;
    params.seq_fields.bits.mb_adaptive_frame_field_flag = 1;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.seq_fields.bits.mb_adaptive_frame_field_flag = 0;
    params.seq_fields.bits.frame_mbs_only_flag = 0;
    params.picture_height_in_mbs_minus1 = 0;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.seq_fields.bits.frame_mbs_only_flag = 1;
    params.picture_height_in_mbs_minus1 = 1;
    params.CurrPic.flags = VA_PICTURE_H264_TOP_FIELD;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.CurrPic.flags = 0;
    params.CurrPic.picture_id = nv16;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_SURFACE);
    params.CurrPic.picture_id = nv12;
    params.ReferenceFrames[0] = (VAPictureH264){
        .picture_id = nv16, .frame_idx = 1,
        .flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE | VA_PICTURE_H264_LONG_TERM_REFERENCE,
    };
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.ReferenceFrames[0].flags = VA_PICTURE_H264_LONG_TERM_REFERENCE;
    params.ReferenceFrames[0].frame_idx = 16;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    params.ReferenceFrames[0].frame_idx = 16;
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.ReferenceFrames[0].frame_idx = 1;
    params.ReferenceFrames[1] = params.ReferenceFrames[0];
    CHECK(send(drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420, nv12, &params) == VA_STATUS_ERROR_INVALID_PARAMETER);
}

static VAStatus try_picture_slices(nv_driver* drv, VASurfaceID nv12, uint32_t width, uint32_t height,
                                   VASliceParameterBufferH264* slices, uint32_t slice_count,
                                   const uint8_t* data, size_t size)
{
    nv_va_context ctx;
    init_test_context(&ctx, drv, VAProfileH264High, 8, NV_DECODE_CHROMA_420, VA_RT_FORMAT_YUV420,
                      width, height, nv12);
    const VAPictureH264 invalid = { .flags = VA_PICTURE_H264_INVALID };
    VAPictureParameterBufferH264 params = {
        .picture_width_in_mbs_minus1 = width / 16 - 1, .picture_height_in_mbs_minus1 = height / 16 - 1,
        .seq_fields.bits = { .chroma_format_idc = 1, .frame_mbs_only_flag = 1 },
        .pic_fields.bits = { .reference_pic_flag = 1 },
        .CurrPic = { .picture_id = nv12 },
        .num_ref_frames = 1,
    };
    for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i] = invalid;
    }
    VAIQMatrixBufferH264 iq = {0};
    VAStatus status = send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1);
    if (status == VA_STATUS_SUCCESS) {
        status = send_buffer(&ctx, VAIQMatrixBufferType, &iq, sizeof iq, 1);
    }
    if (status == VA_STATUS_SUCCESS) {
        status = send_buffer(&ctx, VASliceParameterBufferType, slices, sizeof *slices, slice_count);
    }
    if (status == VA_STATUS_SUCCESS) {
        status = send_buffer(&ctx, VASliceDataBufferType, (void*)data, (uint32_t)size, 1);
    }
    if (status == VA_STATUS_SUCCESS) {
        status = ctx.codec->finish(&ctx);
    }
    destroy_test_context(&ctx);
    return status;
}

static VAStatus try_slice(nv_driver* drv, VASurfaceID nv12,
                          VASliceParameterBufferH264* slices, uint32_t slice_count,
                          const uint8_t* data, size_t size)
{
    return try_picture_slices(drv, nv12, 32, 32, slices, slice_count, data, size);
}

static void check_large_slices(nv_driver* drv, VASurfaceID nv12)
{
    /* The second slice starts at MB 65536, encoded as ue(65536).
     * Both VA fields are zero. This only exercises the frontend. */
    uint8_t data[] = { 0x61, 0x80, 0x61, 0, 0, 0x80, 0, 0x80 };
    VASliceParameterBufferH264 slices[] = {
        { .slice_data_size = 2, .slice_type = 1 },
        { .slice_data_offset = 2, .slice_data_size = 6, .slice_type = 1 },
    };
    CHECK(try_picture_slices(drv, nv12, 7680, 4320, slices, 2, data, sizeof data) == VA_STATUS_SUCCESS);
    slices[1].first_mb_in_slice = 1;
    CHECK(try_picture_slices(drv, nv12, 7680, 4320, slices, 2, data, sizeof data) == VA_STATUS_ERROR_INVALID_PARAMETER);
    slices[1].first_mb_in_slice = 0;
    slices[1].slice_data_size = 5;
    CHECK(try_picture_slices(drv, nv12, 7680, 4320, slices, 2, data, sizeof data) == VA_STATUS_ERROR_INVALID_PARAMETER);
    slices[1].slice_data_size = 6;
    data[5] = 0x40;
    data[7] = 0x20; /* ue(131072) exceeds 480 x 270 macroblocks. */
    CHECK(try_picture_slices(drv, nv12, 7680, 4320, slices, 2, data, sizeof data) == VA_STATUS_ERROR_INVALID_PARAMETER);
}

static void check_slice_rejections(nv_driver* drv, VASurfaceID nv12)
{
    const uint8_t valid_data[] = { 0x61, 0x81 };
    VASliceParameterBufferH264 slice = {
        .slice_data_offset = 0, .slice_data_size = sizeof valid_data,
        .slice_type = 1, .first_mb_in_slice = 0,
    };
    CHECK(try_slice(drv, nv12, &slice, 1, valid_data, sizeof valid_data) == VA_STATUS_SUCCESS);
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
    CHECK(try_slice(drv, nv12, &slice, 1, valid_data, sizeof valid_data) == VA_STATUS_ERROR_UNIMPLEMENTED);
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slice.slice_type = 3;
    CHECK(try_slice(drv, nv12, &slice, 1, valid_data, sizeof valid_data) == VA_STATUS_ERROR_UNIMPLEMENTED);
    slice.slice_type = 4;
    CHECK(try_slice(drv, nv12, &slice, 1, valid_data, sizeof valid_data) == VA_STATUS_ERROR_UNIMPLEMENTED);
    slice.slice_type = 1;
    slice.first_mb_in_slice = 1;
    CHECK(try_slice(drv, nv12, &slice, 1, valid_data, sizeof valid_data) == VA_STATUS_ERROR_UNIMPLEMENTED);
    slice.first_mb_in_slice = 0;
    const uint8_t partition[] = { 0x63, 0x80 };
    slice.slice_data_size = sizeof partition;
    CHECK(try_slice(drv, nv12, &slice, 1, partition, sizeof partition) == VA_STATUS_ERROR_UNIMPLEMENTED);
    const uint8_t nonref[] = { 0x01, 0x81 };
    slice.slice_data_size = sizeof nonref;
    CHECK(try_slice(drv, nv12, &slice, 1, nonref, sizeof nonref) == VA_STATUS_ERROR_INVALID_PARAMETER);
    const uint8_t forbidden[] = { 0xe1, 0x81 };
    slice.slice_data_size = sizeof forbidden;
    CHECK(try_slice(drv, nv12, &slice, 1, forbidden, sizeof forbidden) == VA_STATUS_ERROR_INVALID_PARAMETER);
    const uint8_t two_data[] = { 0x61, 0x81, 0x61, 0x82 };
    VASliceParameterBufferH264 duplicate[2] = {
        { .slice_data_size = 2, .slice_type = 1, .first_mb_in_slice = 0 },
        { .slice_data_offset = 2, .slice_data_size = 2, .slice_type = 1, .first_mb_in_slice = 0 },
    };
    CHECK(try_slice(drv, nv12, duplicate, 2, two_data, sizeof two_data) == VA_STATUS_ERROR_INVALID_PARAMETER);
    duplicate[1].first_mb_in_slice = 4;
    CHECK(try_slice(drv, nv12, duplicate, 2, two_data, sizeof two_data) == VA_STATUS_ERROR_INVALID_PARAMETER);
    duplicate[1].first_mb_in_slice = 1;
    CHECK(try_slice(drv, nv12, duplicate, 2, two_data, sizeof two_data) == VA_STATUS_SUCCESS);
}

int32_t main(void)
{
    check_workspace();
    check_state_finalize();
    static const uint32_t formats[] = {
        DRM_FORMAT_NV12, DRM_FORMAT_P010, DRM_FORMAT_NV16, DRM_FORMAT_P210,
    };
    rm_device dev = {0};
    for (size_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
        dev.profile.surface_formats |= nv_format_bit(formats[i]);
    }
    nv_driver drv = { .rm = &dev };
    drv.profiles.hardware.codecs[NV_DECODE_CODEC_H264] = (nv_decode_codec_caps){
        .supported = true, .max_width = 4096, .max_height = 4096,
        .max_surface_width = 4096, .max_surface_height = 4096,
        .max_bit_depth = 10,
        .chroma = NV_DECODE_CHROMA_420 | NV_DECODE_CHROMA_422,
    };
    drv.profiles.frontend[NV_DECODE_CODEC_H264] = &nv_va_h264_ops;
    drv.profiles.backend[NV_DECODE_CODEC_H264] = &nv_h264_nvdec_ops;
    CHECK(nv_h264_new_nvdec_ops.codec == NV_DECODE_CODEC_H264);
    check_attributes(&drv);
    VASurfaceID ids[3], p010, nv16, p210;
    CHECK(!nv_va_surface_pool_init(&drv.surfaces, &drv));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV420,
                                     448, 288, nullptr, 0, 3, ids));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV420_10,
                                     448, 288, nullptr, 0, 1, &p010));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV422,
                                     448, 288, nullptr, 0, 1, &nv16));
    CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv,
                                     VA_RT_FORMAT_YUV422_10,
                                     448, 288, nullptr, 0, 1, &p210));
    check_fields(&drv, ids[2]);
    check_high10(&drv, p010);
    check_high422_setup();
    check_high422(&drv, nv16, p210);
    check_dpb_stress();
    check_long_term_lists();
    check_config_boundaries(&drv, ids[0], p010, nv16, p210);
    check_syntax_rejections(&drv, ids[0], ids[1]);
    check_slice_rejections(&drv, ids[0]);
    check_large_slices(&drv, ids[0]);
    nv_va_context ctx = { .config.desc.profile = VAProfileH264High, .config.desc.bit_depth = 8,
                          .config.desc.chroma = NV_DECODE_CHROMA_420, .config.desc.rt_formats = VA_RT_FORMAT_YUV420,
                          .drv = &drv, .codec = &nv_va_h264_ops, .width = 400, .height = 272 };
    ctx.picture = calloc(1, ctx.codec->picture_size);
    CHECK(ctx.picture);
    ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[2]);
    CHECK(ctx.picture->target && !ctx.codec->begin(&ctx));
    VAPictureParameterBufferH264 params = {
        .picture_width_in_mbs_minus1 = 24, .picture_height_in_mbs_minus1 = 16,
        .seq_fields.bits = { .chroma_format_idc = 1, .frame_mbs_only_flag = 1 },
        .pic_fields.bits = { .entropy_coding_mode_flag = 1, .transform_8x8_mode_flag = 1 },
        .CurrPic = { .picture_id = ids[2], .TopFieldOrderCnt = 2, .BottomFieldOrderCnt = 2 },
        .num_ref_frames = 2, .bit_depth_luma_minus8 = 2, .bit_depth_chroma_minus8 = 2,
    };
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_INVALID_PARAMETER);
    params.bit_depth_luma_minus8 = 0;
    params.bit_depth_chroma_minus8 = 0;
    params.seq_fields.bits.frame_mbs_only_flag = 0;
    CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1)
          == VA_STATUS_ERROR_INVALID_PARAMETER); /* odd interlaced MB height */
    params.seq_fields.bits.frame_mbs_only_flag = 1;
    for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
        params.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    params.ReferenceFrames[2] = (VAPictureH264){
        .picture_id = ids[1], .flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE,
        .frame_idx = 1, .TopFieldOrderCnt = 4, .BottomFieldOrderCnt = 4,
    };
    params.ReferenceFrames[7] = (VAPictureH264){
        .picture_id = ids[0], .flags = VA_PICTURE_H264_LONG_TERM_REFERENCE,
    };
    VAIQMatrixBufferH264 iq = {0};
    iq.ScalingList4x4[2][9] = 15;
    iq.ScalingList8x8[1][15] = 17;
    CHECK(!send_buffer(&ctx, VAIQMatrixBufferType, &iq, sizeof iq, 1));
    CHECK(!send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1));
    nv_picture_h264 *pic = (nv_picture_h264 *)ctx.picture;
    CHECK(pic->base.coded.width == 400 && pic->base.coded.height == 272);
    CHECK(pic->base.refs[0] && pic->base.refs[1] && !pic->base.refs[2]);
    CHECK(pic->setup.dpb[0].FieldOrderCnt[0] == 4 && pic->setup.dpb[1].is_long_term);
    CHECK(pic->setup.WeightScale[2][2][1] == 15 && pic->setup.WeightScale8x8[1][1][7] == 17);
    uint8_t data[] = { 0xff, 0x01, 0x81, 0, 0, 0, 1, 0x01, 0x82 };
    VASliceParameterBufferH264 slices[] = {
        { .slice_data_offset = 1, .slice_data_size = 2, .slice_type = 1, .first_mb_in_slice = 0 },
        { .slice_data_offset = 3, .slice_data_size = 6, .slice_type = 1, .first_mb_in_slice = 1 },
    };
    CHECK(!send_buffer(&ctx, VASliceParameterBufferType, slices, sizeof *slices, 2));
    CHECK(ctx.codec->finish(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(!send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1));
    CHECK(!ctx.codec->finish(&ctx));
    const uint8_t expected[10 + 16] = { 0, 0, 1, 1, 0x81, 0, 0, 1, 1, 0x82 };
    nv_bitstream *stream = &ctx.picture->stream;
    CHECK(pic->setup.stream_len == sizeof expected && pic->setup.slice_count == 2);
    CHECK(stream->offsets[0] == 0 && stream->offsets[1] == 5 && stream->offsets[2] == 10);
    CHECK(!memcmp(stream->data, expected, sizeof expected));
    ctx.codec->release(&ctx, false);
    surface_unref(ctx.picture->refs[0]);
    surface_unref(ctx.picture->refs[1]);
    surface_unref(ctx.picture->target);
    free(stream->data);
    free(stream->offsets);
    free(ctx.picture);
    nv_va_surface_pool_fini(&drv.surfaces);
    return 0;
}
