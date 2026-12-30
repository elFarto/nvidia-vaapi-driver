#ifndef NV_MSVLD_H264_H
#define NV_MSVLD_H264_H

#include <stddef.h>
#include <stdint.h>
#include <classes/video/nvdec_drv.h>

/* R470 GK104 H.264. MSVLD takes separate 32-bit syntax fields, while
 * MSPDEC shares the packed flags, DPB and scaling lists with NVDEC. */
struct h264_bsp {
    uint32_t chroma_format_idc, log2_max_frame_num_minus4, pic_order_cnt_type;
    uint32_t log2_max_pic_order_cnt_lsb_minus4, delta_pic_order_always_zero_flag;
    uint32_t frame_mbs_only_flag, direct_8x8_inference_flag, width_mb, height_mb;
    uint32_t entropy_coding_mode_flag, pic_order_present_flag, reserved[3];
    uint32_t num_ref_idx_l0_active_minus1, num_ref_idx_l1_active_minus1;
    uint32_t weighted_pred_flag, weighted_bipred_idc;
    int32_t pic_init_qp_minus26;
    uint32_t deblocking_filter_control_present_flag, redundant_pic_cnt_present_flag;
    uint32_t transform_8x8_mode_flag, mbaff;
    uint8_t field_pic_flag, bottom_field_flag;
};

enum {
    /* R470 libnvcuvid 0x1fdf0: MSVLD method 0x408 counts bytes. */
    H264_INTER_BYTES_PER_SLICE = 512,
    VP_FLAGS = offsetof(nvdec_h264_pic_s, HistBufferSize) + sizeof(uint32_t),
    VP_END = offsetof(nvdec_h264_pic_s, num_inter_view_refs_lX),
};

struct h264_vp {
    uint16_t width_mb, height_mb;
    uint32_t y_pitch, uv_pitch, y_top, y_bottom, y_frame, uv_top, uv_bottom, uv_frame;
    uint32_t coloc_stride, bucket_size, ring_size;
    uint8_t packed[VP_END - VP_FLAGS];
};

_Static_assert(offsetof(struct h264_bsp, pic_init_qp_minus26) == 0x48, "MSVLD PPS");
_Static_assert(offsetof(nvdec_h264_pic_s, dpb) - VP_FLAGS == 0x10 &&
               sizeof(struct h264_vp) == 0x220, "MSPDEC H.264 flags and DPB");

/* R470 0x1db50. The H.264 ring has a fixed overhead
 * in addition to 948 bytes per macroblock, with equally sized fields. */
static inline uint32_t msvld_h264_ring_bytes(uint32_t width_mb, uint32_t height_mb)
{
    uint32_t macroblocks = width_mb * ((height_mb + 1) & ~1u);
    return (948 * macroblocks + 0x21800 + 255) & ~255u;
}

static inline struct h264_bsp msvld_h264_header(const nvdec_h264_pic_s *p)
{
    return (struct h264_bsp){
        .chroma_format_idc = p->chroma_format_idc,
        .log2_max_frame_num_minus4 = p->log2_max_frame_num_minus4,
        .pic_order_cnt_type = p->pic_order_cnt_type,
        .log2_max_pic_order_cnt_lsb_minus4 = p->log2_max_pic_order_cnt_lsb_minus4,
        .delta_pic_order_always_zero_flag = p->delta_pic_order_always_zero_flag,
        .frame_mbs_only_flag = p->frame_mbs_only_flag,
        .direct_8x8_inference_flag = p->direct_8x8_inference_flag,
        .width_mb = p->PicWidthInMbs, .height_mb = p->FrameHeightInMbs,
        .entropy_coding_mode_flag = p->entropy_coding_mode_flag,
        .pic_order_present_flag = p->pic_order_present_flag,
        .num_ref_idx_l0_active_minus1 = p->num_ref_idx_l0_active_minus1,
        .num_ref_idx_l1_active_minus1 = p->num_ref_idx_l1_active_minus1,
        .weighted_pred_flag = p->weighted_pred_flag, .weighted_bipred_idc = p->weighted_bipred_idc,
        .pic_init_qp_minus26 = p->pic_init_qp_minus26,
        .deblocking_filter_control_present_flag = p->deblocking_filter_control_present_flag,
        .redundant_pic_cnt_present_flag = p->redundant_pic_cnt_present_flag,
        .transform_8x8_mode_flag = p->transform_8x8_mode_flag, .mbaff = p->MbaffFrameFlag,
        .field_pic_flag = p->field_pic_flag, .bottom_field_flag = p->bottom_field_flag,
    };
}

#endif
