#include <drm_fourcc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "decode/vp8.h"
#include "driver.h"
#include "nvdec/vp8_nvdec.h"
#include "video/vp8.h"

#define CHECK(cond)                                                        \
   do {                                                                    \
      if (!(cond)) {                                                       \
         fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
         exit(EXIT_FAILURE);                                               \
      }                                                                    \
   } while (0)

static VAStatus send_buffer(nv_va_context* ctx, VABufferType type, void* data, uint32_t size, uint32_t count) {
   nv_va_buffer buffer = {.type = type, .data = data, .size = size, .count = count};
   return ctx->codec->process_buffer(ctx, &buffer);
}

static void release_picture(nv_picture* pic) {
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      surface_unref(pic->refs[i]);
   }
   free(pic->stream.data);
   free(pic->stream.offsets);
   free(pic);
}

static VASliceParameterBufferVP8 valid_slice(uint32_t bytes, uint32_t partitions) {
   (void)partitions;
   VASliceParameterBufferVP8 slice = {
       .slice_data_size = bytes,
       .slice_data_offset = 4,
       .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
       .macroblock_offset = 12,
       .num_of_partitions = 2,
   };
   uint32_t first = 40;
   slice.partition_size[0] = first - 2;
   slice.partition_size[1] = bytes - first;
   return slice;
}

static void check_keyframe(nv_driver* drv, VASurfaceID target_id, uint32_t width, uint32_t height) {
   nv_va_context ctx = {.config.desc.profile = VAProfileVP8Version0_3, .drv = drv, .codec = &nv_va_vp8_ops, .width = 640, .height = 368};
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target_id);
   CHECK(ctx.picture->target && ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);

   VAPictureParameterBufferVP8 params = {
       .frame_width = width,
       .frame_height = height,
       .last_ref_frame = VA_INVALID_SURFACE,
       .golden_ref_frame = VA_INVALID_SURFACE,
       .alt_ref_frame = VA_INVALID_SURFACE,
       .out_of_loop_frame = VA_INVALID_SURFACE,
   };
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   const nv_picture_vp8* hw = (const nv_picture_vp8*)ctx.picture;
   uint32_t coded_width = (width + 15u) & ~15u, coded_height = (height + 15u) & ~15u;
   CHECK(ctx.picture->coded.width == width && ctx.picture->coded.height == height);
   CHECK(hw->setup.FrameWidth == coded_width && hw->setup.FrameHeight == coded_height);
   CHECK(hw->setup.keyFrame && !hw->setup.version && hw->setup.HistBufferSize == coded_width / 8);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);

   VAProbabilityDataBufferVP8 prob = {0};
   CHECK(send_buffer(&ctx, VAProbabilityBufferType, &prob, sizeof prob, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAProbabilityBufferType, &prob, sizeof prob, 1) == VA_STATUS_ERROR_INVALID_BUFFER);
   VAIQMatrixBufferVP8 iq = {0};
   CHECK(send_buffer(&ctx, VAIQMatrixBufferType, &iq, sizeof iq, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAIQMatrixBufferType, &iq, sizeof iq, 1) == VA_STATUS_ERROR_INVALID_BUFFER);

   uint8_t data[128] = {0};
   data[4] = 0x9d;
   VASliceParameterBufferVP8 slice = valid_slice(100, 2);
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   CHECK(hw->setup.firstPartSize == 40 && hw->setup.VLDBufferSize == 110);
   CHECK(ctx.picture->stream.size == 110 && ctx.picture->stream.count == 1);
   CHECK(ctx.picture->stream.offsets[0] == 0 && ctx.picture->stream.offsets[1] == 100);
   CHECK(ctx.picture->stream.data[0] == 0x9d && ctx.picture->stream.data[100] == 0);
   CHECK(!memcmp(ctx.picture->stream.data + 100, (uint8_t[10]){0}, 10));
   ctx.codec->release(&ctx, false);
   release_picture(ctx.picture);
}

static void check_inter(nv_driver* drv, VASurfaceID target_id, VASurfaceID last, VASurfaceID golden, VASurfaceID alt) {
   nv_va_context ctx = {.config.desc.profile = VAProfileVP8Version0_3, .drv = drv, .codec = &nv_va_vp8_ops, .width = 640, .height = 368};
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target_id);
   CHECK(ctx.picture->target && ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);

   VAPictureParameterBufferVP8 params = {
       .frame_width = 640,
       .frame_height = 360,
       .last_ref_frame = last,
       .golden_ref_frame = golden,
       .alt_ref_frame = alt,
       .pic_fields.bits.key_frame = 1,
   };
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   nv_picture_vp8* hw = (nv_picture_vp8*)ctx.picture;
   CHECK(!hw->setup.keyFrame && ctx.picture->coded.width == 640);
   CHECK(ctx.picture->refs[VP8_REF_LAST] && ctx.picture->refs[VP8_REF_GOLDEN] && ctx.picture->refs[VP8_REF_ALTREF]);
   CHECK(ctx.picture->refs[VP8_REF_LAST] != ctx.picture->refs[VP8_REF_ALTREF]);

   uint8_t data[128] = {0};
   VASliceParameterBufferVP8 slice = valid_slice(100, 2);
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   CHECK(hw->setup.firstPartSize == 40 && hw->setup.VLDBufferSize == 103);
   CHECK(ctx.picture->stream.size == 103 && ctx.picture->stream.data[100] == 0);
   CHECK(!memcmp(ctx.picture->stream.data + 100, (uint8_t[3]){0}, 3));
   ctx.codec->release(&ctx, false);
   release_picture(ctx.picture);
}

int32_t main(void) {
   rm_device dev = {0};
   dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12);
   nv_driver drv = {.rm = &dev};
   drv.profiles.hardware.codecs[NV_DECODE_CODEC_VP8] = (nv_decode_codec_caps){
       .supported = true, .max_width = 640, .max_height = 368, .max_surface_width = 640, .max_surface_height = 448,
   };
   drv.profiles.frontend[NV_DECODE_CODEC_VP8] = &nv_va_vp8_ops;
   drv.profiles.backend[NV_DECODE_CODEC_VP8] = &nv_vp8_nvdec_ops;
   VASurfaceID ids[4];
   CHECK(!nv_va_surface_pool_init(&drv.surfaces, &drv));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420, 640, 448, nullptr, 0, 4, ids));

   /* Validation of the picture parameter buffer. */
   nv_va_context ctx = {.config.desc.profile = VAProfileVP8Version0_3, .drv = &drv, .codec = &nv_va_vp8_ops, .width = 640, .height = 368};
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[3]);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   VAPictureParameterBufferVP8 params = {.frame_width = 640, .frame_height = 360};
   params.pic_fields.bits.version = 4;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   params.pic_fields.bits.version = 0;
   params.frame_width = 0;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   params.frame_width = 640;
   params.frame_height = 448;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   params.frame_height = 360;
   params.pic_fields.bits.key_frame = 1;
   params.last_ref_frame = VA_INVALID_SURFACE;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   params.last_ref_frame = ids[3];
   params.golden_ref_frame = ids[0];
   params.alt_ref_frame = ids[1];
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   params.last_ref_frame = ids[0];
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   release_picture(ctx.picture);

   /* Slice partition metadata and data bounds. */
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[3]);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   params = (VAPictureParameterBufferVP8){.frame_width = 640, .frame_height = 360};
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   VASliceParameterBufferVP8 slice = valid_slice(100, 2);
   slice.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   slice = valid_slice(100, 2);
   slice.num_of_partitions = 4;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   slice = valid_slice(100, 2);
   slice.partition_size[1] = 59;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   slice = valid_slice(100, 2);
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   uint8_t data[256] = {0};
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, 101, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_SUCCESS);
   release_picture(ctx.picture);

   /* Multi-partition table bytes are included in the slice extent. */
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[3]);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   slice = valid_slice(133, 3);
   slice.num_of_partitions = 3;
   slice.partition_size[1] = 30;
   slice.partition_size[2] = 60;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   release_picture(ctx.picture);

   check_keyframe(&drv, ids[3], 640, 360);
   check_keyframe(&drv, ids[3], 398, 258);
   check_inter(&drv, ids[3], ids[0], ids[1], ids[2]);

   /* Chromium sends the full frame size as slice_data_size together with a
    * non-zero slice_data_offset pointing at the first partition. */
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[3]);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   slice = valid_slice(100, 2);
   slice.slice_data_size += slice.slice_data_offset;
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, 128, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   CHECK(ctx.picture->stream.size == 110);
   ctx.codec->release(&ctx, false);
   release_picture(ctx.picture);
   nv_va_surface_pool_fini(&drv.surfaces);
   return 0;
}
