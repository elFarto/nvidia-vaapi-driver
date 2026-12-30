#include "hevc.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "bitreader.h"
#include "bitstream.h"
#include "drm/layout.h"
#include "driver.h"
#include "fourcc.h"
#include "video/hevc.h"

typedef struct hevc_picture {
   nv_picture_hevc hw;
   VAPictureParameterBufferHEVC params;
   VASliceParameterBufferHEVC* slices;
   size_t count;
   bool have_params, have_scaling, have_data, have_slice_hdr;
} hevc_picture;

static VAStatus hevc_surface_attributes(const nv_decode_codec_caps* caps, VASurfaceAttrib* attrs, uint32_t* count) {
   uint32_t formats[11];
   uint32_t format_count = 0;
   if (caps->chroma & NV_DECODE_CHROMA_420) {
      formats[format_count++] = VA_FOURCC_NV12;
      if (caps->max_bit_depth >= 10) {
         formats[format_count++] = VA_FOURCC_P010;
      }
      if (caps->max_bit_depth >= 12) {
         formats[format_count++] = VA_FOURCC_P012;
      }
   }
   if (caps->chroma & NV_DECODE_CHROMA_422) {
      formats[format_count++] = VA_FOURCC_P208;
      if (caps->max_bit_depth >= 10) {
         formats[format_count++] = VA_FOURCC_P210;
      }
      if (caps->max_bit_depth >= 12) {
         formats[format_count++] = VA_FOURCC_P212;
      }
   }
   if (caps->chroma & NV_DECODE_CHROMA_444) {
      formats[format_count++] = VA_FOURCC_444P;
      formats[format_count++] = VA_FOURCC_NV24;
      if (caps->max_bit_depth >= 10) {
         formats[format_count++] = VA_FOURCC_Q416;
         formats[format_count++] = VA_FOURCC_P410;
      }
      if (caps->max_bit_depth >= 12) {
         formats[format_count++] = VA_FOURCC_P412;
      }
   }
   uint32_t required = format_count;
   if (attrs && *count < required) {
      *count = required;
      return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
   }
   if (attrs) {
      for (uint32_t i = 0; i < format_count; ++i) {
         attrs[i] = (VASurfaceAttrib){
             VASurfaceAttribPixelFormat,
             VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
             {VAGenericValueTypeInteger, {.i = (int32_t)formats[i]}},
         };
      }
   }
   *count = required;
   return VA_STATUS_SUCCESS;
}

static VAStatus begin(nv_va_context* ctx) {
   uint32_t fourcc = ctx->picture->target->fourcc;
   return nv_format_is_420_8_10_12(fourcc) || nv_format_is_422_8_10_12(fourcc) || nv_format_is_444_planar(fourcc) ||
                  nv_format_is_444_semiplanar(fourcc)
              ? VA_STATUS_SUCCESS
              : VA_STATUS_ERROR_INVALID_SURFACE;
}

static uint32_t append_candidates(const nv_picture_hevc* pic, uint8_t* out, uint32_t count, uint32_t category, bool sorted, bool descending) {
   for (uint32_t j = 0; j < pic->ref_count; ++j) {
      if (!(pic->ref_rps[j] & category)) {
         continue;
      }
      uint32_t pos = count;
      if (sorted) {
         while (pos && (descending ? pic->ref_poc[j] > pic->ref_poc[out[pos - 1]] : pic->ref_poc[j] < pic->ref_poc[out[pos - 1]])) {
            --pos;
         }
      }
      for (uint32_t k = count; k > pos; --k) {
         out[k] = out[k - 1];
      }
      out[pos] = (uint8_t)j;
      ++count;
   }
   return count;
}

static VAStatus parameters(nv_va_context* ctx, const VAPictureParameterBufferHEVC* va, const VAPictureParameterBufferHEVCRext* rext) {
   hevc_picture* adapter = (hevc_picture*)ctx->picture;
   nv_picture_hevc* pic = &adapter->hw;
   const typeof(va->pic_fields.bits) flags = va->pic_fields.bits;
   const typeof(va->slice_parsing_fields.bits) slice_flags = va->slice_parsing_fields.bits;
   uint32_t width = va->pic_width_in_luma_samples, height = va->pic_height_in_luma_samples;
   if (adapter->have_params || !width || !height || width > ctx->width || height > ctx->height) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (width > pic->base.target->width || height > pic->base.target->height) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   if (va->bit_depth_luma_minus8 != va->bit_depth_chroma_minus8 || flags.separate_colour_plane_flag ||
       (flags.chroma_format_idc != 1 && flags.chroma_format_idc != 2 && flags.chroma_format_idc != 3)) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   if (va->bit_depth_luma_minus8 != 0 && va->bit_depth_luma_minus8 != 2 && va->bit_depth_luma_minus8 != 4) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   uint32_t bit_depth = 8 + va->bit_depth_luma_minus8;
   if (bit_depth > ctx->config.desc.bit_depth) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const nv_decode_codec_caps* caps = &ctx->drv->profiles.hardware.codecs[ctx->config.desc.codec];
   if (bit_depth > caps->max_bit_depth) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   uint32_t fourcc = flags.chroma_format_idc == 3 ? nv_fourcc_for_444_surface_depth((uint8_t)bit_depth)
                     : flags.chroma_format_idc == 2 ? nv_fourcc_for_422_depth((uint8_t)bit_depth)
                                                    : nv_fourcc_for_420_depth((uint8_t)bit_depth);
   uint32_t alt_fourcc = flags.chroma_format_idc == 3 ? nv_fourcc_for_444_decode_depth((uint8_t)bit_depth) : fourcc;
   if (!fourcc || !alt_fourcc || (pic->base.target->fourcc != fourcc && pic->base.target->fourcc != alt_fourcc)) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   if ((va->CurrPic.flags & VA_PICTURE_HEVC_BOTTOM_FIELD) && !(va->CurrPic.flags & VA_PICTURE_HEVC_FIELD_PIC)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (va->num_long_term_ref_pic_sps > 32) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t log2_min_cb = 3 + va->log2_min_luma_coding_block_size_minus3;
   uint32_t log2_max_cb = log2_min_cb + va->log2_diff_max_min_luma_coding_block_size;
   uint32_t log2_min_tb = 2 + va->log2_min_transform_block_size_minus2;
   uint32_t log2_max_tb = log2_min_tb + va->log2_diff_max_min_transform_block_size;
   if (log2_min_cb > 6 || log2_max_cb > 6 || log2_max_cb < log2_min_cb || log2_min_tb < 2 || log2_max_tb > 5 || log2_max_tb < log2_min_tb ||
       va->max_transform_hierarchy_depth_inter > 4 || va->max_transform_hierarchy_depth_intra > 4 || va->diff_cu_qp_delta_depth > 3 ||
       va->num_ref_idx_l0_default_active_minus1 > 14 || va->num_ref_idx_l1_default_active_minus1 > 14 || va->num_extra_slice_header_bits > 7 ||
       va->log2_parallel_merge_level_minus2 > 2) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   int32_t init_qp = 26 + va->init_qp_minus26 + 6 * (int32_t)(bit_depth - 8);
   if (init_qp < 0 || init_qp > 127) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t ref_count = 0, active_ref_count = 0;
   memset(pic->va_ref_to_ref, -1, sizeof pic->va_ref_to_ref);
   memset(pic->ref_rps, 0, sizeof pic->ref_rps);
   pic->long_term_refs = 0;
   for (uint32_t i = 0; i < NV_HEVC_MAX_VA_REFS; ++i) {
      const VAPictureHEVC* ref = &va->ReferenceFrames[i];
      if ((ref->flags & VA_PICTURE_HEVC_INVALID) || ref->picture_id == VA_INVALID_SURFACE || ref->picture_id == VA_INVALID_ID) {
         continue;
      }
      if ((ref->flags & VA_PICTURE_HEVC_BOTTOM_FIELD) && !(ref->flags & VA_PICTURE_HEVC_FIELD_PIC)) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t rps = ref->flags & (VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE | VA_PICTURE_HEVC_RPS_ST_CURR_AFTER | VA_PICTURE_HEVC_RPS_LT_CURR);
      if (rps & (rps - 1)) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      nv_surface* surface = nv_va_reference_alt(ctx, ref->picture_id, fourcc, alt_fourcc);
      if (!surface) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      /* Keep decoded DPB pictures that are not used by the current picture
       * so a later RPS can reference the retained slot. Skip unavailable
       * placeholders generated by the client for missing references. */
      if (!rps && !surface->decode) {
         surface_unref(surface);
         continue;
      }
      for (uint32_t j = 0; j < ref_count; ++j) {
         if (pic->base.refs[j] == surface) {
            surface_unref(surface);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
      }
      pic->va_ref_to_ref[i] = (int8_t)ref_count;
      pic->base.refs[ref_count] = surface;
      pic->ref_poc[ref_count] = ref->pic_order_cnt;
      pic->ref_rps[ref_count] = rps;
      if (rps) {
         ++active_ref_count;
      }
      if (ref->flags & VA_PICTURE_HEVC_LONG_TERM_REFERENCE) {
         pic->long_term_refs |= (uint16_t)(1u << ref_count);
      }
      ++ref_count;
   }
   pic->ref_count = (uint8_t)ref_count;
   pic->active_ref_count = (uint8_t)active_ref_count;
   pic->curr_poc = va->CurrPic.pic_order_cnt;
   /* NVDEC builds the initial HEVC candidate lists from the RPS, in the
    * order RefPicSetStCurrBefore (descending POC), RefPicSetStCurrAfter
    * (ascending POC), then RefPicSetLtCurr. The firmware applies slice list
    * modifications itself, so do not store the final VA active lists here. */
   uint8_t l0[NV_HEVC_MAX_VA_REFS], l1[NV_HEVC_MAX_VA_REFS];
   uint32_t n0 = append_candidates(pic, l0, 0, VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE, true, true);
   n0 = append_candidates(pic, l0, n0, VA_PICTURE_HEVC_RPS_ST_CURR_AFTER, true, false);
   n0 = append_candidates(pic, l0, n0, VA_PICTURE_HEVC_RPS_LT_CURR, false, false);
   uint32_t n1 = append_candidates(pic, l1, 0, VA_PICTURE_HEVC_RPS_ST_CURR_AFTER, true, false);
   n1 = append_candidates(pic, l1, n1, VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE, true, true);
   n1 = append_candidates(pic, l1, n1, VA_PICTURE_HEVC_RPS_LT_CURR, false, false);
   memset(pic->ref_list0, 0, sizeof pic->ref_list0);
   memset(pic->ref_list1, 0, sizeof pic->ref_list1);
   memcpy(pic->ref_list0, l0, n0);
   memcpy(pic->ref_list1, l1, n1);
   pic->active_l0 = (uint8_t)n0;
   pic->active_l1 = (uint8_t)n1;
   pic->bit_depth = (uint8_t)bit_depth;
   pic->chroma_format_idc = (uint8_t)flags.chroma_format_idc;
   uint32_t ctb_shift = log2_max_cb;
   uint32_t total_cols = (width + (1u << ctb_shift) - 1) >> ctb_shift;
   uint32_t total_rows = (height + (1u << ctb_shift) - 1) >> ctb_shift;
   if (!total_cols || !total_rows || total_cols > UINT16_MAX || total_rows > UINT16_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t tile_cols = 1, tile_rows = 1;
   uint16_t col_widths[NV_HEVC_MAX_TILE_COLUMNS] = {0};
   uint16_t row_heights[NV_HEVC_MAX_TILE_ROWS] = {0};
   if (flags.tiles_enabled_flag) {
      tile_cols = (uint32_t)va->num_tile_columns_minus1 + 1;
      tile_rows = (uint32_t)va->num_tile_rows_minus1 + 1;
      if (tile_cols > NV_HEVC_MAX_TILE_COLUMNS || tile_rows > NV_HEVC_MAX_TILE_ROWS) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t used = 0;
      for (uint32_t i = 0; i + 1 < tile_cols; ++i) {
         uint32_t w = (uint32_t)va->column_width_minus1[i] + 1;
         if (w > total_cols - used) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         col_widths[i] = (uint16_t)w;
         used += w;
      }
      if (used >= total_cols) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      col_widths[tile_cols - 1] = (uint16_t)(total_cols - used);
      used = 0;
      for (uint32_t i = 0; i + 1 < tile_rows; ++i) {
         uint32_t h = (uint32_t)va->row_height_minus1[i] + 1;
         if (h > total_rows - used) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         row_heights[i] = (uint16_t)h;
         used += h;
      }
      if (used >= total_rows) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      row_heights[tile_rows - 1] = (uint16_t)(total_rows - used);
   } else {
      col_widths[0] = (uint16_t)total_cols;
      row_heights[0] = (uint16_t)total_rows;
   }
   pic->base.coded = (nv_dimensions){width, height};
   pic->tile_width_ctbs = (uint16_t)total_cols;
   pic->tile_height_ctbs = (uint16_t)total_rows;
   pic->tile_columns = (uint8_t)tile_cols;
   pic->tile_rows = (uint8_t)tile_rows;
   memcpy(pic->tile_col_width, col_widths, sizeof col_widths);
   memcpy(pic->tile_row_height, row_heights, sizeof row_heights);

   nvdec_hevc_pic_s* p = &pic->setup;
   p->pic_width_in_luma_samples = (uint16_t)width;
   p->pic_height_in_luma_samples = (uint16_t)height;
   p->chroma_format_idc = flags.chroma_format_idc;
   p->bit_depth_luma = (uint8_t)bit_depth;
   p->bit_depth_chroma = (uint8_t)bit_depth;
   p->log2_min_luma_coding_block_size = (uint8_t)log2_min_cb;
   p->log2_max_luma_coding_block_size = (uint8_t)log2_max_cb;
   p->log2_min_transform_block_size = (uint8_t)log2_min_tb;
   p->log2_max_transform_block_size = (uint8_t)log2_max_tb;
   p->max_transform_hierarchy_depth_inter = va->max_transform_hierarchy_depth_inter;
   p->max_transform_hierarchy_depth_intra = va->max_transform_hierarchy_depth_intra;
   p->scalingListEnable = flags.scaling_list_enabled_flag;
   p->amp_enable_flag = flags.amp_enabled_flag;
   p->sample_adaptive_offset_enabled_flag = slice_flags.sample_adaptive_offset_enabled_flag;
   p->pcm_enabled_flag = flags.pcm_enabled_flag;
   if (flags.pcm_enabled_flag) {
      p->pcm_sample_bit_depth_luma = (uint8_t)(va->pcm_sample_bit_depth_luma_minus1 + 1);
      p->pcm_sample_bit_depth_chroma = (uint8_t)(va->pcm_sample_bit_depth_chroma_minus1 + 1);
      p->log2_min_pcm_luma_coding_block_size = (uint8_t)(3 + va->log2_min_pcm_luma_coding_block_size_minus3);
      p->log2_max_pcm_luma_coding_block_size =
          (uint8_t)(p->log2_min_pcm_luma_coding_block_size + va->log2_diff_max_min_pcm_luma_coding_block_size);
   }
   p->pcm_loop_filter_disabled_flag = flags.pcm_loop_filter_disabled_flag;
   p->sps_temporal_mvp_enabled_flag = slice_flags.sps_temporal_mvp_enabled_flag;
   p->strong_intra_smoothing_enabled_flag = flags.strong_intra_smoothing_enabled_flag;
   p->dependent_slice_segments_enabled_flag = slice_flags.dependent_slice_segments_enabled_flag;
   p->output_flag_present_flag = slice_flags.output_flag_present_flag;
   p->num_extra_slice_header_bits = va->num_extra_slice_header_bits;
   p->sign_data_hiding_enabled_flag = flags.sign_data_hiding_enabled_flag;
   p->cabac_init_present_flag = slice_flags.cabac_init_present_flag;
   p->num_ref_idx_l0_default_active = (uint8_t)(va->num_ref_idx_l0_default_active_minus1 + 1);
   p->num_ref_idx_l1_default_active = (uint8_t)(va->num_ref_idx_l1_default_active_minus1 + 1);
   p->init_qp = (uint8_t)init_qp;
   p->constrained_intra_pred_flag = flags.constrained_intra_pred_flag;
   p->transform_skip_enabled_flag = flags.transform_skip_enabled_flag;
   p->cu_qp_delta_enabled_flag = flags.cu_qp_delta_enabled_flag;
   p->diff_cu_qp_delta_depth = va->diff_cu_qp_delta_depth;
   p->pps_cb_qp_offset = va->pps_cb_qp_offset;
   p->pps_cr_qp_offset = va->pps_cr_qp_offset;
   p->pps_beta_offset = (int8_t)(va->pps_beta_offset_div2 * 2);
   p->pps_tc_offset = (int8_t)(va->pps_tc_offset_div2 * 2);
   p->pps_slice_chroma_qp_offsets_present_flag = slice_flags.pps_slice_chroma_qp_offsets_present_flag;
   p->weighted_pred_flag = flags.weighted_pred_flag;
   p->weighted_bipred_flag = flags.weighted_bipred_flag;
   p->transquant_bypass_enabled_flag = flags.transquant_bypass_enabled_flag;
   p->tiles_enabled_flag = flags.tiles_enabled_flag;
   p->entropy_coding_sync_enabled_flag = flags.entropy_coding_sync_enabled_flag;
   if (flags.tiles_enabled_flag) {
      p->num_tile_columns = (uint8_t)tile_cols;
      p->num_tile_rows = (uint8_t)tile_rows;
   }
   p->loop_filter_across_tiles_enabled_flag = flags.loop_filter_across_tiles_enabled_flag;
   p->loop_filter_across_slices_enabled_flag = flags.pps_loop_filter_across_slices_enabled_flag;
   p->deblocking_filter_control_present_flag = slice_flags.deblocking_filter_override_enabled_flag ||
                                                slice_flags.pps_disable_deblocking_filter_flag || va->pps_beta_offset_div2 ||
                                                va->pps_tc_offset_div2;
   p->deblocking_filter_override_enabled_flag = slice_flags.deblocking_filter_override_enabled_flag;
   p->pps_deblocking_filter_disabled_flag = slice_flags.pps_disable_deblocking_filter_flag;
   p->lists_modification_present_flag = slice_flags.lists_modification_present_flag;
   p->log2_parallel_merge_level = (uint8_t)(va->log2_parallel_merge_level_minus2 + 2);
   p->slice_segment_header_extension_present_flag = slice_flags.slice_segment_header_extension_present_flag;
   p->log2_max_pic_order_cnt_lsb_minus4 = va->log2_max_pic_order_cnt_lsb_minus4;
   p->num_short_term_ref_pic_sets = va->num_short_term_ref_pic_sets;
   p->num_long_term_ref_pics_sps = va->num_long_term_ref_pic_sps;
   p->long_term_ref_pics_present_flag = slice_flags.long_term_ref_pics_present_flag;
   p->pattern_id = 0;
   p->v1.hevc_main10_444_ext.log2MaxTransformSkipSize = 2;
   if (rext) {
      typeof(rext->range_extension_pic_fields.bits)* rf = &rext->range_extension_pic_fields.bits;
      p->v1.hevc_main10_444_ext.transformSkipRotationEnableFlag = rf->transform_skip_rotation_enabled_flag;
      p->v1.hevc_main10_444_ext.transformSkipContextEnableFlag = rf->transform_skip_context_enabled_flag;
      p->v1.hevc_main10_444_ext.implicitRdpcmEnableFlag = rf->implicit_rdpcm_enabled_flag;
      p->v1.hevc_main10_444_ext.explicitRdpcmEnableFlag = rf->explicit_rdpcm_enabled_flag;
      p->v1.hevc_main10_444_ext.extendedPrecisionProcessingFlag = rf->extended_precision_processing_flag;
      p->v1.hevc_main10_444_ext.intraSmoothingDisabledFlag = rf->intra_smoothing_disabled_flag;
      p->v1.hevc_main10_444_ext.highPrecisionOffsetsEnableFlag = rf->high_precision_offsets_enabled_flag;
      p->v1.hevc_main10_444_ext.fastRiceAdaptationEnableFlag = rf->persistent_rice_adaptation_enabled_flag;
      p->v1.hevc_main10_444_ext.cabacBypassAlignmentEnableFlag = rf->cabac_bypass_alignment_enabled_flag;
      p->v1.hevc_main10_444_ext.crossComponentPredictionEnableFlag = rf->cross_component_prediction_enabled_flag;
      p->v1.hevc_main10_444_ext.chromaQpAdjustmentEnableFlag = rf->chroma_qp_offset_list_enabled_flag;
      if (rf->chroma_qp_offset_list_enabled_flag) {
         p->v1.hevc_main10_444_ext.diffCuChromaQpAdjustmentDepth = rext->diff_cu_chroma_qp_offset_depth;
         p->v1.hevc_main10_444_ext.chromaQpAdjustmentTableSize = (uint8_t)(rext->chroma_qp_offset_list_len_minus1 + 1);
         memcpy(p->v1.hevc_main10_444_ext.cb_qp_adjustment, rext->cb_qp_offset_list, sizeof rext->cb_qp_offset_list);
         memcpy(p->v1.hevc_main10_444_ext.cr_qp_adjustment, rext->cr_qp_offset_list, sizeof rext->cr_qp_offset_list);
      }
      p->v1.hevc_main10_444_ext.log2MaxTransformSkipSize = (uint8_t)(rext->log2_max_transform_skip_block_size_minus2 + 2);
      p->v1.hevc_main10_444_ext.log2SaoOffsetScaleLuma = rext->log2_sao_offset_scale_luma;
      p->v1.hevc_main10_444_ext.log2SaoOffsetScaleChroma = rext->log2_sao_offset_scale_chroma;
   }
   adapter->params = *va;
   adapter->have_params = true;
   return VA_STATUS_SUCCESS;
}

static void scaling_matrix(uint8_t* out, const uint8_t* in, uint32_t size) {
   /* The firmware scaling block stores each matrix transposed relative to
    * the VA IQ buffer (verified against CUVID traces). */
   for (uint32_t r = 0; r < size; ++r) {
      for (uint32_t c = 0; c < size; ++c) {
         out[r * size + c] = in[c * size + r];
      }
   }
}

static void scaling_from_va(nv_picture_hevc* pic, const VAIQMatrixBufferHEVC* iq) {
   uint8_t* out = pic->scaling;
   memset(out, 0, NV_HEVC_SCALING_BYTES);
   memcpy(out, iq->ScalingListDC16x16, sizeof iq->ScalingListDC16x16);
   memcpy(out + 6, iq->ScalingListDC32x32, sizeof iq->ScalingListDC32x32);
   out += 16;
   for (uint32_t i = 0; i < 6; ++i, out += 16) {
      scaling_matrix(out, iq->ScalingList4x4[i], 4);
   }
   for (uint32_t i = 0; i < 6; ++i, out += 64) {
      scaling_matrix(out, iq->ScalingList8x8[i], 8);
   }
   for (uint32_t i = 0; i < 6; ++i, out += 64) {
      scaling_matrix(out, iq->ScalingList16x16[i], 8);
   }
   for (uint32_t i = 0; i < 2; ++i, out += 64) {
      scaling_matrix(out, iq->ScalingList32x32[i], 8);
   }
   pic->have_scaling = true;
}

static uint8_t* hevc_unescape(const uint8_t* nal, size_t len, size_t* out_len) {
   if (len < 2) {
      return nullptr;
   }
   const uint8_t* src = nal + 2;
   size_t bytes = len - 2;
   uint8_t* out = malloc(bytes ? bytes : 1);
   if (!out) {
      return nullptr;
   }
   size_t j = 0;
   uint32_t zeros = 0;
   for (size_t i = 0; i < bytes; ++i) {
      uint8_t b = src[i];
      if (zeros >= 2 && b == 3) {
         zeros = 0;
         continue;
      }
      out[j++] = b;
      zeros = b == 0 ? zeros + 1 : 0;
   }
   *out_len = j;
   return out;
}

static int32_t hevc_read_ue(nv_bitreader* b) {
   uint32_t zeros = 0;
   while (!nv_bitreader_read(b, 1)) {
      if (++zeros > 31) {
         return -1;
      }
   }
   uint32_t suffix = zeros ? nv_bitreader_read(b, zeros) : 0;
   if (b->failed) {
      return -1;
   }
   return (int32_t)(((1u << zeros) - 1u) + suffix);
}

/* Recover NumDeltaPocs[RefRpsIdx] when an inline short-term RPS uses inter
 * RPS prediction. VA supplies only the bit count, not the entry count. */
static int32_t hevc_inline_rps_delta(const VAPictureParameterBufferHEVC* va, const uint8_t* nal, size_t len, uint8_t* delta) {
   size_t bytes = 0;
   uint8_t* data = hevc_unescape(nal, len, &bytes);
   if (!data) {
      return -1;
   }
   nv_bitreader b;
   nv_bitreader_init(&b, data, bytes);
   int32_t result = -1;
   uint32_t nal_type = (nal[0] >> 1) & 0x3f;
   if (!nv_bitreader_read(&b, 1)) {
      goto done;
   }
   if (nal_type >= 16 && nal_type <= 23) {
      (void)nv_bitreader_read(&b, 1);
   }
   if (hevc_read_ue(&b) < 0 || !nv_bitreader_skip(&b, va->num_extra_slice_header_bits) || hevc_read_ue(&b) < 0) {
      goto done;
   }
   if (va->slice_parsing_fields.bits.output_flag_present_flag) {
      (void)nv_bitreader_read(&b, 1);
   }
   if (va->pic_fields.bits.separate_colour_plane_flag) {
      (void)nv_bitreader_read(&b, 2);
   }
   if (!nv_bitreader_skip(&b, (size_t)va->log2_max_pic_order_cnt_lsb_minus4 + 4)) {
      goto done;
   }
   if (nv_bitreader_read(&b, 1)) {
      result = 0;
      goto done;
   }
   size_t start = b.pos;
   uint32_t inter = 0;
   if (va->num_short_term_ref_pic_sets) {
      inter = nv_bitreader_read(&b, 1);
   }
   if (!inter) {
      result = 0;
      goto done;
   }
   if (hevc_read_ue(&b) < 0 || !nv_bitreader_skip(&b, 1) || hevc_read_ue(&b) < 0) {
      goto done;
   }
   uint32_t entries = 0;
   while (b.pos - start < va->st_rps_bits && entries < 33 && !b.failed) {
      uint32_t used = nv_bitreader_read(&b, 1);
      if (b.failed) {
         goto done;
      }
      if (!used && !nv_bitreader_skip(&b, 1)) {
         goto done;
      }
      ++entries;
   }
   if (b.failed || b.pos - start != va->st_rps_bits || !entries || entries > 256) {
      goto done;
   }
   *delta = (uint8_t)(entries - 1);
   result = 1;
done:
   free(data);
   return result;
}

/* Count the short-term RPS index or reference count and any long-term RPS
 * syntax in a non-IDR slice header. VA supplies only the inline short-term
 * bit count and has no long-term bit count at all, while firmware needs the
 * exact number of header bits skipped before the remaining syntax. */
static int32_t hevc_parse_slice_rps(const VAPictureParameterBufferHEVC* va, const uint8_t* nal, size_t len, uint32_t* st_bits, uint32_t* lt_bits,
                                    uint8_t* delta) {
   size_t bytes = 0;
   uint8_t* data = hevc_unescape(nal, len, &bytes);
   if (!data) {
      return -1;
   }
   nv_bitreader b;
   nv_bitreader_init(&b, data, bytes);
   int32_t result = -1;
   uint32_t nal_type = (nal[0] >> 1) & 0x3f;
   uint32_t first_slice = nv_bitreader_read(&b, 1);
   if (b.failed || !first_slice) {
      goto done;
   }
   if (nal_type >= 16 && nal_type <= 23) {
      (void)nv_bitreader_read(&b, 1);
   }
   if (hevc_read_ue(&b) < 0 || !nv_bitreader_skip(&b, va->num_extra_slice_header_bits) || hevc_read_ue(&b) < 0) {
      goto done;
   }
   if (va->slice_parsing_fields.bits.output_flag_present_flag) {
      (void)nv_bitreader_read(&b, 1);
   }
   if (va->pic_fields.bits.separate_colour_plane_flag) {
      (void)nv_bitreader_read(&b, 2);
   }
   size_t poc_bits = (size_t)va->log2_max_pic_order_cnt_lsb_minus4 + 4;
   if (!nv_bitreader_skip(&b, poc_bits)) {
      goto done;
   }
   uint32_t st_sps_flag = nv_bitreader_read(&b, 1);
   if (b.failed) {
      goto done;
   }
   if (st_sps_flag) {
      uint32_t sets = va->num_short_term_ref_pic_sets;
      uint32_t bits = 0;
      if (!sets) {
         goto done;
      }
      while (sets > 1) {
         ++bits;
         sets = (sets + 1) / 2;
      }
      if (!nv_bitreader_skip(&b, bits)) {
         goto done;
      }
      *st_bits = bits;
      *delta = 0;
   } else {
      if (!va->st_rps_bits || !nv_bitreader_skip(&b, va->st_rps_bits)) {
         goto done;
      }
      *st_bits = va->st_rps_bits;
      uint8_t d = 0;
      int32_t parsed = va->num_short_term_ref_pic_sets ? hevc_inline_rps_delta(va, nal, len, &d) : 0;
      if (parsed < 0) {
         goto done;
      }
      *delta = d;
   }
   uint32_t lt = 0;
   if (va->slice_parsing_fields.bits.long_term_ref_pics_present_flag) {
      size_t start = b.pos;
      int32_t num_lt_sps = hevc_read_ue(&b);
      int32_t num_lt_pics = hevc_read_ue(&b);
      if (num_lt_sps < 0 || num_lt_pics < 0 || num_lt_sps > va->num_long_term_ref_pic_sps || num_lt_pics > 32) {
         goto done;
      }
      uint32_t lt_sps_bits = 0;
      uint32_t sps_count = va->num_long_term_ref_pic_sps;
      while (sps_count > 1) {
         ++lt_sps_bits;
         sps_count = (sps_count + 1) / 2;
      }
      for (int32_t i = 0; i < num_lt_sps; ++i) {
         if (!nv_bitreader_skip(&b, lt_sps_bits)) {
            goto done;
         }
         int32_t present = nv_bitreader_read(&b, 1);
         if (b.failed) {
            goto done;
         }
         if (present && hevc_read_ue(&b) < 0) {
            goto done;
         }
      }
      for (int32_t i = 0; i < num_lt_pics; ++i) {
         if (!nv_bitreader_skip(&b, poc_bits) || !nv_bitreader_skip(&b, 1)) {
            goto done;
         }
         int32_t present = nv_bitreader_read(&b, 1);
         if (b.failed) {
            goto done;
         }
         if (present && hevc_read_ue(&b) < 0) {
            goto done;
         }
      }
      if (b.failed || b.pos < start) {
         goto done;
      }
      lt = (uint32_t)(b.pos - start);
   }
   *lt_bits = lt;
   result = 0;
done:
   free(data);
   return result;
}

static VAStatus slice_data(hevc_picture* adapter, const uint8_t* data, size_t size) {
   nv_picture_hevc* pic = &adapter->hw;
   nv_bitstream* stream = &pic->base.stream;
   if (!adapter->count || !pic->base.coded.width) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const VAPictureParameterBufferHEVC* va = &adapter->params;
   for (size_t i = 0; i < adapter->count; ++i) {
      const VASliceParameterBufferHEVC* s = &adapter->slices[i];
      size_t offset = s->slice_data_offset, len = s->slice_data_size;
      if (offset > size || len > size - offset || !len || s->slice_data_flag != VA_SLICE_DATA_FLAG_ALL || s->slice_data_byte_offset > len) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      const uint8_t* nal = data + offset;
      if (len >= 4 && !memcmp(nal, "\0\0\0\1", 4)) {
         nal += 4;
         len -= 4;
      } else if (len >= 3 && !memcmp(nal, "\0\0\1", 3)) {
         nal += 3;
         len -= 3;
      }
      if (len < 2 || (nal[0] & 0x80) || (((nal[0] & 1u) << 5) | (nal[1] >> 3)) != 0 || !(nal[1] & 7u)) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t nal_type = (nal[0] >> 1) & 0x3f;
      if (nal_type >= 32) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      if (!adapter->have_slice_hdr) {
         adapter->have_slice_hdr = true;
         bool idr = nal_type == 19 || nal_type == 20;
         bool rap = nal_type >= 16 && nal_type <= 23;
         bool reference = !(nal_type < 16 && !(nal_type & 1u));
         if (idr != (va->slice_parsing_fields.bits.IdrPicFlag != 0) || rap != (va->slice_parsing_fields.bits.RapPicFlag != 0)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         pic->setup.IDR_picture_flag = idr;
         pic->setup.RAP_picture_flag = rap;
         pic->is_reference = reference;
         if (idr) {
            pic->setup.num_bits_short_term_ref_pics_in_slice = 0;
            pic->setup.sw_hdr_skip_length = 0;
         } else {
            uint32_t st_bits = 0, lt_bits = 0;
            uint8_t delta = 0;
            if (hevc_parse_slice_rps(va, nal, len, &st_bits, &lt_bits, &delta) < 0) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            pic->setup.num_bits_short_term_ref_pics_in_slice = st_bits;
            if (delta) {
               pic->setup.num_delta_pocs_of_rps_idx = delta;
            }
            uint64_t skip = (uint64_t)va->log2_max_pic_order_cnt_lsb_minus4 + 4 + 1 + st_bits + lt_bits;
            if (skip > UINT16_MAX) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            pic->setup.sw_hdr_skip_length = (uint16_t)skip;
         }
         uint32_t slice_type = s->LongSliceFlags.fields.slice_type;
         if (slice_type > 2) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         if (slice_type != 2) {
            uint32_t seen = 0;
            for (uint32_t j = 0; j < NV_HEVC_MAX_VA_REFS && s->RefPicList[0][j] != 0xFF; ++j) {
               if (s->RefPicList[0][j] >= NV_HEVC_MAX_VA_REFS || pic->va_ref_to_ref[s->RefPicList[0][j]] < 0) {
                  return VA_STATUS_ERROR_INVALID_PARAMETER;
               }
               ++seen;
            }
            if (!seen || !pic->active_l0) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
         }
         if (slice_type == 0) {
            uint32_t seen = 0;
            for (uint32_t j = 0; j < NV_HEVC_MAX_VA_REFS && s->RefPicList[1][j] != 0xFF; ++j) {
               if (s->RefPicList[1][j] >= NV_HEVC_MAX_VA_REFS || pic->va_ref_to_ref[s->RefPicList[1][j]] < 0) {
                  return VA_STATUS_ERROR_INVALID_PARAMETER;
               }
               ++seen;
            }
            if (!seen || !pic->active_l1) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
         }
      }
      static const uint8_t prefix[] = {0, 0, 1};
      VAStatus status = nv_va_bitstream_slice(stream, prefix, sizeof prefix, VA_SLICE_DATA_FLAG_BEGIN);
      if (!status) {
         status = nv_va_bitstream_slice(stream, nal, len, VA_SLICE_DATA_FLAG_END);
      }
      if (status) {
         return status;
      }
   }
   adapter->count = 0;
   adapter->have_data = true;
   return VA_STATUS_SUCCESS;
}

static VAStatus process_buffer(nv_va_context* ctx, const nv_va_buffer* buffer) {
   hevc_picture* pic = (hevc_picture*)ctx->picture;
   switch (buffer->type) {
      case VAPictureParameterBufferType: {
         if (buffer->count != 1) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         const VAPictureParameterBufferHEVC* params = buffer->data;
         const VAPictureParameterBufferHEVCRext* rext = nullptr;
         if (buffer->size == sizeof(VAPictureParameterBufferHEVCExtension)) {
            const VAPictureParameterBufferHEVCExtension* ext = buffer->data;
            if (ext->scc.screen_content_pic_fields.value) {
               return VA_STATUS_ERROR_UNIMPLEMENTED;
            }
            rext = &ext->rext;
         } else if (buffer->size != sizeof(VAPictureParameterBufferHEVC)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return parameters(ctx, params, rext);
      }
      case VAIQMatrixBufferType:
         if (buffer->size != sizeof(VAIQMatrixBufferHEVC) || buffer->count != 1 || pic->hw.have_scaling) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         scaling_from_va(&pic->hw, buffer->data);
         return VA_STATUS_SUCCESS;
      case VASliceParameterBufferType: {
         bool extension = buffer->size == sizeof(VASliceParameterBufferHEVCExtension);
         if ((!extension && buffer->size != sizeof(VASliceParameterBufferHEVC)) || buffer->count > SIZE_MAX / sizeof *pic->slices - pic->count) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         size_t count = pic->count + buffer->count;
         void* slices = realloc(pic->slices, count * sizeof *pic->slices);
         if (!slices) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
         }
         pic->slices = slices;
         const uint8_t* data = buffer->data;
         for (size_t i = 0; i < buffer->count; ++i) {
            memcpy(pic->slices + pic->count + i, data, sizeof *pic->slices);
            data += buffer->size;
         }
         pic->count = count;
         return VA_STATUS_SUCCESS;
      }
      case VASliceDataBufferType:
         return slice_data(pic, buffer->data, (size_t)buffer->size * buffer->count);
      default:
         return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
   }
}

static VAStatus finish(nv_va_context* ctx) {
   hevc_picture* adapter = (hevc_picture*)ctx->picture;
   nv_picture_hevc* pic = &adapter->hw;
   if (!adapter->have_params || !adapter->have_data || !adapter->have_slice_hdr || !pic->base.stream.count || adapter->count ||
       (pic->setup.scalingListEnable && !pic->have_scaling)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   VAStatus status = nv_va_bitstream_finish(&pic->base.stream, nullptr, 0);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   if (!pic->base.stream.size || pic->base.stream.size > UINT32_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   pic->setup.stream_len = (uint32_t)pic->base.stream.size;
   return VA_STATUS_SUCCESS;
}

static void release(nv_va_context* ctx, bool submitted) {
   (void)submitted;
   hevc_picture* pic = (hevc_picture*)ctx->picture;
   free(pic->slices);
   pic->slices = nullptr;
}

const nv_va_codec_ops nv_va_hevc_ops = {
    .picture_size = sizeof(hevc_picture),
    .surface_attributes = hevc_surface_attributes,
    .begin = begin,
    .process_buffer = process_buffer,
    .finish = finish,
    .release = release,
};
