#include "vp8.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <string.h>

#include "bitstream.h"
#include "driver.h"
#include "video/vp8.h"

enum { VP8_KEYFRAME_CHUNK = 10, VP8_INTERFRAME_CHUNK = 3 };

typedef struct vp8_picture {
   nv_picture_vp8 hw;
   VASliceParameterBufferVP8 slice;
   uint32_t first_part_size;
   uint32_t slice_size;
   bool have_params, have_slice, have_data, have_prob, have_iq;
} vp8_picture;

static VAStatus begin(nv_va_context* ctx) {
   return ctx->picture->target->fourcc == DRM_FORMAT_NV12 ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SURFACE;
}

static VAStatus parameters(nv_va_context* ctx, const VAPictureParameterBufferVP8* va) {
   vp8_picture* adapter = (vp8_picture*)ctx->picture;
   nv_picture_vp8* pic = &adapter->hw;
   const typeof(va->pic_fields.bits) bits = va->pic_fields.bits;
   uint32_t width = va->frame_width, height = va->frame_height;
   if (adapter->have_params || !width || !height || width > ctx->width || height > ctx->height || width > UINT16_MAX || height > UINT16_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (width > pic->base.target->width || height > pic->base.target->height) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   if (bits.version > 3) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   /* VA names the field after the inter-frame bit: zero selects a key frame. */
   bool key = !bits.key_frame;
   pic->base.coded = (nv_dimensions){width, height};

   if (!key) {
      nv_surface* refs[] = {
          nv_va_nv12_reference(ctx, va->last_ref_frame),
          nv_va_nv12_reference(ctx, va->golden_ref_frame),
          nv_va_nv12_reference(ctx, va->alt_ref_frame),
      };
      if (!refs[0] || !refs[1] || !refs[2]) {
         for (uint32_t i = 0; i < sizeof refs / sizeof *refs; ++i) {
            surface_unref(refs[i]);
         }
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      pic->base.refs[VP8_REF_LAST] = refs[0];
      pic->base.refs[VP8_REF_GOLDEN] = refs[1];
      pic->base.refs[VP8_REF_ALTREF] = refs[2];
   }

   /* NVDEC parses the compressed frame header from the first partition. */
   uint32_t frame_width = (width + 15u) & ~15u;
   uint32_t frame_height = (height + 15u) & ~15u;
   pic->setup = (nvdec_vp8_pic_s){
       .FrameWidth = (uint16_t)frame_width,
       .FrameHeight = (uint16_t)frame_height,
       .keyFrame = key,
       .version = bits.version,
       .errorConcealOn = 1,
       .HistBufferSize = frame_width / 8,
       .current_output_memory_layout = 0,
       .segmentation_feature_data_update = bits.segmentation_enabled && bits.update_segment_feature_data,
   };
   adapter->have_params = true;
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_parameter(vp8_picture* pic, const VASliceParameterBufferVP8* slice) {
   if (!pic->have_params || pic->have_slice || slice->slice_data_flag != VA_SLICE_DATA_FLAG_ALL || !slice->slice_data_size) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (slice->num_of_partitions != 2 && slice->num_of_partitions != 3 && slice->num_of_partitions != 5 && slice->num_of_partitions != 9) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint64_t macroblock_bytes = ((uint64_t)slice->macroblock_offset + 7) / 8;
   uint64_t first = (uint64_t)slice->partition_size[0] + macroblock_bytes;
   if (!slice->partition_size[0] || macroblock_bytes > slice->slice_data_size || first > slice->slice_data_size || first > UINT32_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   /* The single token partition follows the control partition directly. */
   uint64_t size = first;
   if (slice->num_of_partitions > 2) {
      size += 3ull * (slice->num_of_partitions - 2);
   }
   for (uint32_t i = 1; i < slice->num_of_partitions; ++i) {
      size += slice->partition_size[i];
   }
   /* Some clients, including Chromium, keep the full frame size in
    * slice_data_size while pointing slice_data_offset at the first partition.
    * Accept both that form and a length relative to the offset. */
   if (size != slice->slice_data_size) {
      if (!slice->slice_data_offset || slice->slice_data_size < slice->slice_data_offset ||
          size != slice->slice_data_size - slice->slice_data_offset) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
   }
   pic->slice = *slice;
   pic->first_part_size = (uint32_t)first;
   pic->slice_size = (uint32_t)size;
   pic->have_slice = true;
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_data(vp8_picture* pic, const uint8_t* data, size_t size) {
   nv_bitstream* stream = &pic->hw.base.stream;
   if (!pic->have_slice || pic->have_data) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const VASliceParameterBufferVP8* slice = &pic->slice;
   if (slice->slice_data_offset > size || pic->slice_size > size - slice->slice_data_offset) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   pic->have_data = true;
   return nv_va_bitstream_slice(stream, data + slice->slice_data_offset, pic->slice_size, VA_SLICE_DATA_FLAG_ALL);
}

static VAStatus process_buffer(nv_va_context* ctx, const nv_va_buffer* buffer) {
   vp8_picture* pic = (vp8_picture*)ctx->picture;
   switch (buffer->type) {
      case VAPictureParameterBufferType:
         if (buffer->size != sizeof(VAPictureParameterBufferVP8) || buffer->count != 1) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return parameters(ctx, buffer->data);
      case VAProbabilityBufferType:
         if (buffer->size != sizeof(VAProbabilityDataBufferVP8) || buffer->count != 1 || pic->have_prob) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         /* NVDEC updates its probability context from the compressed header. */
         pic->have_prob = true;
         return VA_STATUS_SUCCESS;
      case VAIQMatrixBufferType:
         if (buffer->size != sizeof(VAIQMatrixBufferVP8) || buffer->count != 1 || pic->have_iq) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         /* Quantizers are parsed from the compressed frame header. */
         pic->have_iq = true;
         return VA_STATUS_SUCCESS;
      case VASliceParameterBufferType:
         if (buffer->size != sizeof(VASliceParameterBufferVP8) || buffer->count != 1) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return slice_parameter(pic, buffer->data);
      case VASliceDataBufferType:
         return slice_data(pic, buffer->data, (size_t)buffer->size * buffer->count);
      default:
         return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
   }
}

static VAStatus finish(nv_va_context* ctx) {
   static const uint8_t padding[VP8_KEYFRAME_CHUNK] = {0};
   vp8_picture* pic = (vp8_picture*)ctx->picture;
   if (!pic->have_params || !pic->have_slice || !pic->have_data) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t chunk = pic->hw.setup.keyFrame ? VP8_KEYFRAME_CHUNK : VP8_INTERFRAME_CHUNK;
   VAStatus status = nv_va_bitstream_finish(&ctx->picture->stream, padding, chunk);
   if (status == VA_STATUS_SUCCESS) {
      pic->hw.setup.firstPartSize = pic->first_part_size;
      pic->hw.setup.VLDBufferSize = (uint32_t)ctx->picture->stream.size;
   }
   return status;
}

static void release(nv_va_context* ctx, bool submitted) {
   (void)ctx;
   (void)submitted;
}

const nv_va_codec_ops nv_va_vp8_ops = {
    .picture_size = sizeof(vp8_picture),
    .surface_attributes = nv_va_nv12_attributes,
    .begin = begin,
    .process_buffer = process_buffer,
    .finish = finish,
    .release = release,
};
