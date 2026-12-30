#include "vc1.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "bitstream.h"
#include "driver.h"
#include "video/vc1.h"

/* FFmpeg's VA adapter supplies FCM as an ordinal, not the wire VLC. */
enum { VC1_PROGRESSIVE, VC1_FRAME_INTERLACE, VC1_FIELD_INTERLACE };

typedef struct vc1_picture {
   nv_picture_vc1 hw;
   VASliceParameterBufferVC1* slices;
   size_t count;
} vc1_picture;

static VAStatus begin(nv_va_context* ctx) {
   return ctx->picture->target->fourcc == DRM_FORMAT_NV12 ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SURFACE;
}

static VAStatus parameters(nv_va_context* ctx, const VAPictureParameterBufferVC1* va) {
   nv_picture_vc1* pic = (nv_picture_vc1*)ctx->picture;
   const typeof(va->sequence_fields.bits) seq = va->sequence_fields.bits;
   VAProfile profile = ctx->config.desc.profile;
   bool advanced = profile == VAProfileVC1Advanced;
   /* A Main context can also carry a Simple sequence. */
   if ((advanced && seq.profile != 3) || (profile == VAProfileVC1Main && seq.profile > 1) || (profile == VAProfileVC1Simple && seq.profile != 0)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t width = va->coded_width, height = va->coded_height;
   if (pic->base.coded.width || !width || !height || width > ctx->width || height > ctx->height) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (width > pic->base.target->width || height > pic->base.target->height) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   const typeof(va->picture_fields.bits) fields = va->picture_fields.bits;
   const typeof(va->range_mapping_fields.bits) map = va->range_mapping_fields.bits;
   if ((!advanced && (seq.interlace || map.luma_flag || map.chroma_flag)) || (!seq.interlace && fields.frame_coding_mode) ||
       fields.frame_coding_mode > VC1_FIELD_INTERLACE) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   pic->type = fields.picture_type;
   if (fields.frame_coding_mode == VC1_FIELD_INTERLACE) {
      /* ST 421 Table 105. FFmpeg repeats the current type in both
       * halves of FPTYPE, so select only the field being submitted. */
      pic->base.part = fields.is_first_field ? NV_FIRST_FIELD : NV_SECOND_FIELD;
      uint32_t flag = fields.is_first_field ? 2 : 1;
      if (fields.picture_type < FPTYPE_B_B) {
         pic->type = fields.picture_type & flag ? PTYPE_P : PTYPE_I;
      } else {
         pic->type = fields.picture_type & flag ? PTYPE_BI : PTYPE_B;
      }
   } else if (pic->type > PTYPE_SKIPPED) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   pic->base.coded = (nv_dimensions){width, height};
   /* The opening I/P pair has no past frame. Slot 1 defaults to
    * the target, which already contains the first field. */
   bool local = pic->base.part == NV_SECOND_FIELD && pic->type == PTYPE_P && va->forward_reference_picture == VA_INVALID_SURFACE;
   if (pic->type != PTYPE_I && pic->type != PTYPE_BI && !local) {
      pic->base.refs[VC1_FORWARD] = nv_va_nv12_reference(ctx, va->forward_reference_picture);
      if (!pic->base.refs[VC1_FORWARD]) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
   }

   if (pic->type == PTYPE_B) {
      pic->base.refs[VC1_BACKWARD] = nv_va_nv12_reference(ctx, va->backward_reference_picture);
      if (!pic->base.refs[VC1_BACKWARD]) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
   }

   /* NVDEC parses the picture header and compressed bitplanes itself. */
   pic->setup = (nvdec_vc1_pic_s){
       .FrameWidth = width,
       .FrameHeight = height,
       .CodedWidth = width,
       .CodedHeight = height,
       .profile = advanced ? 2 : 1, /* NVDEC groups Simple and Main together. */
       .maxbframes = advanced ? 7 : seq.max_b_frames,
       .postprocflag = va->post_processing != 0,
       .interlace = seq.interlace,
       .pulldown = seq.pulldown,
       .tfcntrflag = seq.tfcntrflag,
       .finterpflag = seq.finterpflag,
       .psf = seq.psf,
       .dquant = va->pic_quantizer_fields.bits.dquant,
       .panscan_flag = va->entrypoint_fields.bits.panscan_flag,
       .refdist_flag = va->reference_fields.bits.reference_distance_flag,
       .quantizer = va->pic_quantizer_fields.bits.quantizer,
       .extended_mv = va->mv_fields.bits.extended_mv_flag,
       .extended_dmv = va->mv_fields.bits.extended_dmv_flag,
       .rangeredfrm = va->range_reduction_frame,
       .overlap = seq.overlap,
       .vstransform = va->transform_fields.bits.variable_sized_transform_flag,
       .loopfilter = va->entrypoint_fields.bits.loopfilter,
       .fastuvmc = va->fast_uvmc_flag,
       .displayPara =
           {
               .VC1MapYFlag = map.luma_flag,
               .MapYValue = map.luma_flag ? map.luma : 0,
               .VC1MapUVFlag = map.chroma_flag,
               .MapUVValue = map.chroma_flag ? map.chroma : 0,
           },
   };
   if (!advanced) {
      /* CUVID supplies the WMV3 markers separately from the raw packet. */
      static const uint8_t prefix[4] = {0, 0, 1, 0x0d};
      static const uint8_t eos[16] = {0, 0, 1, 0x0a, 0, 0, 0, 0, 0, 0, 1, 0x0a};
      memcpy(pic->setup.prefixStartCode, prefix, sizeof prefix);
      memcpy(pic->setup.eos, eos, sizeof eos);
      pic->setup.multires = seq.multires;
      pic->setup.syncmarker = seq.syncmarker;
      pic->setup.rangered = seq.rangered;
   }
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_data(nv_va_context* ctx, const uint8_t* data, size_t size) {
   vc1_picture* pic = (vc1_picture*)ctx->picture;
   nv_bitstream* stream = &pic->hw.base.stream;
   if (!pic->count) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   for (size_t i = 0; i < pic->count; ++i) {
      const VASliceParameterBufferVC1* s = &pic->slices[i];
      size_t offset = s->slice_data_offset, len = s->slice_data_size;
      if (offset > size || !len || len > size - offset || s->macroblock_offset > 8ull * len) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      if (s->slice_data_flag != VA_SLICE_DATA_FLAG_ALL) {
         return VA_STATUS_ERROR_UNIMPLEMENTED;
      }
      /* WMV3 carries a single unescaped picture without start codes. */
      if (ctx->config.desc.profile != VAProfileVC1Advanced) {
         if (stream->count || pic->count != 1) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         pic->count = 0;
         return nv_va_bitstream_slice(stream, data + offset, len, VA_SLICE_DATA_FLAG_ALL);
      }
      /* FFmpeg can omit the Advanced Profile frame and slice markers.
       * Retain the escaped payload, including the picture header. */
      uint8_t start = pic->hw.base.part == NV_SECOND_FIELD ? 0x0c : 0x0d;
      uint8_t marker[] = {0, 0, 1, stream->count ? 0x0b : start};
      if (len >= sizeof marker && !memcmp(data + offset, marker, 3)) {
         if (data[offset + 3] != marker[3] || len == sizeof marker) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         offset += sizeof marker;
         len -= sizeof marker;
      }
      VAStatus status = nv_va_bitstream_slice(stream, marker, sizeof marker, VA_SLICE_DATA_FLAG_BEGIN);
      if (status == VA_STATUS_SUCCESS) {
         status = nv_va_bitstream_slice(stream, data + offset, len, VA_SLICE_DATA_FLAG_END);
      }
      if (status != VA_STATUS_SUCCESS) {
         return status;
      }
   }
   pic->count = 0;
   return VA_STATUS_SUCCESS;
}

static VAStatus process_buffer(nv_va_context* ctx, const nv_va_buffer* buffer) {
   vc1_picture* pic = (vc1_picture*)ctx->picture;
   switch (buffer->type) {
      case VAPictureParameterBufferType:
         if (buffer->size != sizeof(VAPictureParameterBufferVC1) || buffer->count != 1) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return parameters(ctx, buffer->data);
      case VABitPlaneBufferType:
         /* The decoded VA bitplanes are redundant with the coded slices. */
         return VA_STATUS_SUCCESS;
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
         return slice_data(ctx, buffer->data, (size_t)buffer->size * buffer->count);
      default:
         return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
   }
}

static VAStatus finish(nv_va_context* ctx) {
   static const uint8_t padding[16] = {0};
   vc1_picture* pic = (vc1_picture*)ctx->picture;
   nv_bitstream* stream = &ctx->picture->stream;
   uint32_t rows = ctx->picture->part == NV_FRAME ? 16 : 32;
   if (!ctx->picture->coded.width || pic->count || stream->count > (ctx->picture->coded.height + rows - 1) / rows) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   size_t trailer = ctx->config.desc.profile == VAProfileVC1Advanced ? sizeof padding : 0;
   VAStatus status = nv_va_bitstream_finish(stream, padding, trailer);
   if (status == VA_STATUS_SUCCESS) {
      pic->hw.setup.explicitEOSPresentFlag = 1;
      pic->hw.setup.stream_len = stream->size;
      pic->hw.setup.slice_count = stream->count;
   }
   return status;
}

static void release(nv_va_context* ctx, bool submitted) {
   (void)submitted;
   vc1_picture* pic = (vc1_picture*)ctx->picture;
   free(pic->slices);
}

const nv_va_codec_ops nv_va_vc1_ops = {
    .picture_size = sizeof(vc1_picture),
    .surface_attributes = nv_va_nv12_attributes,
    .begin = begin,
    .process_buffer = process_buffer,
    .finish = finish,
    .release = release,
};
