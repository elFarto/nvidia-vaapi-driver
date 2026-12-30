#include <drm_fourcc.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "decode/vp9.h"
#include "driver.h"
#include "nvdec/layout.h"
#include "nvdec/vp9_nvdec.h"
#include "nvdec/vp9_sequence.h"
#include "submit.h"
#include "video/vp9.h"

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
   surface_unref(pic->target);
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      surface_unref(pic->refs[i]);
   }
   free(pic->stream.data);
   free(pic->stream.offsets);
   free(pic);
}

typedef struct bit_writer {
   uint8_t data[64];
   size_t pos;
} bit_writer;

static void put_bits(bit_writer* bw, uint32_t value, uint32_t count) {
   for (uint32_t i = 0; i < count; ++i) {
      uint32_t bit = (value >> (count - 1 - i)) & 1u;
      if (bit) {
         bw->data[bw->pos >> 3] |= (uint8_t)(1u << (7 - (bw->pos & 7)));
      }
      ++bw->pos;
   }
}

/* A profile 0 or profile 2 keyframe with one partition header byte and one
 * tile byte. The frontend parser does not decode the compressed contents. */
static size_t build_key_header(bit_writer* bw, uint32_t width, uint32_t height, uint32_t depth) {
   memset(bw, 0, sizeof *bw);
   put_bits(bw, 2, 2); /* frame marker */
   put_bits(bw, 0, 1);
   put_bits(bw, depth > 8 ? 1 : 0, 1); /* profile low/high bits */
   put_bits(bw, 0, 1); /* show_existing_frame */
   put_bits(bw, 0, 1); /* frame_type bit: zero is key */
   put_bits(bw, 1, 1); /* show_frame */
   put_bits(bw, 0, 1); /* error_resilient_mode */
   put_bits(bw, 0x498342, 24);
   if (depth > 8) {
      put_bits(bw, depth == 12 ? 1 : 0, 1);
   }
   put_bits(bw, 2, 3); /* color_space: BT.709 */
   put_bits(bw, 0, 1); /* color_range */
   put_bits(bw, width - 1, 16);
   put_bits(bw, height - 1, 16);
   put_bits(bw, 0, 1); /* render_size_present */
   put_bits(bw, 1, 1); /* refresh_frame_context */
   put_bits(bw, 0, 1); /* frame_parallel_decoding_mode */
   put_bits(bw, 0, 2); /* frame_context_idx */
   put_bits(bw, 2, 6); /* loop_filter_level */
   put_bits(bw, 0, 3); /* sharpness */
   put_bits(bw, 0, 1); /* loop_filter_delta_enabled */
   put_bits(bw, 100, 8); /* base_q */
   put_bits(bw, 0, 1); put_bits(bw, 0, 1); put_bits(bw, 0, 1); /* quantizer deltas */
   put_bits(bw, 0, 1); /* segmentation_enabled */
   put_bits(bw, 0, 1); /* log2_tile_columns increment */
   put_bits(bw, 0, 1); /* log2_tile_rows low bit */
   put_bits(bw, 1, 16); /* first_partition_size */
   return (bw->pos + 7) / 8;
}

static VADecPictureParameterBufferVP9 key_params(const bit_writer* bw, size_t header_bytes, uint32_t depth) {
   VADecPictureParameterBufferVP9 params = {
       .frame_width = 640,
       .frame_height = 360,
       .filter_level = 2,
       .sharpness_level = 0,
       .log2_tile_rows = 0,
       .log2_tile_columns = 0,
       .frame_header_length_in_bytes = (uint8_t)header_bytes,
       .first_partition_size = 1,
       .profile = depth > 8 ? 2 : 0,
       .bit_depth = (uint8_t)depth,
   };
   params.pic_fields.bits.subsampling_x = 1;
   params.pic_fields.bits.subsampling_y = 1;
   params.pic_fields.bits.frame_type = 0;
   params.pic_fields.bits.show_frame = 1;
   params.pic_fields.bits.refresh_frame_context = 1;
   for (uint32_t i = 0; i < 8; ++i) {
      params.reference_frames[i] = VA_INVALID_SURFACE;
   }
   (void)bw;
   return params;
}

static void check_parse(nv_driver* drv, VASurfaceID target_id, VADecPictureParameterBufferVP9 params, uint32_t depth, uint32_t fourcc) {
   nv_va_context ctx = {
       .config.desc.profile = depth > 8 ? VAProfileVP9Profile2 : VAProfileVP9Profile0,
       .config.desc.codec = NV_DECODE_CODEC_VP9,
       .drv = drv,
       .codec = &nv_va_vp9_ops,
       .width = 640,
       .height = 368,
   };
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv->surfaces, target_id);
   CHECK(ctx.picture->target && ctx.picture->target->fourcc == fourcc);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);

   bit_writer bw;
   size_t header_bytes = build_key_header(&bw, 640, 360, depth);
   CHECK(header_bytes == params.frame_header_length_in_bytes);
   uint8_t data[80] = {0};
   memcpy(data, bw.data, header_bytes);
   data[header_bytes] = 0x00;     /* compressed header partition */
   data[header_bytes + 1] = 0x80; /* final tile byte */
   uint32_t data_size = (uint32_t)header_bytes + 2;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);

   VASliceParameterBufferVP9 slice = {
       .slice_data_size = data_size,
       .slice_data_offset = 0,
       .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
   };
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, data_size, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   const nv_picture_vp9* hw = (const nv_picture_vp9*)ctx.picture;
   CHECK(ctx.picture->coded.width == 640 && ctx.picture->coded.height == 360);
   CHECK(hw->profile == (depth > 8 ? 2 : 0) && hw->bit_depth == depth);
   CHECK(hw->key_frame && !hw->intra_only && hw->show_frame);
   CHECK(!hw->error_resilient && hw->refresh_frame_context && !hw->frame_parallel_decoding);
   CHECK(hw->setup.width == 640 && hw->setup.height == 360);
   CHECK(hw->setup.loopFilterLevel == 2 && hw->setup.qpYAc == 100);
   CHECK(hw->setup.mcomp_filter_type == 1 && hw->setup.log2_tile_columns == 0 && hw->setup.log2_tile_rows == 0);
   CHECK(hw->setup.v1.bit_depth == depth && hw->setup.stream_len == data_size);
   CHECK(hw->header_size == header_bytes && hw->first_partition_size == 1 && hw->tile_offset == header_bytes + 1);
   CHECK(hw->frame_size == data_size && !hw->seg_enabled && !hw->lf_delta_enabled);
   ctx.codec->release(&ctx, false);
   release_picture(ctx.picture);
}

static void check_attributes(nv_driver* drv) {
   VASurfaceAttrib attrs[8];
   uint32_t count = 8;
   CHECK(nv_va_vp9_ops.surface_attributes(&drv->profiles.hardware.codecs[NV_DECODE_CODEC_VP9], attrs, &count) == VA_STATUS_SUCCESS);
   CHECK(count == 3);
   bool have_nv12 = false, have_p010 = false, have_p012 = false;
   for (uint32_t i = 0; i < count; ++i) {
      if (attrs[i].type == VASurfaceAttribPixelFormat) {
         uint32_t fourcc = (uint32_t)attrs[i].value.value.i;
         have_nv12 |= fourcc == VA_FOURCC_NV12;
         have_p010 |= fourcc == VA_FOURCC_P010;
         have_p012 |= fourcc == VA_FOURCC_P012;
      }
   }
   CHECK(have_nv12 && have_p010 && have_p012);
   nv_decode_codec_caps low = drv->profiles.hardware.codecs[NV_DECODE_CODEC_VP9];
   low.max_bit_depth = 8;
   count = 8;
   CHECK(nv_va_vp9_ops.surface_attributes(&low, attrs, &count) == VA_STATUS_SUCCESS);
   CHECK(count == 1);
}

static void check_reference_layouts(void) {
   const nv_decoder_ops* ops = &nv_vp9_nvdec_ops;
   CHECK(ops->variable_reference_size);
   const nv_dimensions large = {640, 360}, small = {384, 216};
   const uint32_t formats[] = {DRM_FORMAT_NV12, DRM_FORMAT_P010, DRM_FORMAT_P012};
   for (uint32_t i = 0; i < 3; ++i) {
      nv_surface_alloc a, b;
      CHECK(!nv_decode_private_layout(nullptr, 672, 416, formats[i], &a));
      CHECK(!nv_decode_private_layout(nullptr, 384, 224, formats[i], &b));
      CHECK(a.layout.planes[0].pitch != b.layout.planes[0].pitch && a.layout.planes[1].offset != b.layout.planes[1].offset);
      CHECK(ops->reference_compatible(large, &a, small, &b));
      CHECK(ops->reference_compatible(small, &b, large, &a));
      CHECK(!nv_decode_matching_reference(large, &a, small, &b));
      CHECK(!ops->reference_compatible(large, &a, large, &b));
      CHECK(!ops->reference_compatible(large, &a, (nv_dimensions){0}, &b));
      nv_surface_alloc bad = b;
      bad.layout.gob_height++;
      CHECK(!ops->reference_compatible(large, &a, small, &bad));
      bad = b;
      bad.layout.fourcc = formats[(i + 1) % 3];
      CHECK(!ops->reference_compatible(large, &a, small, &bad));
   }
}

static int32_t fake_decode(nv_decoder* dec, const nv_picture* pic, const nv_bindings* bindings, nv_job* job) {
   if (pic->refs[0]) {
      CHECK(!job->dependency_count);
      CHECK(bindings->refs[0].coded.width == 384 && bindings->refs[0].coded.height == 216);
      CHECK(bindings->refs[0].va == bindings->refs[2].va);
   }
   ++dec->sequence;
   return 0;
}

static int32_t fail_retirement(nv_decoder* dec, nv_job* job) {
   CHECK(dec == &job->ctx->decoder && job->target_count == 1);
   CHECK(job->targets[0]->pending_job == job->id);
   return -EIO;
}

/* Simulate a replacement write winning the race while submission has
 * dropped the surface locks. The original job must not publish over it. */
static int32_t replace_during_retirement(nv_decoder* dec, nv_job* job) {
   CHECK(dec == &job->ctx->decoder && job->target_count == 1);
   nv_surface* ref = job->targets[0];
   CHECK(!pthread_mutex_trylock(&ref->lock));
   ++ref->generation;
   ref->writer_job = UINT64_MAX;
   ref->pending_job = 0;
   ref->content = NV_CONTENT_READY;
   CHECK(!pthread_mutex_unlock(&ref->lock));
   return 0;
}

/* Exercise real planning, publication, retirement and access reservations
 * with two contexts and preallocated surfaces, without opening a GPU. */
static void check_foreign_references(nv_driver* drv) {
   nv_decoder_ops ops = nv_vp9_nvdec_ops;
   ops.decode = fake_decode;
   ops.retire = nullptr;
   ops.job_queued = nullptr;
   nv_va_context ctx[2] = {0};
   nv_surface surfaces[2] = {0};
   nv_surface_storage storage[2] = {0};
   const nv_dimensions sizes[] = {{384, 216}, {640, 360}};
   nv_job_registry_init(&drv->jobs);
   for (uint32_t i = 0; i < 2; ++i) {
      ctx[i].drv = drv;
      ctx[i].refs = 1;
      ctx[i].id = i + 1;
      ctx[i].config.desc.codec = NV_DECODE_CODEC_VP9;
      ctx[i].decoder = (nv_decoder){.ops = &ops, .dev = drv->rm, .opened = true, .have_drm_info = true};
      CHECK(!pthread_mutex_init(&ctx[i].lock, nullptr));
      nv_surface* surface = &surfaces[i];
      CHECK(!pthread_mutex_init(&surface->lock, nullptr));
      atomic_init(&surface->refs, 1);
      surface->dev = drv->rm;
      surface->width = sizes[i].width;
      surface->height = sizes[i].height;
      surface->fourcc = DRM_FORMAT_NV12;
      surface->decode = surface->presentation = &storage[i];
      atomic_init(&storage[i].refs, 2);
      storage[i].objects[0].gpu.va = (i + 1) * 0x100000;
      CHECK(!nv_decode_private_layout(&ctx[i].decoder, surface->width, surface->height, surface->fourcc, &storage[i].spec));
      storage[i].spec.placement.exportable = true;
   }

   nv_surface* ref = &surfaces[0];
   nv_picture_vp9 key = {.base = {.target = ref, .coded = sizes[0]}, .key_frame = true, .bit_depth = 8};
   nv_picture_vp9 inter = {
       .base = {.target = &surfaces[1], .coded = sizes[1], .refs = {ref, ref, ref}},
       .error_resilient = true,
       .bit_depth = 8,
   };
   CHECK(!nv_va_submit_picture(&ctx[0], &key.base));
   CHECK(ref->content == NV_CONTENT_PENDING && ref->writer_codec == NV_DECODE_CODEC_VP9);
   inter.error_resilient = false;
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_INVALID_SURFACE);
   inter.error_resilient = true;
   CHECK(!pthread_mutex_lock(&ctx[0].lock));
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_SURFACE_BUSY);
   CHECK(!pthread_mutex_unlock(&ctx[0].lock));
   CHECK(ref->pending_job && !ctx[1].decoder.sequence);

   ops.retire = fail_retirement;
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_DECODING_ERROR);
   CHECK(ref->content == NV_CONTENT_FAILED && !ref->pending_job);
   CHECK(!ctx[1].decoder.sequence && !surfaces[1].generation);
   ops.retire = replace_during_retirement;
   CHECK(!nv_va_submit_picture(&ctx[0], &key.base));
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_INVALID_SURFACE);
   CHECK(ref->writer_job == UINT64_MAX && !ctx[1].decoder.sequence && !surfaces[1].generation);
   ops.retire = nullptr;
   CHECK(!nv_va_submit_picture(&ctx[0], &key.base));
   CHECK(!nv_va_retire_job(drv, ref->pending_job));
   CHECK(ref->content == NV_CONTENT_READY && !ref->pending_job);
   inter.error_resilient = false;
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_INVALID_SURFACE);
   inter.error_resilient = true;
   ref->dev = nullptr;
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_INVALID_SURFACE);
   ref->dev = drv->rm;
   ref->writer_codec = NV_DECODE_CODEC_AV1;
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_INVALID_SURFACE);
   ref->writer_codec = NV_DECODE_CODEC_VP9;
   ref->content = NV_CONTENT_EMPTY;
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_INVALID_SURFACE);
   ref->content = NV_CONTENT_FAILED;
   CHECK(nv_va_submit_picture(&ctx[1], &inter.base) == VA_STATUS_ERROR_INVALID_SURFACE);
   ref->content = NV_CONTENT_READY;
   CHECK(!ctx[1].decoder.sequence && !surfaces[1].generation);
   CHECK(!nv_va_submit_picture(&ctx[1], &inter.base));
   CHECK(nv_va_submit_picture(&ctx[0], &key.base) == VA_STATUS_ERROR_SURFACE_BUSY);
   CHECK(!nv_va_retire_job(drv, surfaces[1].pending_job));
   CHECK(!nv_va_submit_picture(&ctx[0], &key.base));
   CHECK(ref->pending_job);
   CHECK(!nv_va_submit_picture(&ctx[1], &inter.base));
   CHECK(ref->content == NV_CONTENT_READY && !ref->pending_job);
   CHECK(surfaces[1].pending_job && ctx[1].decoder.sequence == 2);
   CHECK(nv_va_submit_picture(&ctx[0], &key.base) == VA_STATUS_ERROR_SURFACE_BUSY);
   CHECK(!nv_va_retire_job(drv, surfaces[1].pending_job));
   nv_job_registry_fini(&drv->jobs);
   for (uint32_t i = 0; i < 2; ++i) {
      CHECK(ctx[i].refs == 1 && surfaces[i].refs == 1 && storage[i].refs == 2);
      pthread_mutex_destroy(&surfaces[i].lock);
      pthread_mutex_destroy(&ctx[i].lock);
   }
}

static void check_sequence_claim(void) {
   vp9_sequence* sequence = calloc(1, sizeof *sequence);
   CHECK(sequence);
   atomic_init(&sequence->base.refs, 1);
   atomic_init(&sequence->available, false);
   sequence->det.last_width = 384;
   sequence->det.last_height = 216;
   sequence->slots[0] = 12;
   sequence->slots[1] = sequence->slots[2] = 9;
   nv_surface last = {.writer_job = 12, .history = &sequence->base};
   nv_surface key = {.writer_job = 9};
   nv_decode_history_set(&key.history, last.history);
   nv_picture_vp9 pic = {
       .base.refs = {&last, &key, &key},
       .ref_idx = {0, 1, 2},
       .setup = {.width = 640, .height = 360},
   };
   CHECK(!vp9_sequence_claim(&pic)); /* producer still owns the sequence */
   atomic_store(&sequence->available, true);
   key.writer_job = 8;
   CHECK(!vp9_sequence_claim(&pic)); /* stale generation */
   key.writer_job = 9;
   nv_surface unrelated = {.writer_job = 9};
   pic.base.refs[2] = &unrelated;
   CHECK(!vp9_sequence_claim(&pic));
   pic.base.refs[2] = &key;
   pic.setup.width = 384;
   pic.setup.height = 216;
   CHECK(!vp9_sequence_claim(&pic)); /* would need the old workspace */
   pic.setup.width = 640;
   pic.setup.height = 360;
   CHECK(vp9_sequence_claim(&pic) == sequence);
   CHECK(!vp9_sequence_claim(&pic)); /* no second consumer */
   nv_decode_history_set(&last.history, nullptr);
   CHECK(atomic_load(&sequence->base.refs) == 1);
   nv_decode_history_set(&key.history, nullptr);
}

int32_t main(void) {
   check_sequence_claim();
   check_reference_layouts();
   static const uint32_t formats[] = {DRM_FORMAT_NV12, DRM_FORMAT_P010, DRM_FORMAT_P012};
   rm_device dev = {0};
   for (size_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
       dev.profile.surface_formats |= nv_format_bit(formats[i]);
   }
   dev.profile.max_surface_width = 4096;
   dev.profile.max_surface_height = 4096;
   nv_driver drv = {.rm = &dev};
   drv.profiles.hardware.codecs[NV_DECODE_CODEC_VP9] = (nv_decode_codec_caps){
       .supported = true,
       .max_width = 8192,
       .max_height = 8192,
       .max_surface_width = 8192,
       .max_surface_height = 8192,
       .max_bit_depth = 12,
       .chroma = NV_DECODE_CHROMA_420,
   };
   drv.profiles.frontend[NV_DECODE_CODEC_VP9] = &nv_va_vp9_ops;
   drv.profiles.backend[NV_DECODE_CODEC_VP9] = &nv_vp9_nvdec_ops;
   check_attributes(&drv);
   CHECK(!pthread_mutex_init(&drv.lock, nullptr));
   check_foreign_references(&drv);

   VASurfaceID ids[4], p010, p012, small;
   CHECK(!nv_va_surface_pool_init(&drv.surfaces, &drv));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420, 640, 448, nullptr, 0, 4, ids));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420_10, 640, 448, nullptr, 0, 1, &p010));
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420_12, 640, 448, nullptr, 0, 1, &p012));

   bit_writer bw;
   size_t header_bytes = build_key_header(&bw, 640, 360, 8);
   VADecPictureParameterBufferVP9 params = key_params(&bw, header_bytes, 8);
   check_parse(&drv, ids[3], params, 8, DRM_FORMAT_NV12);
   header_bytes = build_key_header(&bw, 640, 360, 10);
   check_parse(&drv, p010, key_params(&bw, header_bytes, 10), 10, DRM_FORMAT_P010);
   header_bytes = build_key_header(&bw, 640, 360, 12);
   check_parse(&drv, p012, key_params(&bw, header_bytes, 12), 12, DRM_FORMAT_P012);

   /* Parameter validation and reference pinning. */
   nv_va_context ctx = {
       .config.desc.profile = VAProfileVP9Profile0,
       .config.desc.codec = NV_DECODE_CODEC_VP9,
       .drv = &drv,
       .codec = &nv_va_vp9_ops,
       .width = 640,
       .height = 368,
   };
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[3]);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);

   params = key_params(&bw, build_key_header(&bw, 640, 360, 8), 8);
   VADecPictureParameterBufferVP9 bad = params;
   bad.profile = 1;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   bad.profile = 2;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = params;
   bad.bit_depth = 10;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = params;
   bad.frame_width = 0;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = params;
   bad.frame_width = 640;
   bad.frame_height = 448;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   bad = params;
   bad.pic_fields.bits.frame_type = 1;
   bad.pic_fields.bits.golden_ref_frame = 1;
   bad.pic_fields.bits.alt_ref_frame = 2;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_ERROR_INVALID_SURFACE);
   CHECK(!nv_va_surface_pool_create(&drv.surfaces, &drv, VA_RT_FORMAT_YUV420, 384, 216, nullptr, 0, 1, &small));
   bad.reference_frames[0] = small;
   bad.reference_frames[1] = ids[1];
   bad.reference_frames[2] = ids[2];
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &bad, sizeof bad, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.picture->refs[VP9_REF_LAST] && ctx.picture->refs[VP9_REF_GOLDEN] && ctx.picture->refs[VP9_REF_ALTREF]);
   CHECK(ctx.picture->refs[VP9_REF_LAST]->width == 384 && ctx.picture->refs[VP9_REF_LAST]->height == 216);
   CHECK(ctx.picture->refs[VP9_REF_LAST] != ctx.picture->refs[VP9_REF_ALTREF]);
   release_picture(ctx.picture);

   /* Slice validation and a mismatched uncompressed header. */
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[3]);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   params = key_params(&bw, build_key_header(&bw, 640, 360, 8), 8);
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   VASliceParameterBufferVP9 slice = {
       .slice_data_size = (uint32_t)(params.frame_header_length_in_bytes + 2),
       .slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN,
   };
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
   slice.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
   slice.slice_data_size = (uint32_t)(params.frame_header_length_in_bytes + 2);
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   uint8_t data[80] = {0};
   memcpy(data, bw.data, params.frame_header_length_in_bytes);
   data[params.frame_header_length_in_bytes + 1] = 0x80;
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, params.frame_header_length_in_bytes + 1, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_SUCCESS);
   release_picture(ctx.picture);

   /* A header length that does not match the bitstream is rejected. */
   ctx.picture = calloc(1, ctx.codec->picture_size);
   CHECK(ctx.picture);
   ctx.picture->target = nv_va_surface_pool_get(&drv.surfaces, ids[3]);
   CHECK(ctx.codec->begin(&ctx) == VA_STATUS_SUCCESS);
   params = key_params(&bw, build_key_header(&bw, 640, 360, 8), 8);
   params.frame_header_length_in_bytes++;
   CHECK(send_buffer(&ctx, VAPictureParameterBufferType, &params, sizeof params, 1) == VA_STATUS_SUCCESS);
   slice = (VASliceParameterBufferVP9){
       .slice_data_size = (uint32_t)(params.frame_header_length_in_bytes + 1),
       .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
   };
   CHECK(send_buffer(&ctx, VASliceParameterBufferType, &slice, sizeof slice, 1) == VA_STATUS_SUCCESS);
   CHECK(send_buffer(&ctx, VASliceDataBufferType, data, sizeof data, 1) == VA_STATUS_SUCCESS);
   CHECK(ctx.codec->finish(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
   release_picture(ctx.picture);

   nv_va_surface_pool_fini(&drv.surfaces);
   pthread_mutex_destroy(&drv.lock);
   return 0;
}
