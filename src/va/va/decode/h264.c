#include "h264.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "bitreader.h"
#include "bitstream.h"
#include "drm/layout.h"
#include "driver.h"
#include "fourcc.h"
#include "video/h264.h"

typedef struct h264_pair {
   VASurfaceID id;
   uint32_t frame_num;
   bool pending, bottom;
} h264_pair;

typedef struct h264_picture {
   nv_picture_h264 hw;
   VASliceParameterBufferH264* slices;
   size_t count;
   uint32_t slices_seen;
   uint32_t last_first_mb;
   bool have_iq;
   VASurfaceID id;
} h264_picture;

static VAStatus h264_surface_attributes(const nv_decode_codec_caps* caps, VASurfaceAttrib* attrs, uint32_t* count) {
   uint32_t formats[4];
   uint32_t format_count = 0;
   if (caps->chroma & NV_DECODE_CHROMA_420) {
      formats[format_count++] = VA_FOURCC_NV12;
      if (caps->max_bit_depth >= 10) {
         formats[format_count++] = VA_FOURCC_P010;
      }
   }
   if (caps->chroma & NV_DECODE_CHROMA_422) {
      formats[format_count++] = VA_FOURCC_P208;
      if (caps->max_bit_depth >= 10) {
         formats[format_count++] = VA_FOURCC_P210;
      }
   }
   const uint32_t required = format_count;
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
   return nv_format_is_420_8_10_12(fourcc) || nv_format_is_422_8_10_12(fourcc) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SURFACE;
}

/* VA supplies parity but no first/second flag. Only a successfully
 * submitted field can start a pair. Submission also verifies the last
 * writer, sequence and coded size under the target surface lock. */
static VAStatus field_parameters(nv_va_context* ctx, h264_picture* adapter, const VAPictureParameterBufferH264* va) {
   nv_picture_h264* pic = &adapter->hw;
   nvdec_h264_pic_s* p = &pic->setup;
   uint32_t field = va->CurrPic.flags & (VA_PICTURE_H264_TOP_FIELD | VA_PICTURE_H264_BOTTOM_FIELD);
   if (field != VA_PICTURE_H264_TOP_FIELD && field != VA_PICTURE_H264_BOTTOM_FIELD) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const h264_pair* pair = ctx->state;
   p->field_pic_flag = 1;
   p->bottom_field_flag = field == VA_PICTURE_H264_BOTTOM_FIELD;
   if (pair->pending && pair->id == adapter->id) {
      if (pair->frame_num != va->frame_num || pair->bottom == p->bottom_field_flag) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      pic->base.part = NV_SECOND_FIELD;
      p->second_field = 1;
   } else {
      pic->base.part = NV_FIRST_FIELD;
   }
   return VA_STATUS_SUCCESS;
}

static VAStatus parameters(nv_va_context* ctx, const VAPictureParameterBufferH264* va) {
   h264_picture* adapter = (h264_picture*)ctx->picture;
   nv_picture_h264* pic = &adapter->hw;
   const typeof(va->seq_fields.bits) seq = va->seq_fields.bits;
   const typeof(va->pic_fields.bits) flags = va->pic_fields.bits;
   uint32_t width = va->picture_width_in_mbs_minus1 + 1;
   uint32_t height = va->picture_height_in_mbs_minus1 + 1;
   if (pic->base.coded.width || width * 16 > ctx->width || height * 16 > ctx->height || va->num_ref_frames > NV_MAX_REFERENCES || seq.pic_order_cnt_type > 2 ||
       seq.log2_max_frame_num_minus4 > 12 || (!seq.pic_order_cnt_type && seq.log2_max_pic_order_cnt_lsb_minus4 > 12)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   adapter->id = va->CurrPic.picture_id;
   nv_surface* current = nv_va_surface_pool_get(&ctx->drv->surfaces, adapter->id);
   bool target_match = current == pic->base.target;
   surface_unref(current);
   if (!target_match) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   uint32_t field_bits = va->CurrPic.flags & (VA_PICTURE_H264_TOP_FIELD | VA_PICTURE_H264_BOTTOM_FIELD);
   if (!flags.field_pic_flag && field_bits) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   /* FMO is deprecated in libva. Reject it before submitting the slices. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
   bool slice_groups = va->num_slice_groups_minus1 != 0;
#pragma GCC diagnostic pop
   if ((seq.chroma_format_idc != 1 && seq.chroma_format_idc != 2) || va->bit_depth_luma_minus8 != va->bit_depth_chroma_minus8 ||
       (va->bit_depth_luma_minus8 != 0 && va->bit_depth_luma_minus8 != 2) || seq.residual_colour_transform_flag || slice_groups ||
       flags.redundant_pic_cnt_present_flag) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   uint32_t bit_depth = 8u + va->bit_depth_luma_minus8;
   uint32_t rt_format = seq.chroma_format_idc == 2 ? (bit_depth == 8 ? VA_RT_FORMAT_YUV422 : VA_RT_FORMAT_YUV422_10)
                                                   : (bit_depth == 8 ? VA_RT_FORMAT_YUV420 : VA_RT_FORMAT_YUV420_10);
   uint32_t chroma_mask = seq.chroma_format_idc == 2 ? NV_DECODE_CHROMA_422 : NV_DECODE_CHROMA_420;
   if (bit_depth > ctx->config.desc.bit_depth || !(ctx->config.desc.rt_formats & rt_format) || !(ctx->config.desc.chroma & chroma_mask)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if ((seq.frame_mbs_only_flag && (flags.field_pic_flag || seq.mb_adaptive_frame_field_flag)) || (!seq.frame_mbs_only_flag && (height & 1))) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if ((seq.chroma_format_idc != 1 || bit_depth > 8) && (!seq.frame_mbs_only_flag || flags.field_pic_flag || seq.mb_adaptive_frame_field_flag)) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   uint32_t fourcc = seq.chroma_format_idc == 2 ? nv_fourcc_for_422_depth((uint8_t)bit_depth) : nv_fourcc_for_420_depth((uint8_t)bit_depth);
   if (pic->base.target->fourcc != fourcc) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   pic->bit_depth = (uint8_t)bit_depth;
   pic->intra_pic_flag = true;
   pic->mbaff_stream = seq.mb_adaptive_frame_field_flag != 0;
   nvdec_h264_pic_s* p = &pic->setup;
   p->MbaffFrameFlag = seq.mb_adaptive_frame_field_flag && !flags.field_pic_flag;
   if (flags.field_pic_flag) {
      VAStatus status = field_parameters(ctx, adapter, va);
      if (status) {
         return status;
      }
   }
   pic->base.coded = (nv_dimensions){width * 16, height * 16};
   pic->max_refs = va->num_ref_frames;
   p->PicWidthInMbs = width;
   p->FrameHeightInMbs = height;
   p->frame_mbs_only_flag = seq.frame_mbs_only_flag;
   p->chroma_format_idc = seq.chroma_format_idc;
   p->log2_max_frame_num_minus4 = seq.log2_max_frame_num_minus4;
   p->pic_order_cnt_type = seq.pic_order_cnt_type;
   p->log2_max_pic_order_cnt_lsb_minus4 = seq.pic_order_cnt_type ? 0 : seq.log2_max_pic_order_cnt_lsb_minus4;
   p->delta_pic_order_always_zero_flag = seq.delta_pic_order_always_zero_flag;
   p->direct_8x8_inference_flag = seq.direct_8x8_inference_flag;
   p->entropy_coding_mode_flag = flags.entropy_coding_mode_flag;
   p->pic_order_present_flag = flags.pic_order_present_flag;
   p->deblocking_filter_control_present_flag = flags.deblocking_filter_control_present_flag;
   p->transform_8x8_mode_flag = flags.transform_8x8_mode_flag;
   p->weighted_pred_flag = flags.weighted_pred_flag;
   p->weighted_bipred_idc = flags.weighted_bipred_idc;
   p->constrained_intra_pred_flag = flags.constrained_intra_pred_flag;
   p->ref_pic_flag = flags.reference_pic_flag;
   p->pic_init_qp_minus26 = va->pic_init_qp_minus26;
   p->chroma_qp_index_offset = va->chroma_qp_index_offset;
   p->second_chroma_qp_index_offset = va->second_chroma_qp_index_offset;
   p->frame_num = va->frame_num;
   p->CurrFieldOrderCnt[0] = va->CurrPic.TopFieldOrderCnt;
   p->CurrFieldOrderCnt[1] = va->CurrPic.BottomFieldOrderCnt;

   /* NVDEC constructs the prediction lists from the DPB and coded slices. */
   uint32_t n = 0;
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      const VAPictureH264* ref = &va->ReferenceFrames[i];
      if ((ref->flags & VA_PICTURE_H264_INVALID) || ref->picture_id == VA_INVALID_SURFACE) {
         continue;
      }
      uint32_t fields = 0;
      if (ref->flags & VA_PICTURE_H264_TOP_FIELD) {
         fields |= 1;
      }
      if (ref->flags & VA_PICTURE_H264_BOTTOM_FIELD) {
         fields |= 2;
      }
      if (!fields) {
         fields = 3;
      }
      uint32_t marking_flags = ref->flags & (VA_PICTURE_H264_SHORT_TERM_REFERENCE | VA_PICTURE_H264_LONG_TERM_REFERENCE);
      if (marking_flags == (VA_PICTURE_H264_SHORT_TERM_REFERENCE | VA_PICTURE_H264_LONG_TERM_REFERENCE)) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      bool long_term = marking_flags == VA_PICTURE_H264_LONG_TERM_REFERENCE;
      if (long_term ? ref->frame_idx > 15 : ref->frame_idx >= (1u << (seq.log2_max_frame_num_minus4 + 4))) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t marking = long_term ? 2 : 1;
      nvdec_dpb_entry_s entry = {
          .state = fields,
          .is_long_term = long_term,
          .is_field = fields != 3,
          .top_field_marking = fields & 1 ? marking : 0,
          .bottom_field_marking = fields & 2 ? marking : 0,
          .FieldOrderCnt = {ref->TopFieldOrderCnt, ref->BottomFieldOrderCnt},
          .FrameIdx = ref->frame_idx,
      };
      /* FFmpeg includes the first reference field in the second field's
       * DPB. The target is already pinned and locked by the submit path. */
      if (p->second_field && ref->picture_id == adapter->id) {
         if (pic->first_field.state || fields != (p->bottom_field_flag ? 1u : 2u)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         entry.FieldOrderCnt[p->bottom_field_flag] = entry.FieldOrderCnt[!p->bottom_field_flag];
         pic->first_field = entry;
         continue;
      }
      if (n >= pic->max_refs) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      nv_surface* surface = nv_va_reference(ctx, ref->picture_id, fourcc);
      if (!surface) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      for (uint32_t j = 0; j < n; ++j) {
         if (pic->base.refs[j] == surface) {
            surface_unref(surface);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
      }
      pic->base.refs[n] = surface;
      p->dpb[n++] = entry;
   }
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_data(h264_picture* pic, const uint8_t* data, size_t size) {
   static const uint8_t prefix[] = {0, 0, 1};
   nv_bitstream* stream = &pic->hw.base.stream;
   if (!pic->count || !pic->hw.base.coded.width) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t max_mb = pic->hw.setup.PicWidthInMbs * pic->hw.setup.FrameHeightInMbs;
   if (pic->hw.setup.field_pic_flag || pic->hw.setup.MbaffFrameFlag) {
      max_mb /= 2;
   }
   for (size_t i = 0; i < pic->count; ++i) {
      const VASliceParameterBufferH264* s = &pic->slices[i];
      size_t offset = s->slice_data_offset, len = s->slice_data_size;
      if (offset > size || len > size - offset || !len || s->slice_data_bit_offset > len * 8ull || s->slice_type > 9 || s->num_ref_idx_l0_active_minus1 > 31 ||
          s->num_ref_idx_l1_active_minus1 > 31 || s->first_mb_in_slice >= max_mb) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      if (s->slice_data_flag != VA_SLICE_DATA_FLAG_ALL || s->slice_type % 5 > 2) {
         return VA_STATUS_ERROR_UNIMPLEMENTED;
      }
      /* VA normally supplies the escaped NAL starting with its header. */
      const uint8_t* nal = data + offset;
      if (len >= 4 && !nal[0] && !memcmp(nal + 1, prefix, 3)) {
         ++nal;
         --len;
      }
      if (len >= 3 && !memcmp(nal, prefix, 3)) {
         nal += 3;
         len -= 3;
      }
      if (len < 1 || (nal[0] & 0x80)) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t nal_type = nal[0] & 31;
      if (nal_type >= 2 && nal_type <= 4) {
         return VA_STATUS_ERROR_UNIMPLEMENTED;
      }
      if (len < 2 || (nal_type != 1 && nal_type != 5) || ((nal[0] & 0x60) != 0) != (pic->hw.setup.ref_pic_flag != 0)) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t first_mb = s->first_mb_in_slice;
      if (max_mb > UINT16_MAX + 1u) {
         /* VA carries only the low 16 bits. Read first_mb_in_slice (ue)
          * from the NAL to validate ordering across a wrap. At most 18
          * leading zeros fit in an 8192-square picture, so the code cannot
          * contain an emulation prevention byte. */
         nv_bitreader bits;
         nv_bitreader_init(&bits, nal + 1, len - 1);
         uint32_t zeros = 0;
         while (!nv_bitreader_read(&bits, 1)) {
            if (bits.failed || ++zeros > 18) {
               return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
         }
         first_mb = (1u << zeros) - 1u + nv_bitreader_read(&bits, zeros);
         if (bits.failed || first_mb >= max_mb || (uint16_t)first_mb != s->first_mb_in_slice) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
      }
      if (!pic->slices_seen && first_mb) {
         return VA_STATUS_ERROR_UNIMPLEMENTED;
      }
      if (pic->slices_seen && first_mb <= pic->last_first_mb) {
         return first_mb == pic->last_first_mb ? VA_STATUS_ERROR_INVALID_PARAMETER : VA_STATUS_ERROR_UNIMPLEMENTED;
      }
      if (!stream->count) {
         pic->hw.setup.num_ref_idx_l0_active_minus1 = s->num_ref_idx_l0_active_minus1;
         pic->hw.setup.num_ref_idx_l1_active_minus1 = s->num_ref_idx_l1_active_minus1;
      }
      if (s->slice_type % 5 != 2 && s->slice_type % 5 != 4) {
         pic->hw.intra_pic_flag = false;
      }
      VAStatus status = nv_va_bitstream_slice(stream, prefix, sizeof prefix, VA_SLICE_DATA_FLAG_BEGIN);
      if (!status) {
         status = nv_va_bitstream_slice(stream, nal, len, VA_SLICE_DATA_FLAG_END);
      }
      if (status) {
         return status;
      }
      pic->last_first_mb = first_mb;
      ++pic->slices_seen;
   }
   pic->count = 0;
   return VA_STATUS_SUCCESS;
}

static VAStatus process_buffer(nv_va_context* ctx, const nv_va_buffer* buffer) {
   h264_picture* pic = (h264_picture*)ctx->picture;
   switch (buffer->type) {
      case VAPictureParameterBufferType:
         if (buffer->size != sizeof(VAPictureParameterBufferH264) || buffer->count != 1) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return parameters(ctx, buffer->data);
      case VAIQMatrixBufferType: {
         const VAIQMatrixBufferH264* iq = buffer->data;
         if (buffer->size != sizeof *iq || buffer->count != 1 || pic->have_iq) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         memcpy(pic->hw.setup.WeightScale, iq->ScalingList4x4, sizeof iq->ScalingList4x4);
         memcpy(pic->hw.setup.WeightScale8x8, iq->ScalingList8x8, sizeof iq->ScalingList8x8);
         pic->have_iq = true;
         return VA_STATUS_SUCCESS;
      }
      case VASliceParameterBufferType: {
         if (buffer->size != sizeof *pic->slices || buffer->count > SIZE_MAX / sizeof *pic->slices - pic->count) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         size_t count = pic->count + buffer->count;
         void* slices = realloc(pic->slices, count * sizeof *pic->slices);
         if (!slices) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
         }
         pic->slices = slices;
         memcpy(pic->slices + pic->count, buffer->data, buffer->count * sizeof *pic->slices);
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
   static const uint8_t padding[16] = {0};
   h264_picture* pic = (h264_picture*)ctx->picture;
   nv_bitstream* stream = &ctx->picture->stream;
   nvdec_h264_pic_s* p = &pic->hw.setup;
   if (!pic->have_iq || pic->count || !p->PicWidthInMbs ||
       stream->count > (uint32_t)p->PicWidthInMbs * p->FrameHeightInMbs / (p->field_pic_flag || p->MbaffFrameFlag ? 2 : 1) ||
       pic->slices_seen != stream->count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   VAStatus status = nv_va_bitstream_finish(stream, padding, sizeof padding);
   if (!status) {
      p->stream_len = stream->size;
      p->slice_count = stream->count;
   }
   return status;
}

static void release(nv_va_context* ctx, bool submitted) {
   h264_picture* pic = (h264_picture*)ctx->picture;
   if (submitted) {
      h264_pair* pair = ctx->state;
      *pair = (h264_pair){
          .pending = pic->hw.base.part == NV_FIRST_FIELD,
          .id = pic->id,
          .frame_num = pic->hw.setup.frame_num,
          .bottom = pic->hw.setup.bottom_field_flag,
      };
   }
   free(pic->slices);
}

const nv_va_codec_ops nv_va_h264_ops = {
    .state_size = sizeof(h264_pair),
    .picture_size = sizeof(h264_picture),
    .surface_attributes = h264_surface_attributes,
    .begin = begin,
    .process_buffer = process_buffer,
    .finish = finish,
    .release = release,
};
