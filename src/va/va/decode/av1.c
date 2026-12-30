#include "av1.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "bitstream.h"
#include "driver.h"
#include "drm/layout.h"
#include "video/av1.h"

typedef struct av1_tile {
   uint8_t* data;
   uint32_t size;
   bool present;
} av1_tile;

typedef struct av1_picture {
   nv_picture_av1 hw;
   bool have_params;
   VASliceParameterBufferAV1* pending_params;
   size_t pending_count;
   uint8_t* pending_data;
   size_t pending_data_size;
   av1_tile tiles[NV_AV1_MAX_TILES];
} av1_picture;

static int64_t round_signed(int64_t value, uint32_t shift) {
   int64_t magnitude = value < 0 ? -value : value;
   int64_t rounded = (magnitude + (INT64_C(1) << (shift - 1))) >> shift;
   return value < 0 ? -rounded : rounded;
}

static uint16_t shear_component(int64_t value) {
   if (value < INT16_MIN) value = INT16_MIN;
   if (value > INT16_MAX) value = INT16_MAX;
   return (uint16_t)(round_signed(value, 6) * 64);
}

/* AV1 sections 7.11.3.6-7.11.3.7. NVDEC consumes the four reduced shear
 * coefficients after the six matrix elements in each global model record. */
static bool global_shear(const int32_t matrix[8], uint32_t model[8]) {
   const int32_t unity = 1 << 16;
   int64_t a = matrix[2], b = matrix[3], c = matrix[4], d = matrix[5];
   /* The four linear parameters have 12 magnitude bits at 15-bit precision. */
   if (a < unity - 8192 || a > unity + 8192 || d < unity - 8192 || d > unity + 8192 ||
       b < -8192 || b > 8192 || c < -8192 || c > 8192) {
      return false;
   }
   uint32_t exponent = a < unity ? 15 : 16;
   uint32_t index = (uint32_t)round_signed(a - (1 << exponent), exponent - 8);
   uint32_t denominator = 256 + index;
   int32_t factor = ((1 << 22) + denominator / 2) / denominator;
   uint32_t shift = exponent + 14;
   uint16_t alpha = shear_component(a - unity);
   uint16_t beta = shear_component(b);
   uint16_t gamma = shear_component(round_signed(c * unity * factor, shift));
   uint16_t delta = shear_component(d - unity - round_signed(b * c * factor, shift));
   model[6] = alpha | ((uint32_t)beta << 16);
   model[7] = gamma | ((uint32_t)delta << 16);
   return true;
}

static VAStatus surface_attributes(const nv_decode_codec_caps* caps, VASurfaceAttrib* attrs, uint32_t* count) {
   VASurfaceAttrib supported[4];
   uint32_t required = 0;
   supported[required++] = (VASurfaceAttrib){
       .type = VASurfaceAttribPixelFormat,
       .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
       .value = {VAGenericValueTypeInteger, {.i = VA_FOURCC_NV12}},
   };
   if (caps->max_bit_depth >= 10) {
      supported[required++] = (VASurfaceAttrib){
          .type = VASurfaceAttribPixelFormat,
          .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
          .value = {VAGenericValueTypeInteger, {.i = VA_FOURCC_P010}},
      };
   }
   if (attrs && *count < required) {
      *count = required;
      return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
   }
   if (attrs) {
      memcpy(attrs, supported, required * sizeof *attrs);
   }
   *count = required;
   return VA_STATUS_SUCCESS;
}

static VAStatus begin(nv_va_context* ctx) {
   return nv_format_is_420_8_10_12(ctx->picture->target->fourcc) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SURFACE;
}

static bool invalid_id(VASurfaceID id) {
   return id == VA_INVALID_SURFACE || id == VA_INVALID_ID;
}

/* AV1 super-resolution codes FrameWidth from the upscaled width and denominator. */
static uint32_t superres_coded_width(uint32_t upscaled, uint32_t denom) {
   if (denom <= 8) {
      return upscaled;
   }
   uint32_t minimum = upscaled < 16 ? upscaled : 16;
   uint32_t coded = (upscaled * 8u + denom / 2u) / denom;
   return coded < minimum ? minimum : coded;
}

/* Horizontal upscaling filter step and initial phase for one plane. */
static void superres_filter(uint32_t coded, uint32_t output, uint16_t* step, uint16_t* initial_subpel) {
   enum { SCALE_ONE = 1 << 14, EXTRA_HALF = 1 << 7 };
   int32_t in_width = (int32_t)coded, out_width = (int32_t)output;
   int32_t scaled_width = in_width * SCALE_ONE;
   int32_t step_x = (scaled_width + out_width / 2) / out_width;
   int32_t error = out_width * step_x - scaled_width;
   int32_t phase = ((in_width - out_width) * (SCALE_ONE / 2) + out_width / 2) / out_width + EXTRA_HALF - error / 2;
   *step = (uint16_t)step_x;
   *initial_subpel = (uint16_t)(phase & (SCALE_ONE - 1));
}

static VAStatus parameters(nv_va_context* ctx, const VADecPictureParameterBufferAV1* va) {
   av1_picture* adapter = (av1_picture*)ctx->picture;
   nv_picture_av1* pic = &adapter->hw;
   const typeof(va->seq_info_fields.fields) seq = va->seq_info_fields.fields;
   const typeof(va->pic_info_fields.bits) flags = va->pic_info_fields.bits;
   const typeof(va->mode_control_fields.bits) mode = va->mode_control_fields.bits;
   const typeof(va->loop_filter_info_fields.bits) lf = va->loop_filter_info_fields.bits;
   if (adapter->have_params) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (va->profile != 0) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   if (ctx->config.desc.profile != VAProfileAV1Profile0) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (va->bit_depth_idx > 1) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   uint32_t depth = 8 + 2u * va->bit_depth_idx;
   const nv_decode_codec_caps* caps = &ctx->drv->profiles.hardware.codecs[ctx->config.desc.codec];
   if (depth > caps->max_bit_depth) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   if (seq.mono_chrome || !seq.subsampling_x || !seq.subsampling_y) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   uint32_t fourcc = nv_fourcc_for_420_depth((uint8_t)depth);
   if (!fourcc || pic->base.target->fourcc != fourcc) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   uint32_t width = (uint32_t)va->frame_width_minus1 + 1;
   uint32_t height = (uint32_t)va->frame_height_minus1 + 1;
   if (!width || !height || width > UINT16_MAX || height > UINT16_MAX || width > ctx->width || height > ctx->height) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (width > pic->base.target->width || height > pic->base.target->height) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   if (flags.use_superres) {
      if (va->superres_scale_denominator < 9 || va->superres_scale_denominator > 16) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
   } else if (va->superres_scale_denominator != 0 && va->superres_scale_denominator != 8) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t coded_width = superres_coded_width(width, va->superres_scale_denominator);
   if (flags.large_scale_tile || va->anchor_frames_num) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   const typeof(va->film_grain_info.film_grain_info_fields.bits) fg = va->film_grain_info.film_grain_info_fields.bits;
   const VAFilmGrainStructAV1* grain = &va->film_grain_info;
   pic->grain = (nv_av1_grain_params){
       .apply_grain = fg.apply_grain != 0,
       .overlap_flag = fg.overlap_flag != 0,
       .clip_to_restricted_range = fg.clip_to_restricted_range != 0,
       .chroma_scaling_from_luma = fg.chroma_scaling_from_luma != 0,
       .grain_seed = grain->grain_seed,
       .num_y_points = grain->num_y_points,
       .num_cb_points = grain->num_cb_points,
       .num_cr_points = grain->num_cr_points,
       .grain_scaling_minus_8 = (uint8_t)fg.grain_scaling_minus_8,
       .ar_coeff_lag = (uint8_t)fg.ar_coeff_lag,
       .ar_coeff_shift_minus_6 = (uint8_t)fg.ar_coeff_shift_minus_6,
       .grain_scale_shift = (uint8_t)fg.grain_scale_shift,
       .cb_mult = grain->cb_mult,
       .cb_luma_mult = grain->cb_luma_mult,
       .cb_offset = grain->cb_offset,
       .cr_mult = grain->cr_mult,
       .cr_luma_mult = grain->cr_luma_mult,
       .cr_offset = grain->cr_offset,
   };
   memcpy(pic->grain.point_y_value, grain->point_y_value, sizeof pic->grain.point_y_value);
   memcpy(pic->grain.point_y_scaling, grain->point_y_scaling, sizeof pic->grain.point_y_scaling);
   memcpy(pic->grain.point_cb_value, grain->point_cb_value, sizeof pic->grain.point_cb_value);
   memcpy(pic->grain.point_cb_scaling, grain->point_cb_scaling, sizeof pic->grain.point_cb_scaling);
   memcpy(pic->grain.point_cr_value, grain->point_cr_value, sizeof pic->grain.point_cr_value);
   memcpy(pic->grain.point_cr_scaling, grain->point_cr_scaling, sizeof pic->grain.point_cr_scaling);
   memcpy(pic->grain.ar_coeffs_y, grain->ar_coeffs_y, sizeof pic->grain.ar_coeffs_y);
   memcpy(pic->grain.ar_coeffs_cb, grain->ar_coeffs_cb, sizeof pic->grain.ar_coeffs_cb);
   memcpy(pic->grain.ar_coeffs_cr, grain->ar_coeffs_cr, sizeof pic->grain.ar_coeffs_cr);
   if (!nv_av1_grain_params_valid(&pic->grain)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (!va->tile_cols || !va->tile_rows || va->tile_cols > NV_AV1_MAX_TILE_COLS || va->tile_rows > NV_AV1_MAX_TILE_COLS) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t tile_count = (uint32_t)va->tile_cols * va->tile_rows;
   if (tile_count > NV_AV1_MAX_TILES || va->context_update_tile_id >= tile_count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (flags.uniform_tile_spacing_flag &&
       ((va->tile_cols & (va->tile_cols - 1)) || (va->tile_rows & (va->tile_rows - 1)))) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   bool enable_order_hint = seq.enable_order_hint != 0;
   uint32_t order_hint_bits = 0;
   if (enable_order_hint) {
      if (va->order_hint_bits_minus_1 > 7) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      order_hint_bits = (uint32_t)va->order_hint_bits_minus_1 + 1;
   }
   bool intra = flags.frame_type == 0 || flags.frame_type == 2;
   if (intra && va->primary_ref_frame != 7) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (va->interp_filter > 4 || mode.tx_mode > 2 || va->cdef_damping_minus_3 > 3 || va->cdef_bits > 3 ||
       va->filter_level[0] > 63 || va->filter_level[1] > 63 || va->filter_level_u > 63 || va->filter_level_v > 63) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }

   int8_t primary = -1;
   memset(pic->ref_frame_idx, 0, sizeof pic->ref_frame_idx);
   if (!intra) {
      for (uint32_t i = 0; i < NV_AV1_REF_FRAMES; ++i) {
         VASurfaceID id = va->ref_frame_map[i];
         if (invalid_id(id)) {
            continue;
         }
         nv_surface* ref = nv_va_reference(ctx, id, fourcc);
         if (!ref) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
         }
         pic->base.refs[i] = ref;
      }
      for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         if (va->ref_frame_idx[i] >= NV_AV1_REF_FRAMES) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         pic->ref_frame_idx[i] = va->ref_frame_idx[i];
         if (!pic->base.refs[pic->ref_frame_idx[i]]) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
         }
      }
      if (va->primary_ref_frame > 7) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      if (va->primary_ref_frame < 7) {
         primary = (int8_t)va->primary_ref_frame;
      }
   }

   pic->base.coded = (nv_dimensions){width, height};
   pic->coded_width = (uint16_t)coded_width;
   pic->bit_depth = (uint8_t)depth;
   pic->frame_is_intra = intra;
   pic->enable_order_hint = enable_order_hint;
   pic->disable_cdf_update = flags.disable_cdf_update != 0;
   pic->disable_frame_end_update_cdf = flags.disable_frame_end_update_cdf != 0;
   pic->order_hint_bits = (uint8_t)order_hint_bits;
   pic->order_hint = va->order_hint;
   pic->primary_ref_frame = primary;
   pic->tile_cols = va->tile_cols;
   pic->tile_rows = va->tile_rows;
   pic->uniform_tile_spacing = flags.uniform_tile_spacing_flag != 0;
   pic->tile_count = tile_count;
   memset(pic->width_in_sbs_minus_1, 0, sizeof pic->width_in_sbs_minus_1);
   memset(pic->height_in_sbs_minus_1, 0, sizeof pic->height_in_sbs_minus_1);
   if (!flags.uniform_tile_spacing_flag) {
      for (uint32_t i = 0; i + 1 < va->tile_cols; ++i) {
         pic->width_in_sbs_minus_1[i] = va->width_in_sbs_minus_1[i];
      }
      for (uint32_t i = 0; i + 1 < va->tile_rows; ++i) {
         pic->height_in_sbs_minus_1[i] = va->height_in_sbs_minus_1[i];
      }
   }

   const typeof(va->seg_info.segment_info_fields.bits) seg = va->seg_info.segment_info_fields.bits;
   uint32_t last_active = 0, preskip = 0;
   bool lossless = va->y_dc_delta_q == 0 && va->u_dc_delta_q == 0 && va->v_dc_delta_q == 0 && va->u_ac_delta_q == 0 &&
                   va->v_ac_delta_q == 0;
   if (seg.enabled) {
      for (uint32_t i = 0; i < 8; ++i) {
         uint8_t mask = va->seg_info.feature_mask[i];
         for (uint32_t j = 0; j < 8; ++j) {
            if (!(mask & (1u << j))) {
               continue;
            }
            last_active = i;
            if (j >= 5) {
               preskip = 1;
            }
         }
         int32_t qindex = (int32_t)va->base_qindex;
         if (mask & 1u) {
            qindex += va->seg_info.feature_data[i][0];
         }
         if (qindex < 0) {
            qindex = 0;
         } else if (qindex > 255) {
            qindex = 255;
         }
         if (qindex) {
            lossless = false;
         }
      }
   } else if (va->base_qindex) {
      lossless = false;
   }

   enum { KBL = 1, WARP_IDENTITY_COEFF = 1 << 16 };
   nvdec_av1_pic_s desc = {0};
   desc.gptimer_timeout_value = 0x04d3f640;
   desc.use_128x128_superblock = seq.use_128x128_superblock;
   desc.chroma_format = 1;
   desc.bit_depth = depth;
   desc.enable_fgs = pic->grain.apply_grain ? 1 : 0;
   desc.enable_filter_intra = seq.enable_filter_intra;
   desc.enable_intra_edge_filter = seq.enable_intra_edge_filter;
   desc.enable_interintra_compound = seq.enable_interintra_compound;
   desc.enable_masked_compound = seq.enable_masked_compound;
   desc.enable_dual_filter = seq.enable_dual_filter;
   desc.enable_jnt_comp = seq.enable_jnt_comp;
   desc.enable_cdef = seq.enable_cdef && !flags.allow_intrabc && !lossless;
   desc.frame_type = flags.frame_type == 3 ? 1 : flags.frame_type;
   desc.show_frame = flags.show_frame;
   desc.disable_cdf_update = flags.disable_cdf_update;
   desc.allow_screen_content_tools = flags.allow_screen_content_tools;
   desc.cur_frame_force_integer_mv = flags.force_integer_mv || intra;
   desc.allow_intrabc = flags.allow_intrabc;
   desc.interp_filter = va->interp_filter;
   desc.allow_high_precision_mv = flags.allow_high_precision_mv;
   desc.switchable_motion_mode = flags.is_motion_mode_switchable;
   desc.use_ref_frame_mvs = flags.use_ref_frame_mvs;
   desc.frame_reference_mode = mode.reference_select ? 2 : 0;
   desc.skip_mode_flag = mode.skip_mode_present;
   desc.allow_warp = flags.allow_warped_motion;
   desc.refresh_frame_context = !flags.disable_frame_end_update_cdf;
   desc.delta_q_present_flag = mode.delta_q_present_flag;
   desc.delta_q_res = mode.log2_delta_q_res;
   desc.delta_lf_present_flag = mode.delta_lf_present_flag;
   desc.delta_lf_res = mode.log2_delta_lf_res;
   desc.delta_lf_multi = mode.delta_lf_multi;
   desc.coded_lossless = lossless;
   desc.tile_cols = va->tile_cols;
   desc.tile_rows = va->tile_rows;
   desc.tile_enabled = tile_count > 1;
   desc.context_update_tile_id = va->context_update_tile_id;
   desc.frame_tx_mode = mode.tx_mode == 2 ? 4 : mode.tx_mode == 1 ? 3 : 0;
   desc.reduced_tx_set_used = mode.reduced_tx_set_used;
   desc.scale_denom_minus9 = flags.use_superres ? (uint32_t)(va->superres_scale_denominator - 9) : 0;
   desc.superres_is_scaled = flags.use_superres;
   desc.superres_upscaled_width = (uint16_t)width;
   /* Value observed with super-resolution disabled on this firmware. */
   desc.superres_luma_step = 14;
   desc.superres_chroma_step = 14;
   if (flags.use_superres) {
      superres_filter(coded_width, width, &desc.superres_luma_step, &desc.superres_init_luma_subpel_x);
      superres_filter((coded_width + 1) / 2, (width + 1) / 2, &desc.superres_chroma_step,
                      &desc.superres_init_chroma_subpel_x);
   }
   desc.base_qindex = va->base_qindex;
   desc.y_dc_delta_q = va->y_dc_delta_q;
   desc.u_dc_delta_q = va->u_dc_delta_q;
   desc.v_dc_delta_q = va->v_dc_delta_q;
   desc.u_ac_delta_q = va->u_ac_delta_q;
   desc.v_ac_delta_q = va->v_ac_delta_q;
   desc.qm_y = va->qmatrix_fields.bits.using_qmatrix ? va->qmatrix_fields.bits.qm_y : 15;
   desc.qm_u = va->qmatrix_fields.bits.using_qmatrix ? va->qmatrix_fields.bits.qm_u : 15;
   desc.qm_v = va->qmatrix_fields.bits.using_qmatrix ? va->qmatrix_fields.bits.qm_v : 15;
   desc.filter_level[0] = va->filter_level[0];
   desc.filter_level[1] = va->filter_level[1];
   desc.filter_level_u = va->filter_level_u;
   desc.filter_level_v = va->filter_level_v;
   desc.lf_sharpness_level = lf.sharpness_level;
   desc.lr_unit_size = 0x3f;
   desc.last_active_segid = (uint8_t)last_active;
   desc.segid_preskip = (uint8_t)preskip;
   desc.segment_enabled = seg.enabled;
   desc.segment_update_map = seg.update_map;
   desc.segment_temporal_update = seg.temporal_update;
   if (lf.mode_ref_delta_enabled && !flags.allow_intrabc) {
      memcpy(desc.lf_ref_deltas, va->ref_deltas, sizeof desc.lf_ref_deltas);
      memcpy(desc.lf_mode_deltas, va->mode_deltas, sizeof desc.lf_mode_deltas);
   }
   if (seg.enabled) {
      for (uint32_t i = 0; i < 8; ++i) {
         uint8_t mask = va->seg_info.feature_mask[i];
         for (uint32_t j = 0; j < 8; ++j) {
            if (mask & (1u << j)) {
               desc.segment_feature_data[i][j] = va->seg_info.feature_data[i][j];
            }
         }
         if ((mask & 1u) && desc.segment_feature_data[i][0] < 0) {
            /* ALT_Q uses a magnitude and a separate per-segment sign bit. */
            desc.segment_quant_sign |= 1u << i;
            desc.segment_feature_data[i][0] = (int16_t)-desc.segment_feature_data[i][0];
         }
      }
   }
   if (desc.enable_cdef && !lossless) {
      desc.cdef_damping_minus_3 = va->cdef_damping_minus_3;
      desc.cdef_bits = va->cdef_bits;
      for (uint32_t i = 0; i < (1u << va->cdef_bits); ++i) {
         uint8_t y = va->cdef_y_strengths[i], uv = va->cdef_uv_strengths[i];
         desc.cdef_y_pri_strength |= (uint32_t)(y >> 2) << (i * 4);
         desc.cdef_uv_pri_strength |= (uint32_t)(uv >> 2) << (i * 4);
         desc.cdef_y_sec_strength |= (uint32_t)(y & 3) << (i * 2);
         desc.cdef_uv_sec_strength |= (uint32_t)(uv & 3) << (i * 2);
      }
   }
   if (!(desc.cdef_y_pri_strength || desc.cdef_uv_pri_strength || desc.cdef_y_sec_strength || desc.cdef_uv_sec_strength)) {
      desc.enable_cdef = 0;
   }
   if (flags.allow_intrabc) {
      for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         desc.ref_frame[i].wmtype = 0;
      }
   }
   const typeof(va->loop_restoration_fields.bits) lr = va->loop_restoration_fields.bits;
   uint32_t lr_types[3] = {lr.yframe_restoration_type, lr.cbframe_restoration_type, lr.crframe_restoration_type};
   if (lr.lr_unit_shift > 2) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   for (uint32_t plane = 0; plane < 3; ++plane) {
      uint32_t type = lr_types[plane];
      if (!type) {
         continue;
      }
      int32_t unit = 1 + lr.lr_unit_shift - (plane ? lr.lr_uv_shift : 0);
      if (unit < 0 || unit > 3) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t shift = 2 * plane;
      desc.lr_type |= (uint8_t)(type << shift);
      desc.lr_unit_size = (desc.lr_unit_size & ~(3u << shift)) | ((uint32_t)unit << shift);
   }

   const uint32_t identity[8] = {[2] = WARP_IDENTITY_COEFF, [5] = WARP_IDENTITY_COEFF};
   for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      uint32_t model[8];
      memcpy(model, identity, sizeof model);
      if (!intra) {
         for (uint32_t j = 0; j < 6; ++j) {
            model[j] = (uint32_t)va->wm[i].wmmat[j];
         }
         if (va->wm[i].wmtype >= VAAV1TransformationCount ||
             (va->wm[i].wmtype >= VAAV1TransformationRotzoom && !global_shear(va->wm[i].wmmat, model))) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         desc.ref_frame[i].wmtype = va->wm[i].wmtype;
      }
      memcpy(pic->global_model[i], model, sizeof model);
   }
   desc.current_frame.width = (uint16_t)coded_width;
   desc.current_frame.height = (uint16_t)height;
   desc.tileformat = KBL;
   desc.Av1FltTopOffset = 0;
   if (pic->grain.apply_grain) {
      nv_av1_prepare_grain(&pic->grain, depth, &desc.fgs_cfg, &pic->grain_memory);
      /* A single target keeps a private grain-free reconstruction for
       * references and writes the grained image to its presentation slot. */
      if (va->current_display_picture != va->current_frame) {
         VAStatus status = nv_va_set_display_target(ctx, va->current_display_picture);
         if (status != VA_STATUS_SUCCESS) {
            return status;
         }
      }
   }
   pic->setup = desc;
   adapter->have_params = true;
   return VA_STATUS_SUCCESS;
}

static VAStatus consume_tiles(av1_picture* adapter, const VASliceParameterBufferAV1* params, size_t count, const uint8_t* data,
                              size_t size) {
   nv_picture_av1* pic = &adapter->hw;
   if (!adapter->have_params || !count || count > pic->tile_count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   for (size_t i = 0; i < count; ++i) {
      const VASliceParameterBufferAV1* s = &params[i];
      if (s->slice_data_flag != VA_SLICE_DATA_FLAG_ALL) {
         return VA_STATUS_ERROR_UNIMPLEMENTED;
      }
      if (!s->slice_data_size || s->tile_column >= pic->tile_cols || s->tile_row >= pic->tile_rows) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t index = (uint32_t)s->tile_row * pic->tile_cols + s->tile_column;
      if (index >= pic->tile_count || adapter->tiles[index].present) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint64_t offset = s->slice_data_offset, bytes = s->slice_data_size;
      if (offset > size || bytes > size - offset) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint8_t* copy = malloc((size_t)bytes);
      if (!copy) {
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
      memcpy(copy, data + offset, (size_t)bytes);
      adapter->tiles[index] = (av1_tile){.data = copy, .size = (uint32_t)bytes, .present = true};
   }
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_parameters(av1_picture* adapter, const VASliceParameterBufferAV1* data, size_t count) {
   if (!adapter->have_params || !count || count > adapter->hw.tile_count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (adapter->pending_params) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   VASliceParameterBufferAV1* copy = malloc(count * sizeof *copy);
   if (!copy) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   memcpy(copy, data, count * sizeof *copy);
   if (adapter->pending_data) {
      VAStatus status = consume_tiles(adapter, copy, count, adapter->pending_data, adapter->pending_data_size);
      free(copy);
      free(adapter->pending_data);
      adapter->pending_data = nullptr;
      adapter->pending_data_size = 0;
      return status;
   }
   adapter->pending_params = copy;
   adapter->pending_count = count;
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_data(av1_picture* adapter, const uint8_t* data, size_t size) {
   if (!adapter->have_params || !size) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (adapter->pending_data) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (adapter->pending_params) {
      VAStatus status = consume_tiles(adapter, adapter->pending_params, adapter->pending_count, data, size);
      free(adapter->pending_params);
      adapter->pending_params = nullptr;
      adapter->pending_count = 0;
      return status;
   }
   uint8_t* copy = malloc(size);
   if (!copy) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   memcpy(copy, data, size);
   adapter->pending_data = copy;
   adapter->pending_data_size = size;
   return VA_STATUS_SUCCESS;
}

static void uniform_tile_sizes(uint16_t* sizes, uint32_t columns, uint32_t superblocks) {
   uint32_t log2 = 0;
   while ((1u << log2) < columns) {
      ++log2;
   }
   uint32_t size = (superblocks + (1u << log2) - 1u) >> log2;
   uint32_t remaining = superblocks;
   for (uint32_t i = 0; i < columns; ++i) {
      uint32_t current = i == columns - 1 ? remaining : size < remaining ? size : remaining;
      sizes[i] = (uint16_t)current;
      remaining -= current;
   }
}

static VAStatus build_tiles(nv_picture_av1* pic) {
   uint32_t sb = pic->setup.use_128x128_superblock ? 128 : 64;
   uint32_t width = pic->coded_width, height = pic->base.coded.height;
   uint32_t sb_cols = (width + sb - 1) / sb, sb_rows = (height + sb - 1) / sb;
   uint16_t col_widths[NV_AV1_MAX_TILE_COLS], row_heights[NV_AV1_MAX_TILE_COLS];
   if (pic->uniform_tile_spacing) {
      uniform_tile_sizes(col_widths, pic->tile_cols, sb_cols);
      uniform_tile_sizes(row_heights, pic->tile_rows, sb_rows);
   } else {
      uint32_t used = 0;
      for (uint32_t i = 0; i + 1 < pic->tile_cols; ++i) {
         uint32_t w = (uint32_t)pic->width_in_sbs_minus_1[i] + 1;
         if (!w || w > 255 || used + w >= sb_cols) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         col_widths[i] = (uint16_t)w;
         used += w;
      }
      col_widths[pic->tile_cols - 1] = (uint16_t)(sb_cols - used);
      used = 0;
      for (uint32_t i = 0; i + 1 < pic->tile_rows; ++i) {
         uint32_t h = (uint32_t)pic->height_in_sbs_minus_1[i] + 1;
         if (!h || h > 255 || used + h >= sb_rows) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         row_heights[i] = (uint16_t)h;
         used += h;
      }
      row_heights[pic->tile_rows - 1] = (uint16_t)(sb_rows - used);
   }
   for (uint32_t r = 0; r < pic->tile_rows; ++r) {
      if (!row_heights[r] || row_heights[r] > 255) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      for (uint32_t c = 0; c < pic->tile_cols; ++c) {
         if (!col_widths[c] || col_widths[c] > 255) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         uint32_t index = r * pic->tile_cols + c;
         pic->tile_width_sb[index] = col_widths[c];
         pic->tile_height_sb[index] = row_heights[r];
      }
   }
   return VA_STATUS_SUCCESS;
}

static VAStatus finish(nv_va_context* ctx) {
   av1_picture* adapter = (av1_picture*)ctx->picture;
   nv_picture_av1* pic = &adapter->hw;
   if (!adapter->have_params || adapter->pending_params || adapter->pending_data) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t present = 0;
   for (uint32_t i = 0; i < pic->tile_count; ++i) {
      if (!adapter->tiles[i].present || !adapter->tiles[i].data || !adapter->tiles[i].size) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      ++present;
   }
   if (present != pic->tile_count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   VAStatus status = build_tiles(pic);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   nv_bitstream* stream = &pic->base.stream;
   uint64_t total = 0;
   for (uint32_t i = 0; i < pic->tile_count; ++i) {
      status = nv_va_bitstream_slice(stream, adapter->tiles[i].data, adapter->tiles[i].size, VA_SLICE_DATA_FLAG_ALL);
      if (status != VA_STATUS_SUCCESS) {
         return status;
      }
      total += adapter->tiles[i].size;
      if (total > UINT32_MAX) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      pic->tile_end[i] = (uint32_t)total;
      free(adapter->tiles[i].data);
      adapter->tiles[i].data = nullptr;
      adapter->tiles[i].present = false;
   }
   status = nv_va_bitstream_finish(stream, nullptr, 0);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   if (!stream->size || stream->size > UINT32_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   pic->setup.stream_len = total < 16 ? 16 : (uint32_t)total;
   return VA_STATUS_SUCCESS;
}

static VAStatus process_buffer(nv_va_context* ctx, const nv_va_buffer* buffer) {
   av1_picture* pic = (av1_picture*)ctx->picture;
   switch (buffer->type) {
      case VAPictureParameterBufferType:
         if (buffer->size != sizeof(VADecPictureParameterBufferAV1) || buffer->count != 1) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return parameters(ctx, buffer->data);
      case VASliceParameterBufferType:
         if (buffer->size != sizeof(VASliceParameterBufferAV1)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return slice_parameters(pic, buffer->data, buffer->count);
      case VASliceDataBufferType:
         if (buffer->size > SIZE_MAX / buffer->count) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         return slice_data(pic, buffer->data, (size_t)buffer->size * buffer->count);
      default:
         return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
   }
}

static void release(nv_va_context* ctx, bool submitted) {
   (void)submitted;
   av1_picture* pic = (av1_picture*)ctx->picture;
   free(pic->pending_params);
   pic->pending_params = nullptr;
   free(pic->pending_data);
   pic->pending_data = nullptr;
   for (uint32_t i = 0; i < NV_AV1_MAX_TILES; ++i) {
      free(pic->tiles[i].data);
      pic->tiles[i].data = nullptr;
   }
}

const nv_va_codec_ops nv_va_av1_ops = {
   .picture_size = sizeof(av1_picture),
   .variable_reference_size = true,
   .surface_attributes = surface_attributes,
   .begin = begin,
   .process_buffer = process_buffer,
   .finish = finish,
   .release = release,
};
