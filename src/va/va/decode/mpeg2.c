#include "mpeg2.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <drm_fourcc.h>

#include "bitstream.h"
#include "driver.h"
#include "video/mpeg2.h"

enum { MPEG2_I = 1, MPEG2_P, MPEG2_B, MPEG2_FRAME = 3 };

typedef struct mpeg2_state {
   bool initialised;
   uint8_t first_structure, first_type;
   uint8_t intra[64], non_intra[64];
} mpeg2_state;

typedef struct mpeg2_picture {
   nv_picture_mpeg2 hw;
   VASliceParameterBufferMPEG2* slices;
   size_t count;
   bool have_params;
} mpeg2_picture;

static const uint8_t default_intra[64] = {
    8,  16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37, 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
    22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58, 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};

static VAStatus begin(nv_va_context* ctx) {
   nv_surface* target = ctx->picture->target;
   if (target->fourcc != DRM_FORMAT_NV12) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }

   const mpeg2_state* state = ctx->state;
   nv_picture_mpeg2* pic = (nv_picture_mpeg2*)ctx->picture;
   if (state->initialised) {
      memcpy(pic->setup.quant_mat_8x8intra, state->intra, 64);
      memcpy(pic->setup.quant_mat_8x8nonintra, state->non_intra, 64);
   } else {
      memcpy(pic->setup.quant_mat_8x8intra, default_intra, 64);
      memset(pic->setup.quant_mat_8x8nonintra, 16, 64);
   }
   return VA_STATUS_SUCCESS;
}

static VAStatus matrices(nvdec_mpeg2_pic_s* p, const VAIQMatrixBufferMPEG2* iq) {
   if (iq->load_intra_quantiser_matrix) {
      nv_va_raster_order(p->quant_mat_8x8intra, iq->intra_quantiser_matrix);
   }
   if (iq->load_non_intra_quantiser_matrix) {
      nv_va_raster_order(p->quant_mat_8x8nonintra, iq->non_intra_quantiser_matrix);
   }
   /* The 4:2:0 descriptor has no separate chroma matrices. */
   uint8_t chroma[64];
   if (iq->load_chroma_intra_quantiser_matrix) {
      nv_va_raster_order(chroma, iq->chroma_intra_quantiser_matrix);
      if (memcmp(chroma, p->quant_mat_8x8intra, 64)) {
         return VA_STATUS_ERROR_UNIMPLEMENTED;
      }
   }
   if (iq->load_chroma_non_intra_quantiser_matrix) {
      nv_va_raster_order(chroma, iq->chroma_non_intra_quantiser_matrix);
      if (memcmp(chroma, p->quant_mat_8x8nonintra, 64)) {
         return VA_STATUS_ERROR_UNIMPLEMENTED;
      }
   }
   return VA_STATUS_SUCCESS;
}

static VAStatus parameters(nv_va_context* ctx, const VAPictureParameterBufferMPEG2* params) {
   mpeg2_picture* pic = (mpeg2_picture*)ctx->picture;
   if (pic->have_params || !params->horizontal_size || !params->vertical_size || params->horizontal_size > ctx->width || params->vertical_size > ctx->height ||
       params->horizontal_size > INT16_MAX || params->vertical_size > INT16_MAX || params->picture_coding_type < MPEG2_I ||
       params->picture_coding_type > MPEG2_B) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const typeof(params->picture_coding_extension.bits) ext = params->picture_coding_extension.bits;
   const mpeg2_state* state = ctx->state;
   bool local_prediction = false;
   if (ext.picture_structure != MPEG2_FRAME) {
      if (!ext.picture_structure || ext.progressive_frame || ext.frame_pred_frame_dct || ext.repeat_first_field) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      if (ext.is_first_field) {
         pic->hw.base.part = NV_FIRST_FIELD;
      } else {
         /* The submission layer checks the target, writer, sequence and size.
          * Only an I/P pair changes coding type between fields. */
         local_prediction = state->first_type == MPEG2_I && params->picture_coding_type == MPEG2_P;
         if (!state->first_structure || state->first_structure == ext.picture_structure ||
             (!local_prediction && state->first_type != params->picture_coding_type)) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         pic->hw.base.part = NV_SECOND_FIELD;
         pic->hw.setup.secondfield = 1;
      }
   }

   nv_dimensions coded = {params->horizontal_size, params->vertical_size};
   const nv_surface* target = ctx->picture->target;
   if (coded.width > target->width || coded.height > target->height) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   ctx->picture->coded = coded;

   nvdec_mpeg2_pic_s* p = &pic->hw.setup;
   p->FrameWidth = coded.width;
   p->FrameHeight = coded.height;
   p->picture_coding_type = params->picture_coding_type;
   p->picture_structure = ext.picture_structure;
   p->intra_dc_precision = ext.intra_dc_precision;
   p->top_field_first = ext.top_field_first;
   p->frame_pred_frame_dct = ext.frame_pred_frame_dct;
   p->concealment_motion_vectors = ext.concealment_motion_vectors;
   p->q_scale_type = ext.q_scale_type;
   p->intra_vlc_format = ext.intra_vlc_format;
   p->alternate_scan = ext.alternate_scan;
   for (uint32_t i = 0; i < 4; ++i) {
      p->f_code[i] = ((uint32_t)params->f_code >> (12 - 4 * i)) & 15;
   }

   /* The P field in an I/P pair predicts from the target. Both backends
    * bind the target in the absence of an external forward reference. */
   if (p->picture_coding_type != MPEG2_I && !local_prediction) {
      pic->hw.base.refs[MPEG2_FORWARD] = nv_va_nv12_reference(ctx, params->forward_reference_picture);
      if (!pic->hw.base.refs[MPEG2_FORWARD]) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
   }
   if (p->picture_coding_type == MPEG2_B) {
      pic->hw.base.refs[MPEG2_BACKWARD] = nv_va_nv12_reference(ctx, params->backward_reference_picture);
      if (!pic->hw.base.refs[MPEG2_BACKWARD]) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
   }
   pic->have_params = true;
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_data(mpeg2_picture* pic, const uint8_t* bytes, size_t size) {
   if (!pic->count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   for (size_t i = 0; i < pic->count; ++i) {
      const VASliceParameterBufferMPEG2* slice = &pic->slices[i];
      size_t offset = slice->slice_data_offset;
      if (offset > size || slice->slice_data_size > size - offset) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      VAStatus status = nv_va_bitstream_slice(&pic->hw.base.stream, bytes + offset, slice->slice_data_size, slice->slice_data_flag);
      if (status != VA_STATUS_SUCCESS) {
         return status;
      }
   }
   pic->count = 0;
   return VA_STATUS_SUCCESS;
}

static VAStatus process_buffer(nv_va_context* ctx, const nv_va_buffer* buffer) {
   mpeg2_picture* pic = (mpeg2_picture*)ctx->picture;
   switch (buffer->type) {
      case VAPictureParameterBufferType:
         if (buffer->count != 1 || buffer->size != sizeof(VAPictureParameterBufferMPEG2)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return parameters(ctx, buffer->data);
      case VAIQMatrixBufferType:
         if (buffer->count != 1 || buffer->size != sizeof(VAIQMatrixBufferMPEG2)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return matrices(&pic->hw.setup, buffer->data);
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
         memcpy(pic->slices + pic->count, buffer->data, (size_t)buffer->size * buffer->count);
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
   static const uint8_t eos[16] = {0, 0, 1, 0xb7, 0, 0, 0, 0, 0, 0, 1, 0xb7, 0, 0, 0, 0};
   mpeg2_picture* pic = (mpeg2_picture*)ctx->picture;
   if (!pic->have_params || pic->count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   nv_bitstream* stream = &pic->hw.base.stream;
   VAStatus status = nv_va_bitstream_finish(stream, eos, sizeof eos);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   /* Check only complete slices. A fragment can split the start code. */
   for (size_t i = 0; i < stream->count; ++i) {
      const uint8_t* s = stream->data + stream->offsets[i];
      if (stream->offsets[i + 1] - stream->offsets[i] <= 4 || s[0] || s[1] || s[2] != 1 || !s[3] || s[3] > 0xaf) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
   }
   pic->hw.setup.slice_count = stream->count;
   pic->hw.setup.stream_len = stream->size;
   return VA_STATUS_SUCCESS;
}

static void release(nv_va_context* ctx, bool submitted) {
   mpeg2_picture* pic = (mpeg2_picture*)ctx->picture;
   if (submitted) {
      mpeg2_state* state = ctx->state;
      memcpy(state->intra, pic->hw.setup.quant_mat_8x8intra, 64);
      memcpy(state->non_intra, pic->hw.setup.quant_mat_8x8nonintra, 64);
      state->initialised = true;
      state->first_structure = pic->hw.base.part == NV_FIRST_FIELD ? pic->hw.setup.picture_structure : 0;
      state->first_type = pic->hw.setup.picture_coding_type;
   }
   free(pic->slices);
}

const nv_va_codec_ops nv_va_mpeg2_ops = {
    .state_size = sizeof(mpeg2_state),
    .picture_size = sizeof(mpeg2_picture),
    .surface_attributes = nv_va_nv12_attributes,
    .begin = begin,
    .process_buffer = process_buffer,
    .finish = finish,
    .release = release,
};
