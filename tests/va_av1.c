#include <drm_fourcc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "av1_cdf.h"
#include "decode/av1.h"
#include "driver.h"
#include "nvdec/av1_nvdec.h"
#include "video/av1.h"

#define CHECK(cond)                                                        \
   do {                                                                    \
      if (!(cond)) {                                                       \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
         exit(EXIT_FAILURE);                                               \
      }                                                                    \
   } while (0)

static VAStatus send_buffer(nv_va_context* ctx, VABufferType type, const void* data, uint32_t size, uint32_t count) {
   nv_va_buffer buffer = {.type = type, .data = (void*)data, .size = size, .count = count};
   return ctx->codec->process_buffer(ctx, &buffer);
}

static void destroy_picture(nv_va_context* ctx) {
   if (!ctx->picture) {
      return;
   }
   ctx->codec->release(ctx, false);
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      surface_unref(ctx->picture->refs[i]);
   }
   surface_unref(ctx->picture->display_target);
   surface_unref(ctx->picture->target);
   free(ctx->picture->stream.data);
   free(ctx->picture->stream.offsets);
   free(ctx->picture);
   ctx->picture = nullptr;
}

static nv_va_context make_context(nv_driver* drv, VASurfaceID target, uint32_t width, uint32_t height) {
   nv_va_context ctx = {
       .config.desc.profile = VAProfileAV1Profile0,
       .config.desc.codec = NV_DECODE_CODEC_AV1,
       .drv = drv,
       .codec = &nv_va_av1_ops,
       .width = 640,
       .height = 448,
   };
   (void)width;
   (void)height;
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target);
   CHECK(ctx.picture->target);
   return ctx;
}

static VADecPictureParameterBufferAV1 key_params(VASurfaceID target, uint32_t width, uint32_t height, uint32_t depth) {
   VADecPictureParameterBufferAV1 p = {0};
   p.profile = 0;
   p.order_hint_bits_minus_1 = 6;
   p.bit_depth_idx = depth == 10 ? 1 : 0;
   p.frame_width_minus1 = (uint16_t)(width - 1);
   p.frame_height_minus1 = (uint16_t)(height - 1);
   p.current_frame = target;
   p.current_display_picture = target;
   p.primary_ref_frame = 7;
   p.tile_cols = 1;
   p.tile_rows = 1;
   p.interp_filter = 0;
   p.superres_scale_denominator = 8;
   p.base_qindex = 96;
   p.seq_info_fields.fields.subsampling_x = 1;
   p.seq_info_fields.fields.subsampling_y = 1;
   p.seq_info_fields.fields.enable_order_hint = 1;
   p.seq_info_fields.fields.enable_cdef = 1;
   p.seq_info_fields.fields.enable_filter_intra = 1;
   p.seq_info_fields.fields.film_grain_params_present = 1;
   p.seg_info.segment_info_fields.bits.enabled = 0;
   p.pic_info_fields.bits.frame_type = 0;
   p.pic_info_fields.bits.show_frame = 1;
   p.pic_info_fields.bits.uniform_tile_spacing_flag = 1;
   p.mode_control_fields.bits.tx_mode = 2;
   p.loop_restoration_fields.bits.yframe_restoration_type = 3;
   p.loop_restoration_fields.bits.cbframe_restoration_type = 1;
   p.loop_restoration_fields.bits.crframe_restoration_type = 0;
   p.loop_restoration_fields.bits.lr_unit_shift = 1;
   p.loop_restoration_fields.bits.lr_uv_shift = 1;
   for (uint32_t i = 0; i < 8; ++i) {
      p.ref_frame_map[i] = VA_INVALID_SURFACE;
   }
   return p;
}

static uint32_t send_key_tile(nv_va_context* ctx, const uint8_t* tile, uint32_t size) {
   VASliceParameterBufferAV1 slice = {
       .slice_data_size = size,
       .slice_data_offset = 0,
       .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
       .tile_row = 0,
       .tile_column = 0,
   };
   CHECK(send_buffer(ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(ctx, VASliceDataBufferType, tile, size, 1) == VA_STATUS_SUCCESS);
   return size;
}

static void check_attributes(nv_driver* drv) {
   VASurfaceAttrib attrs[8];
   uint32_t count = 8;
   CHECK(nv_va_av1_ops.surface_attributes(&drv->profiles.hardware.codecs[NV_DECODE_CODEC_AV1], attrs, &count) == VA_STATUS_SUCCESS);
   CHECK(count == 2);
   bool nv12 = false, p010 = false;
   for (uint32_t i = 0; i < count; ++i) {
      if (attrs[i].type == VASurfaceAttribPixelFormat) {
         uint32_t fourcc = (uint32_t)attrs[i].value.value.i;
         nv12 |= fourcc == VA_FOURCC_NV12;
         p010 |= fourcc == VA_FOURCC_P010;
      }
   }
   CHECK(nv12 && p010);
   nv_decode_codec_caps low = drv->profiles.hardware.codecs[NV_DECODE_CODEC_AV1];
   low.max_bit_depth = 8;
   count = 8;
   CHECK(nv_va_av1_ops.surface_attributes(&low, attrs, &count) == VA_STATUS_SUCCESS);
   CHECK(count == 1);
}

static void check_keyframe(nv_driver* drv, VASurfaceID target, VASurfaceID p010) {
   nv_va_context ctx = make_context(drv, target, 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VADecPictureParameterBufferAV1 p = key_params(target, 640, 360, 8);
   p.loop_filter_info_fields.bits.mode_ref_delta_enabled = 1;
   p.loop_filter_info_fields.bits.sharpness_level = 2;
   p.ref_deltas[0] = 1;
   p.ref_deltas[1] = -2;
   p.mode_deltas[0] = -1;
   p.cdef_bits = 1;
   p.cdef_damping_minus_3 = 1;
   p.cdef_y_strengths[1] = (11 << 2) | 3;
   p.cdef_uv_strengths[1] = (7 << 2) | 1;
   p.qmatrix_fields.bits.using_qmatrix = 1;
   p.qmatrix_fields.bits.qm_y = 4;
   p.qmatrix_fields.bits.qm_u = 5;
   p.qmatrix_fields.bits.qm_v = 6;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   const uint8_t tile[] = {0x12, 0x34};
   send_key_tile(&ctx, tile, sizeof tile);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   nv_picture_av1* hw = (nv_picture_av1*)ctx.picture;
   const nvdec_av1_pic_s* d = &hw->setup;
   CHECK(ctx.picture->coded.width == 640 && ctx.picture->coded.height == 360);
   CHECK(hw->bit_depth == 8 && hw->frame_is_intra && hw->enable_order_hint && hw->order_hint_bits == 7);
   CHECK(hw->primary_ref_frame == -1 && hw->tile_count == 1);
   CHECK(d->bit_depth == 8 && d->frame_type == 0 && d->show_frame == 1);
   CHECK(d->enable_cdef == 1 && d->cdef_bits == 1 && d->cdef_damping_minus_3 == 1);
   CHECK(d->cdef_y_pri_strength == (11u << 4) && d->cdef_uv_pri_strength == (7u << 4));
   CHECK(d->cdef_y_sec_strength == (3u << 2) && d->cdef_uv_sec_strength == (1u << 2));
   CHECK(d->lf_sharpness_level == 2 && d->lf_ref_deltas[0] == 1 && d->lf_ref_deltas[1] == -2 && d->lf_mode_deltas[0] == -1);
   CHECK(d->qm_y == 4 && d->qm_u == 5 && d->qm_v == 6 && d->base_qindex == 96);
   CHECK(d->frame_tx_mode == 4);
   CHECK(d->lr_type == ((3u << 0) | (1u << 2)));
   CHECK((d->lr_unit_size & 0x3) == 2 && ((d->lr_unit_size >> 2) & 0x3) == 1 && ((d->lr_unit_size >> 4) & 0x3) == 3);
   CHECK(d->tileformat == 1 && d->current_frame.width == 640 && d->current_frame.height == 360);
   CHECK(!d->superres_is_scaled && d->scale_denom_minus9 == 0 && d->superres_upscaled_width == 640);
   CHECK(d->superres_luma_step == 14 && d->superres_chroma_step == 14);
   CHECK(d->stream_len == 16);
   CHECK(ctx.picture->stream.size == 2 && !memcmp(ctx.picture->stream.data, tile, sizeof tile));
   CHECK(hw->tile_width_sb[0] == 10 && hw->tile_height_sb[0] == 6 && hw->tile_end[0] == 2);
   CHECK(hw->global_model[0][2] == (1u << 16) && hw->global_model[0][5] == (1u << 16));
   destroy_picture(&ctx);

   /* 10-bit surface and bit depth. */
   ctx = make_context(drv, p010, 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   p = key_params(p010, 640, 360, 10);
   p.base_qindex = 220;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   send_key_tile(&ctx, tile, sizeof tile);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   hw = (nv_picture_av1*)ctx.picture;
   CHECK(hw->bit_depth == 10 && hw->setup.bit_depth == 10 && hw->setup.base_qindex == 220);
   destroy_picture(&ctx);
}

static void check_superres(nv_driver* drv, VASurfaceID* ids) {
   nv_va_context ctx = make_context(drv, ids[3], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VADecPictureParameterBufferAV1 p = key_params(ids[3], 640, 360, 8);
   p.pic_info_fields.bits.use_superres = 1;
   p.superres_scale_denominator = 13;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   const uint8_t tile[] = {0x12, 0x34};
   send_key_tile(&ctx, tile, sizeof tile);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   nv_picture_av1* hw = (nv_picture_av1*)ctx.picture;
   const nvdec_av1_pic_s* d = &hw->setup;
   CHECK(ctx.picture->coded.width == 640 && ctx.picture->coded.height == 360);
   CHECK(hw->coded_width == 394);
   CHECK(d->superres_is_scaled == 1 && d->scale_denom_minus9 == 4 && d->superres_upscaled_width == 640);
   CHECK(d->superres_luma_step == 10086 && d->superres_init_luma_subpel_x == 13492);
   CHECK(d->superres_chroma_step == 10086 && d->superres_init_chroma_subpel_x == 13428);
   CHECK(d->current_frame.width == 394 && d->current_frame.height == 360);
   CHECK(hw->tile_width_sb[0] == 7 && hw->tile_height_sb[0] == 6 && hw->tile_end[0] == 2);
   destroy_picture(&ctx);

   /* A scaled inter picture keeps coded tile geometry while the output
    * surface remains at the upscaled size. */
   ctx = make_context(drv, ids[4], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   p = key_params(ids[4], 640, 360, 8);
   p.pic_info_fields.bits.frame_type = 1;
   p.pic_info_fields.bits.use_superres = 1;
   p.superres_scale_denominator = 13;
   p.primary_ref_frame = 4;
   p.order_hint = 5;
   for (uint32_t i = 0; i < 8; ++i) {
      p.ref_frame_map[i] = i < 4 ? ids[i] : VA_INVALID_SURFACE;
   }
   for (uint32_t i = 0; i < 7; ++i) {
      p.ref_frame_idx[i] = i < 4 ? (uint8_t)i : 3;
   }
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   hw = (nv_picture_av1*)ctx.picture;
   CHECK(hw->setup.current_frame.width == 394);
   destroy_picture(&ctx);
}

static void set_grain(VADecPictureParameterBufferAV1* p) {
   VAFilmGrainStructAV1* g = &p->film_grain_info;
   typeof(g->film_grain_info_fields.bits)* fg = &g->film_grain_info_fields.bits;
   fg->apply_grain = 1;
   fg->overlap_flag = 1;
   fg->clip_to_restricted_range = 1;
   fg->chroma_scaling_from_luma = 0;
   fg->grain_scaling_minus_8 = 2;
   fg->ar_coeff_lag = 1;
   fg->ar_coeff_shift_minus_6 = 2;
   fg->grain_scale_shift = 1;
   g->grain_seed = 0x1234;
   g->num_y_points = 2;
   g->point_y_value[0] = 16;
   g->point_y_scaling[0] = 40;
   g->point_y_value[1] = 240;
   g->point_y_scaling[1] = 200;
   g->num_cb_points = 1;
   g->point_cb_value[0] = 128;
   g->point_cb_scaling[0] = 100;
   g->num_cr_points = 1;
   g->point_cr_value[0] = 128;
   g->point_cr_scaling[0] = 150;
   g->ar_coeffs_y[0] = -10;
   g->ar_coeffs_y[1] = 20;
   g->ar_coeffs_y[2] = -5;
   g->ar_coeffs_y[3] = 7;
   g->ar_coeffs_cb[0] = 12;
   g->ar_coeffs_cb[4] = -3;
   g->ar_coeffs_cr[0] = -8;
   g->ar_coeffs_cr[4] = 9;
   g->cb_mult = 160;
   g->cb_luma_mult = 140;
   g->cb_offset = 260;
   g->cr_mult = 150;
   g->cr_luma_mult = 120;
   g->cr_offset = 250;
}

static void check_grain(nv_driver* drv, VASurfaceID* ids) {
   /* Two targets: current_frame stays grain-free for prediction, while
    * current_display_picture receives the grained output. */
   nv_va_context ctx = make_context(drv, ids[3], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VADecPictureParameterBufferAV1 p = key_params(ids[3], 640, 360, 8);
   p.current_display_picture = ids[4];
   set_grain(&p);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.picture->display_target != nullptr && ctx.picture->display_target != ctx.picture->target);
   nv_picture_av1* hw = (nv_picture_av1*)ctx.picture;
   const nvdec_av1_pic_s* d = &hw->setup;
   CHECK(d->enable_fgs == 1);
   CHECK(d->fgs_cfg.apply_grain && d->fgs_cfg.overlap_flag && d->fgs_cfg.clip_to_restricted_range);
   CHECK(!d->fgs_cfg.chroma_scaling_from_luma);
   CHECK(d->fgs_cfg.num_y_points_b && d->fgs_cfg.num_cb_points_b && d->fgs_cfg.num_cr_points_b);
   CHECK(d->fgs_cfg.scaling_shift == 10 && d->fgs_cfg.sw_random_seed == 0x1234);
   CHECK(d->fgs_cfg.cb_mult == 32 && d->fgs_cfg.cb_luma_mult == 12 && d->fgs_cfg.cb_offset == 4);
   CHECK(d->fgs_cfg.cr_mult == 22 && d->fgs_cfg.cr_luma_mult == -8 && d->fgs_cfg.cr_offset == -6);
   CHECK(hw->grain_memory.scaling_lut_y[0] == 40 && hw->grain_memory.scaling_lut_y[16] == 40);
   CHECK(hw->grain_memory.scaling_lut_y[240] == 200 && hw->grain_memory.scaling_lut_y[255] == 200);
   CHECK(hw->grain_memory.scaling_lut_cb[0] == 100 && hw->grain_memory.scaling_lut_cr[0] == 150);
   bool luma_grain = false, cb_grain = false, cr_grain = false;
   for (uint32_t i = 0; i < sizeof hw->grain_memory.cropped_luma_grain_block / sizeof hw->grain_memory.cropped_luma_grain_block[0]; ++i) {
      luma_grain |= hw->grain_memory.cropped_luma_grain_block[i] != 0;
   }
   for (uint32_t i = 0; i < sizeof hw->grain_memory.cropped_cb_grain_block / sizeof hw->grain_memory.cropped_cb_grain_block[0]; ++i) {
      cb_grain |= hw->grain_memory.cropped_cb_grain_block[i] != 0;
      cr_grain |= hw->grain_memory.cropped_cr_grain_block[i] != 0;
   }
   CHECK(luma_grain && cb_grain && cr_grain);
   const uint8_t tile[] = {0x12, 0x34};
   send_key_tile(&ctx, tile, sizeof tile);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   destroy_picture(&ctx);

   /* A single target keeps the clean reconstruction private in the planner
    * and uses the same client surface for the grained image. */
   ctx = make_context(drv, ids[3], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   p = key_params(ids[3], 640, 360, 8);
   set_grain(&p);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.picture->display_target == nullptr);
   hw = (nv_picture_av1*)ctx.picture;
   CHECK(hw->setup.enable_fgs == 1);
   send_key_tile(&ctx, tile, sizeof tile);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   destroy_picture(&ctx);
}

static void check_padding_and_tiles(nv_driver* drv, VASurfaceID target) {
   nv_va_context ctx = make_context(drv, target, 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VADecPictureParameterBufferAV1 p = key_params(target, 640, 360, 8);
   p.tile_cols = 2;
   p.tile_rows = 2;
   p.pic_info_fields.bits.uniform_tile_spacing_flag = 1;
   p.context_update_tile_id = 3;
   p.seq_info_fields.fields.use_128x128_superblock = 0;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);

   /* Submit tile data before its parameters, and split rows into tile groups. */
   uint8_t data[13];
   for (uint32_t i = 0; i < sizeof data; ++i) {
      data[i] = (uint8_t)(0xa0 + i);
   }
   VASliceParameterBufferAV1 group0[2] = {
       {.slice_data_size = 3, .slice_data_offset = 0, .slice_data_flag = VA_SLICE_DATA_FLAG_ALL, .tile_row = 0, .tile_column = 0},
       {.slice_data_size = 4, .slice_data_offset = 3, .slice_data_flag = VA_SLICE_DATA_FLAG_ALL, .tile_row = 0, .tile_column = 1},
   };
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, 7, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, group0, sizeof group0[0], 2) == VA_STATUS_SUCCESS);
   VASliceParameterBufferAV1 group1[2] = {
       {.slice_data_size = 2, .slice_data_offset = 0, .slice_data_flag = VA_SLICE_DATA_FLAG_ALL, .tile_row = 1, .tile_column = 0},
       {.slice_data_size = 4, .slice_data_offset = 2, .slice_data_flag = VA_SLICE_DATA_FLAG_ALL, .tile_row = 1, .tile_column = 1},
   };
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, group1, sizeof group1[0], 2) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data + 7, 6, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   nv_picture_av1* hw = (nv_picture_av1*)ctx.picture;
   CHECK(hw->tile_count == 4 && hw->setup.tile_cols == 2 && hw->setup.tile_rows == 2);
   CHECK(hw->tile_width_sb[0] == 5 && hw->tile_width_sb[1] == 5 && hw->tile_height_sb[0] == 3 && hw->tile_height_sb[2] == 3);
   CHECK(hw->tile_end[0] == 3 && hw->tile_end[1] == 7 && hw->tile_end[2] == 9 && hw->tile_end[3] == 13);
   const uint8_t expected[] = {0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac};
   CHECK(ctx.picture->stream.size == sizeof expected && !memcmp(ctx.picture->stream.data, expected, sizeof expected));
   CHECK(hw->setup.stream_len == 16);
   destroy_picture(&ctx);

   /* Non-uniform tile widths are read from the parameter array. */
   ctx = make_context(drv, target, 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   p = key_params(target, 640, 360, 8);
   p.tile_cols = 2;
   p.tile_rows = 1;
   p.pic_info_fields.bits.uniform_tile_spacing_flag = 0;
   p.width_in_sbs_minus_1[0] = 3;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   VASliceParameterBufferAV1 both[2] = {
       {.slice_data_size = 1, .slice_data_offset = 0, .slice_data_flag = VA_SLICE_DATA_FLAG_ALL, .tile_row = 0, .tile_column = 0},
       {.slice_data_size = 1, .slice_data_offset = 1, .slice_data_flag = VA_SLICE_DATA_FLAG_ALL, .tile_row = 0, .tile_column = 1},
   };
   const uint8_t two[] = {0x55, 0x66};
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, both, sizeof both[0], 2) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, two, sizeof two, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   hw = (nv_picture_av1*)ctx.picture;
   CHECK(hw->tile_width_sb[0] == 4 && hw->tile_width_sb[1] == 6);
   destroy_picture(&ctx);
}

static void check_segmentation(nv_driver* drv, VASurfaceID target) {
   nv_va_context ctx = make_context(drv, target, 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VADecPictureParameterBufferAV1 p = key_params(target, 640, 360, 8);
   p.base_qindex = 0;
   p.seg_info.segment_info_fields.bits.enabled = 1;
   p.seg_info.segment_info_fields.bits.update_map = 1;
   p.seg_info.segment_info_fields.bits.temporal_update = 1;
   p.seg_info.segment_info_fields.bits.update_data = 1;
   p.seg_info.feature_mask[2] |= 1u << 0; /* ALT_Q */
   p.seg_info.feature_data[2][0] = -12;
   p.seg_info.feature_mask[5] |= 1u << 6; /* SKIP */
   p.seg_info.feature_mask[5] |= 1u << 0;
   p.seg_info.feature_data[5][0] = 10;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   const uint8_t tile = 0x80;
   send_key_tile(&ctx, &tile, 1);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   nv_picture_av1* hw = (nv_picture_av1*)ctx.picture;
   const nvdec_av1_pic_s* d = &hw->setup;
   CHECK(d->segment_enabled && d->segment_update_map && d->segment_temporal_update);
   CHECK(d->last_active_segid == 5 && d->segid_preskip == 1);
   CHECK((d->segment_quant_sign & (1u << 2)) != 0 && d->segment_feature_data[2][0] == 12);
   CHECK(d->segment_feature_data[5][0] == 10);
   CHECK(d->coded_lossless == 0);
   destroy_picture(&ctx);
}

static void check_inter(nv_driver* drv, VASurfaceID* ids) {
   nv_va_context ctx = make_context(drv, ids[4], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VADecPictureParameterBufferAV1 p = key_params(ids[4], 640, 360, 8);
   p.pic_info_fields.bits.frame_type = 1;
   p.pic_info_fields.bits.show_frame = 0;
   p.primary_ref_frame = 4;
   p.order_hint = 5;
   p.pic_info_fields.bits.use_ref_frame_mvs = 1;
   p.seq_info_fields.fields.enable_order_hint = 1;
   p.mode_control_fields.bits.reference_select = 1;
   p.mode_control_fields.bits.skip_mode_present = 0;
   for (uint32_t i = 0; i < 8; ++i) {
      p.ref_frame_map[i] = i < 4 ? ids[i] : VA_INVALID_SURFACE;
   }
   const uint8_t active[7] = {0, 0, 1, 1, 2, 2, 3};
   memcpy(p.ref_frame_idx, active, sizeof active);
   p.wm[0].wmtype = VAAV1TransformationTranslation;
   p.wm[0].wmmat[0] = 123;
   p.wm[0].wmmat[2] = 1 << 16;
   p.wm[0].wmmat[5] = 1 << 16;
   /* Reduced shear coefficients match the CUVID descriptor for a rotzoom model. */
   p.wm[1].wmtype = VAAV1TransformationRotzoom;
   p.wm[1].wmmat[0] = 403456;
   p.wm[1].wmmat[1] = -125952;
   p.wm[1].wmmat[2] = 65324;
   p.wm[1].wmmat[3] = -46;
   p.wm[1].wmmat[4] = 46;
   p.wm[1].wmmat[5] = 65324;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   nv_picture_av1* hw = (nv_picture_av1*)ctx.picture;
   for (uint32_t i = 0; i < 4; ++i) {
      CHECK(ctx.picture->refs[i] != nullptr);
   }
   CHECK(ctx.picture->refs[4] == nullptr);
   CHECK(hw->primary_ref_frame == 4 && hw->order_hint == 5 && hw->order_hint_bits == 7);
   CHECK(memcmp(hw->ref_frame_idx, active, sizeof active) == 0);
   CHECK(hw->setup.ref_frame[0].wmtype == VAAV1TransformationTranslation);
   CHECK(hw->global_model[0][0] == 123 && hw->global_model[0][2] == (1u << 16));
   CHECK(hw->setup.ref_frame[1].wmtype == VAAV1TransformationRotzoom);
   CHECK(hw->global_model[1][2] == 65324 && hw->global_model[1][3] == (uint32_t)-46);
   CHECK(hw->global_model[1][6] == 0xffc0ff40u && hw->global_model[1][7] == 0xff400040u);
   destroy_picture(&ctx);

   /* Missing active reference. */
   ctx = make_context(drv, ids[3], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   p = key_params(ids[3], 640, 360, 8);
   p.pic_info_fields.bits.frame_type = 1;
   p.ref_frame_idx[0] = 0;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   destroy_picture(&ctx);
}

static void check_scaled_reference(nv_driver* drv, VASurfaceID target, VASurfaceID small) {
   nv_va_context ctx = make_context(drv, target, 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VADecPictureParameterBufferAV1 p = key_params(target, 640, 360, 8);
   p.pic_info_fields.bits.frame_type = 1;
   p.primary_ref_frame = 4;
   p.ref_frame_map[0] = small;
   for (uint32_t i = 0; i < 7; ++i) {
      p.ref_frame_idx[i] = 0;
   }
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.picture->refs[0] != nullptr);
   destroy_picture(&ctx);
}

static void check_rejections(nv_driver* drv, VASurfaceID* ids, VASurfaceID p010) {
   nv_va_context ctx = make_context(drv, ids[3], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VADecPictureParameterBufferAV1 p = key_params(ids[3], 640, 360, 8);
   VADecPictureParameterBufferAV1 bad = p;
   bad.profile = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   bad = p;
   bad.bit_depth_idx = 2;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   bad = p;
   bad.pic_info_fields.bits.use_superres = 1;
   bad.superres_scale_denominator = 8;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = p;
   bad.pic_info_fields.bits.use_superres = 1;
   bad.superres_scale_denominator = 17;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = p;
   bad.superres_scale_denominator = 9;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = p;
   bad.film_grain_info.film_grain_info_fields.bits.apply_grain = 1;
   bad.film_grain_info.num_y_points = 15;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = p;
   bad.film_grain_info.film_grain_info_fields.bits.apply_grain = 1;
   bad.film_grain_info.num_y_points = 2;
   bad.film_grain_info.point_y_value[0] = 64;
   bad.film_grain_info.point_y_value[1] = 64;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = p;
   bad.film_grain_info.film_grain_info_fields.bits.apply_grain = 1;
   bad.current_display_picture = VA_INVALID_SURFACE;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   bad = p;
   bad.pic_info_fields.bits.large_scale_tile = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   bad = p;
   bad.seq_info_fields.fields.mono_chrome = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   bad = p;
   bad.bit_depth_idx = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   bad = p;
   bad.frame_width_minus1 = 640;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = p;
   bad.pic_info_fields.bits.frame_type = 2;
   bad.primary_ref_frame = 0;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   destroy_picture(&ctx);

   /* Missing tile data or fragments are rejected. */
   ctx = make_context(drv, ids[3], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   p = key_params(ids[3], 640, 360, 8);
   p.tile_cols = 2;
   p.tile_rows = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   VASliceParameterBufferAV1 split = {
       .slice_data_size = 1, .slice_data_offset = 0, .tile_row = 0, .tile_column = 0,
       .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
   };
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &split, sizeof split, 1) == VA_STATUS_SUCCESS);
   const uint8_t one = 0x80;
   CHECK(send_buffer(&ctx, VASliceDataBufferType, &one, 1, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
   destroy_picture(&ctx);

   ctx = make_context(drv, ids[3], 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   p = key_params(ids[3], 640, 360, 8);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_SUCCESS);
   split.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &split, sizeof split, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, &one, 1, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   destroy_picture(&ctx);

   ctx = make_context(drv, p010, 640, 360);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   p = key_params(p010, 640, 360, 10);
   p.bit_depth_idx = 0;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &p, sizeof p, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   destroy_picture(&ctx);
}

int32_t main(void) {
   static const uint32_t formats[] = {DRM_FORMAT_NV12, DRM_FORMAT_P010};
   rm_device dev = {0};
   for (size_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
       dev.profile.surface_formats |= nv_format_bit(formats[i]);
   }
   dev.profile.max_surface_width = 4096;
   dev.profile.max_surface_height = 4096;
   nv_driver drv = {.rm = &dev};
   drv.profiles.hardware.codecs[NV_DECODE_CODEC_AV1] = (nv_decode_codec_caps){
       .supported = true,
       .max_width = 8192,
       .max_height = 8192,
       .max_surface_width = 8192,
       .max_surface_height = 8192,
       .max_bit_depth = 10,
       .chroma = NV_DECODE_CHROMA_420,
   };
   drv.profiles.frontend[NV_DECODE_CODEC_AV1] = &nv_va_av1_ops;
   drv.profiles.backend[NV_DECODE_CODEC_AV1] = &nv_av1_nvdec_ops;
   check_attributes(&drv);
   for (uint32_t i = 0; i < 4; ++i) {
      const uint8_t* cdf = nv_av1_default_cdf(i);
      CHECK(cdf != nullptr && cdf[0] == 0x44 && cdf[1] == 0x35);
   }
   CHECK(nv_av1_default_cdf(4) == nullptr);

   VASurfaceID ids[5], p010, small;
   CHECK(!nv_va_surface_pool_init(&drv.surfaces, &drv));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420, 640, 448, nullptr, 0, 5, ids));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420_10, 640, 448, nullptr, 0, 1, &p010));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420, 320, 180, nullptr, 0, 1, &small));

   check_keyframe(&drv, ids[3], p010);
   check_superres(&drv, ids);
   check_grain(&drv, ids);
   check_padding_and_tiles(&drv, ids[3]);
   check_segmentation(&drv, ids[3]);
   check_inter(&drv, ids);
   check_scaled_reference(&drv, ids[3], small);
   check_rejections(&drv, ids, p010);

   printf("va_av1: PASS\n");
   return 0;
}
