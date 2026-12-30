#include "vp9.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <string.h>

#include "bitreader.h"
#include "bitstream.h"
#include "driver.h"
#include "drm/layout.h"
#include "video/vp9.h"

typedef struct vp9_picture {
   nv_picture_vp9 hw;
   VADecPictureParameterBufferVP9 params;
   VASliceParameterBufferVP9 slice;
   bool have_params, have_slice, have_data;
} vp9_picture;

/* VP9 signed literals store the magnitude first and the sign bit last. */
static int32_t read_signed(nv_bitreader* b, uint32_t count) {
   int32_t value = (int32_t)nv_bitreader_read(b, count);
   return nv_bitreader_read(b, 1) ? -value : value;
}

static uint32_t read_012(nv_bitreader* b) {
   return nv_bitreader_read(b, 1) ? 1u + nv_bitreader_read(b, 1) : 0u;
}

static VAStatus read_color_config(nv_bitreader* b, uint32_t profile, uint8_t* bit_depth) {
   uint8_t depth = 8;
   if (profile >= 2) {
      depth = nv_bitreader_read(b, 1) ? 12 : 10;
   }
   uint32_t color_space = nv_bitreader_read(b, 3);
   if (color_space == 7) {
      /* Profiles 0 and 2 do not code RGB. */
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   (void)nv_bitreader_read(b, 1); /* color_range */
   if (profile == 1 || profile == 3) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   *bit_depth = depth;
   return VA_STATUS_SUCCESS;
}

static VAStatus vp9_surface_attributes(const nv_decode_codec_caps* caps, VASurfaceAttrib* attrs, uint32_t* count) {
   VASurfaceAttrib supported[5];
   uint32_t required = 0;
   const struct {
      uint32_t va_fourcc;
      bool enabled;
   } formats[] = {
       {VA_FOURCC_NV12, true},
       {VA_FOURCC_P010, caps->max_bit_depth >= 10},
       {VA_FOURCC_P012, caps->max_bit_depth >= 12},
   };
   for (uint32_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
      if (formats[i].enabled) {
         supported[required++] = (VASurfaceAttrib){
             .type = VASurfaceAttribPixelFormat,
             .flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
             .value = {VAGenericValueTypeInteger, {.i = (int32_t)formats[i].va_fourcc}},
         };
      }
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

static VAStatus parameters(nv_va_context* ctx, const VADecPictureParameterBufferVP9* va) {
   vp9_picture* adapter = (vp9_picture*)ctx->picture;
   nv_picture_vp9* pic = &adapter->hw;
   const typeof(va->pic_fields.bits) flags = va->pic_fields.bits;
   uint32_t width = va->frame_width, height = va->frame_height;
   uint32_t depth = va->bit_depth;
   if (adapter->have_params || !width || !height || width > ctx->width || height > ctx->height) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (width > pic->base.target->width || height > pic->base.target->height) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   if (va->profile != 0 && va->profile != 2) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   if (((ctx->config.desc.profile == VAProfileVP9Profile0) && va->profile != 0) ||
       ((ctx->config.desc.profile == VAProfileVP9Profile2) && va->profile != 2)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if ((va->profile == 0 && depth != 8) || (va->profile == 2 && depth != 10 && depth != 12)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const nv_decode_codec_caps* caps = &ctx->drv->profiles.hardware.codecs[ctx->config.desc.codec];
   if (depth > caps->max_bit_depth) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   if (!flags.subsampling_x || !flags.subsampling_y) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   uint32_t fourcc = nv_fourcc_for_420_depth((uint8_t)depth);
   if (pic->base.target->fourcc != fourcc) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   pic->base.coded = (nv_dimensions){width, height};
   pic->profile = va->profile;
   pic->bit_depth = (uint8_t)depth;

   bool key = !flags.frame_type;
   bool intra = key || flags.intra_only;
   if (!intra) {
      const uint32_t indices[] = {flags.last_ref_frame, flags.golden_ref_frame, flags.alt_ref_frame};
      nv_surface* refs[3];
      for (uint32_t i = 0; i < 3; ++i) {
         refs[i] = nv_va_reference(ctx, va->reference_frames[indices[i]], fourcc);
      }
      if (!refs[0] || !refs[1] || !refs[2]) {
         for (uint32_t i = 0; i < 3; ++i) {
            surface_unref(refs[i]);
         }
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      for (uint32_t i = 0; i < 3; ++i) {
         pic->base.refs[i] = refs[i];
      }
   }
   adapter->params = *va;
   adapter->have_params = true;
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_parameter(vp9_picture* pic, const VASliceParameterBufferVP9* slice) {
   if (!pic->have_params || pic->have_slice || !slice->slice_data_size) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (slice->slice_data_flag != VA_SLICE_DATA_FLAG_ALL) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   pic->slice = *slice;
   pic->have_slice = true;
   return VA_STATUS_SUCCESS;
}

static VAStatus slice_data(vp9_picture* pic, const uint8_t* data, size_t size) {
   nv_bitstream* stream = &pic->hw.base.stream;
   if (!pic->have_slice || pic->have_data) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const VASliceParameterBufferVP9* slice = &pic->slice;
   if (slice->slice_data_offset > size || slice->slice_data_size > size - slice->slice_data_offset) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   pic->have_data = true;
   return nv_va_bitstream_slice(stream, data + slice->slice_data_offset, slice->slice_data_size, VA_SLICE_DATA_FLAG_ALL);
}

static VAStatus parse_frame(vp9_picture* adapter, nv_picture_vp9* pic) {
   const VADecPictureParameterBufferVP9* va = &adapter->params;
   const uint8_t* data = pic->base.stream.data;
   size_t size = pic->base.stream.size;
   nv_bitreader b;
   nv_bitreader_init(&b, data, size);
   if (nv_bitreader_read(&b, 2) != 2) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t profile = nv_bitreader_read(&b, 1) | (nv_bitreader_read(&b, 1) << 1);
   if (profile == 3) {
      (void)nv_bitreader_read(&b, 1);
   }
   if (profile != 0 && profile != 2) {
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   if (profile != va->profile) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (nv_bitreader_read(&b, 1)) {
      /* FFmpeg expands show_existing_frame before calling the hardware path. */
      return VA_STATUS_ERROR_UNIMPLEMENTED;
   }
   bool key = !nv_bitreader_read(&b, 1);
   bool show = nv_bitreader_read(&b, 1);
   bool error_res = nv_bitreader_read(&b, 1);
   bool intra_only = false;
   uint32_t reset_ctx = 0;
   uint32_t width = 0, height = 0;
   uint8_t depth = 0;
   uint8_t refresh_flags = 0;
   uint8_t ref_idx[3] = {0}, sign_bias[3] = {0};
   bool high_precision_mv = false;
   uint8_t interp = 1;
   uint32_t raw_context_idx = 0;
   bool refresh_context = false, parallel = false;

   if (key) {
      if (nv_bitreader_read(&b, 24) != 0x498342) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      VAStatus status = read_color_config(&b, profile, &depth);
      if (status != VA_STATUS_SUCCESS) {
         return status;
      }
      width = nv_bitreader_read(&b, 16) + 1;
      height = nv_bitreader_read(&b, 16) + 1;
      if (nv_bitreader_read(&b, 1)) {
         (void)nv_bitreader_read(&b, 16);
         (void)nv_bitreader_read(&b, 16);
      }
      refresh_flags = 0xff;
   } else {
      intra_only = show ? false : nv_bitreader_read(&b, 1);
      reset_ctx = error_res ? 0 : nv_bitreader_read(&b, 2);
      if (intra_only) {
         if (nv_bitreader_read(&b, 24) != 0x498342) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
         if (profile > 0) {
            VAStatus status = read_color_config(&b, profile, &depth);
            if (status != VA_STATUS_SUCCESS) {
               return status;
            }
         } else {
            depth = 8;
         }
         refresh_flags = (uint8_t)nv_bitreader_read(&b, 8);
         width = nv_bitreader_read(&b, 16) + 1;
         height = nv_bitreader_read(&b, 16) + 1;
         if (nv_bitreader_read(&b, 1)) {
            (void)nv_bitreader_read(&b, 16);
            (void)nv_bitreader_read(&b, 16);
         }
      } else {
         refresh_flags = (uint8_t)nv_bitreader_read(&b, 8);
         for (uint32_t i = 0; i < 3; ++i) {
            ref_idx[i] = (uint8_t)nv_bitreader_read(&b, 3);
            uint8_t bias = (uint8_t)nv_bitreader_read(&b, 1);
            sign_bias[i] = error_res ? 0 : bias;
         }
         bool found_ref = false;
         for (uint32_t i = 0; i < 3 && !found_ref; ++i) {
            found_ref = nv_bitreader_read(&b, 1) != 0;
         }
         if (found_ref) {
            width = va->frame_width;
            height = va->frame_height;
         } else {
            width = nv_bitreader_read(&b, 16) + 1;
            height = nv_bitreader_read(&b, 16) + 1;
         }
         if (nv_bitreader_read(&b, 1)) {
            (void)nv_bitreader_read(&b, 16);
            (void)nv_bitreader_read(&b, 16);
         }
         high_precision_mv = nv_bitreader_read(&b, 1) != 0;
         if (nv_bitreader_read(&b, 1)) {
            interp = 4;
         } else {
            interp = (uint8_t)nv_bitreader_read(&b, 2);
         }
      }
   }
   if (error_res) {
      refresh_context = false;
      parallel = true;
   } else {
      refresh_context = nv_bitreader_read(&b, 1) != 0;
      parallel = nv_bitreader_read(&b, 1) != 0;
   }
   raw_context_idx = nv_bitreader_read(&b, 2);
   if (key || intra_only) {
      depth = depth ? depth : 8;
   } else {
      depth = (uint8_t)va->bit_depth;
   }
   if (depth != va->bit_depth) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }

   uint8_t lf_level = (uint8_t)nv_bitreader_read(&b, 6);
   uint8_t sharpness = (uint8_t)nv_bitreader_read(&b, 3);
   bool lf_enabled = nv_bitreader_read(&b, 1) != 0;
   bool lf_updated = false;
   uint8_t lf_ref_update[4] = {0}, lf_mode_update[2] = {0};
   int8_t lf_ref_delta[4] = {0}, lf_mode_delta[2] = {0};
   if (lf_enabled) {
      lf_updated = nv_bitreader_read(&b, 1) != 0;
      if (lf_updated) {
         for (uint32_t i = 0; i < 4; ++i) {
            if (nv_bitreader_read(&b, 1)) {
               lf_ref_update[i] = 1;
               lf_ref_delta[i] = (int8_t)read_signed(&b, 6);
            }
         }
         for (uint32_t i = 0; i < 2; ++i) {
            if (nv_bitreader_read(&b, 1)) {
               lf_mode_update[i] = 1;
               lf_mode_delta[i] = (int8_t)read_signed(&b, 6);
            }
         }
      }
   }
   uint32_t base_q = nv_bitreader_read(&b, 8);
   int32_t ydc = nv_bitreader_read(&b, 1) ? read_signed(&b, 4) : 0;
   int32_t uvdc = nv_bitreader_read(&b, 1) ? read_signed(&b, 4) : 0;
   int32_t uvac = nv_bitreader_read(&b, 1) ? read_signed(&b, 4) : 0;
   bool lossless = base_q == 0 && ydc == 0 && uvdc == 0 && uvac == 0;

   bool seg_enabled = nv_bitreader_read(&b, 1) != 0;
   bool seg_update_map = false, seg_temporal = false, seg_update_data = false, seg_abs = false;
   uint8_t seg_tree[7], seg_pred[3];
   memset(seg_tree, 255, sizeof seg_tree);
   memset(seg_pred, 255, sizeof seg_pred);
   uint8_t seg_enable[8][4];
   int16_t seg_data[8][4];
   memset(seg_enable, 0, sizeof seg_enable);
   memset(seg_data, 0, sizeof seg_data);
   if (seg_enabled) {
      seg_update_map = nv_bitreader_read(&b, 1) != 0;
      if (seg_update_map) {
         for (uint32_t i = 0; i < 7; ++i) {
            seg_tree[i] = nv_bitreader_read(&b, 1) ? (uint8_t)nv_bitreader_read(&b, 8) : 255;
         }
         seg_temporal = nv_bitreader_read(&b, 1) != 0;
         if (seg_temporal) {
            for (uint32_t i = 0; i < 3; ++i) {
               seg_pred[i] = nv_bitreader_read(&b, 1) ? (uint8_t)nv_bitreader_read(&b, 8) : 255;
            }
         }
      }
      seg_update_data = nv_bitreader_read(&b, 1) != 0;
      if (seg_update_data) {
         seg_abs = nv_bitreader_read(&b, 1) != 0;
         for (uint32_t i = 0; i < 8; ++i) {
            if ((seg_enable[i][0] = nv_bitreader_read(&b, 1) != 0)) {
               seg_data[i][0] = (int16_t)read_signed(&b, 8);
            }
            if ((seg_enable[i][1] = nv_bitreader_read(&b, 1) != 0)) {
               seg_data[i][1] = (int16_t)read_signed(&b, 6);
            }
            if ((seg_enable[i][2] = nv_bitreader_read(&b, 1) != 0)) {
               seg_data[i][2] = (int16_t)nv_bitreader_read(&b, 2);
            }
            seg_enable[i][3] = nv_bitreader_read(&b, 1) != 0;
            seg_data[i][3] = 0;
         }
      }
   }

   uint32_t sb_cols = (width + 63) / 64;
   uint32_t sb_rows = (height + 63) / 64;
   uint32_t min_log2 = 0;
   while ((64u << min_log2) < sb_cols) {
      ++min_log2;
   }
   uint32_t max_log2 = 0;
   while ((sb_cols >> max_log2) >= 4) {
      ++max_log2;
   }
   max_log2 = max_log2 ? max_log2 - 1 : 0;
   uint32_t log2_cols = min_log2;
   while (log2_cols < max_log2 && nv_bitreader_read(&b, 1)) {
      ++log2_cols;
   }
   uint32_t log2_rows = read_012(&b);
   uint32_t first_partition = nv_bitreader_read(&b, 16);
   size_t header_bytes = (b.pos + 7) / 8;
   if (b.failed || log2_cols > 6 || log2_rows > 2 || header_bytes > size || first_partition > size - header_bytes || !first_partition ||
       first_partition > UINT32_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   size_t tile_offset = header_bytes + first_partition;
   if (tile_offset >= size) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   uint32_t cols = 1u << log2_cols, rows = 1u << log2_rows;
   if (cols > sb_cols || rows > sb_rows) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const uint8_t* payload = data + tile_offset;
   size_t remaining = size - tile_offset;
   for (uint32_t i = 1; i < rows * cols; ++i) {
      if (remaining < 4) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      uint32_t count = ((uint32_t)payload[0] << 24) | ((uint32_t)payload[1] << 16) | ((uint32_t)payload[2] << 8) | payload[3];
      payload += 4;
      remaining -= 4;
      if (!count || count > remaining) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
      payload += count;
      remaining -= count;
   }
   if (!remaining) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (width != va->frame_width || height != va->frame_height || log2_cols != va->log2_tile_columns || log2_rows != va->log2_tile_rows ||
       header_bytes != va->frame_header_length_in_bytes || first_partition != va->first_partition_size) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   const typeof(va->pic_fields.bits) flags = va->pic_fields.bits;
   if ((!flags.frame_type) != key || flags.intra_only != intra_only || flags.show_frame != show ||
       flags.error_resilient_mode != error_res || flags.frame_parallel_decoding_mode != parallel ||
       flags.refresh_frame_context != refresh_context || flags.frame_context_idx != ((key || intra_only) ? 0u : raw_context_idx) ||
       flags.lossless_flag != lossless || flags.segmentation_enabled != seg_enabled) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (!key && !intra_only) {
      const uint32_t indices[] = {flags.last_ref_frame, flags.golden_ref_frame, flags.alt_ref_frame};
      const uint32_t biases[] = {flags.last_ref_frame_sign_bias, flags.golden_ref_frame_sign_bias, flags.alt_ref_frame_sign_bias};
      for (uint32_t i = 0; i < 3; ++i) {
         if (indices[i] != ref_idx[i] || biases[i] != sign_bias[i]) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
         }
      }
      if (flags.allow_high_precision_mv != high_precision_mv) {
         return VA_STATUS_ERROR_INVALID_PARAMETER;
      }
   }

   pic->key_frame = key;
   pic->intra_only = intra_only;
   pic->show_frame = show;
   pic->error_resilient = error_res;
   pic->refresh_frame_context = refresh_context;
   pic->frame_parallel_decoding = parallel;
   pic->frame_context_idx = (uint8_t)raw_context_idx;
   pic->reset_frame_context = (uint8_t)reset_ctx;
   pic->refresh_frame_flags = refresh_flags;
   memcpy(pic->ref_idx, ref_idx, sizeof ref_idx);
   memcpy(pic->sign_bias, sign_bias, sizeof sign_bias);
   pic->seg_enabled = seg_enabled;
   pic->seg_update_map = seg_update_map;
   pic->seg_temporal_update = seg_temporal;
   pic->seg_update_data = seg_update_data;
   pic->seg_absolute = seg_abs;
   memcpy(pic->seg_tree_probs, seg_tree, sizeof seg_tree);
   memcpy(pic->seg_pred_probs, seg_pred, sizeof seg_pred);
   memcpy(pic->seg_feature_enable, seg_enable, sizeof seg_enable);
   memcpy(pic->seg_feature_data, seg_data, sizeof seg_data);
   pic->lf_delta_enabled = lf_enabled;
   pic->lf_delta_updated = lf_updated;
   memcpy(pic->lf_ref_update, lf_ref_update, sizeof lf_ref_update);
   memcpy(pic->lf_mode_update, lf_mode_update, sizeof lf_mode_update);
   memcpy(pic->lf_ref_delta, lf_ref_delta, sizeof lf_ref_delta);
   memcpy(pic->lf_mode_delta, lf_mode_delta, sizeof lf_mode_delta);
   pic->header_size = (uint32_t)header_bytes;
   pic->first_partition_size = first_partition;
   pic->tile_offset = (uint32_t)tile_offset;
   pic->frame_size = (uint32_t)size;
   pic->bit_depth = depth;
   pic->setup = (nvdec_vp9_pic_s){
       .stream_len = (uint32_t)size,
       .width = (uint16_t)width,
       .height = (uint16_t)height,
       .keyFrame = key,
       .intraOnly = intra_only,
       .errorResilient = error_res,
       .allow_high_precision_mv = (char)high_precision_mv,
       .mcomp_filter_type = (char)interp,
       .log2_tile_columns = (char)log2_cols,
       .log2_tile_rows = (char)log2_rows,
       .loopFilterLevel = (char)lf_level,
       .loopFilterSharpness = (char)sharpness,
       .qpYAc = (uint8_t)base_q,
       .qpYDc = (char)ydc,
       .qpChAc = (char)uvac,
       .qpChDc = (char)uvdc,
       .lossless = (char)lossless,
       .modeRefLfEnabled = (char)lf_enabled,
       .refFrameSignBias = {0, sign_bias[0], sign_bias[1], sign_bias[2]},
       .v1 = {.bit_depth = depth},
   };
   return VA_STATUS_SUCCESS;
}

static VAStatus process_buffer(nv_va_context* ctx, const nv_va_buffer* buffer) {
   vp9_picture* pic = (vp9_picture*)ctx->picture;
   switch (buffer->type) {
      case VAPictureParameterBufferType:
         if (buffer->size != sizeof(VADecPictureParameterBufferVP9) || buffer->count != 1) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
         }
         return parameters(ctx, buffer->data);
      case VASliceParameterBufferType:
         if (buffer->size != sizeof(VASliceParameterBufferVP9) || buffer->count != 1) {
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
   vp9_picture* adapter = (vp9_picture*)ctx->picture;
   nv_picture_vp9* pic = &adapter->hw;
   if (!adapter->have_params || !adapter->have_slice || !adapter->have_data) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   VAStatus status = nv_va_bitstream_finish(&pic->base.stream, nullptr, 0);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   if (pic->base.stream.size != adapter->slice.slice_data_size || pic->base.stream.size > UINT32_MAX) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   return parse_frame(adapter, pic);
}

static void release(nv_va_context* ctx, bool submitted) {
   (void)ctx;
   (void)submitted;
}

const nv_va_codec_ops nv_va_vp9_ops = {
    .picture_size = sizeof(vp9_picture),
    .variable_reference_size = true,
    .surface_attributes = vp9_surface_attributes,
    .begin = begin,
    .process_buffer = process_buffer,
    .finish = finish,
    .release = release,
};
