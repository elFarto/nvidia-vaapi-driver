#include "mspdec.h"
#include "layout.h"
#include "rm/video_classes.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <stdint.h>

#include <class/cl2080.h>
#include <classes/video/clc9b0.h>

enum {
   /* R470 sets these bits independently of picture size and type.
    * The meanings of MSVLD bit 19 and MSPDEC bit 24 are unknown. */
   MSVLD_RESET_COMM = 1u << 16,
   MSVLD_WATCHDOG = 1u << 17,
   MSVLD_UNKNOWN_19 = 1u << 19,
   MSPDEC_IRQ_RECORD = 1u << 4,
   MSPDEC_WATCHDOG = 1u << 12,
   MSPDEC_UNKNOWN_24 = 1u << 24,
   MSPPP_ENABLE = 1u << 12,
   /* Combined output in 64-byte-wide, 16-row block-linear blocks. */
   MSPPP_BLOCK_LINEAR = 1u << 10,
   MSPPP_CAPS = 1u << 4,
};

bool mspdec_probe(const rm_profile* profile, bool cross_gpu) {
   (void)cross_gpu;
   return profile && profile->decoder == GK104_MSVLD && profile->reconstruction_class == GK104_MSPDEC &&
          profile->presentation_class == GF100_MSPPP;
}

enum { MSPDEC_SUBCHANNEL = 4 };

enum mspdec_stage {
   MSPDEC_PARSED,
   MSPDEC_RECONSTRUCTED,
   MSPDEC_PRESENTED,
};

int32_t mspdec_plan_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, nv_decode_plan* out) {
   if (display_dst) {
      return -ENOTSUP;
   }
   const nv_layout* layout = &dst->layout;
   bool tiled = dst->layout.image_kind == NV_IMAGE_BLOCK_LINEAR;
   if (dec->dev->profile.presentation_class != GF100_MSPPP || !nv_decode_nv12_layout(pic, dst) || layout->planes[0].pitch / 16 > 255 ||
       (layout->planes[1].offset & 255)) {
      return -ENOTSUP;
   }
   if (tiled) {
      uint8_t h = 0;
      /* MSPPP writes two-GOB blocks and needs a block-aligned plane. */
      bool local_ok = dst->placement.kind == RM_MEMORY_KIND_LOCAL && (dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR);
      bool system_ok = dst->placement.kind == RM_MEMORY_KIND_SYSTEM;
      if ((!local_ok && !system_ok) || !nv_nvidia_block_modifier_h(layout->modifier, &h) || h != layout->gob_height || h != 1 ||
          (layout->planes[0].padded_rows & 15) || (layout->planes[1].padded_rows & 15)) {
         return -ENOTSUP;
      }
   } else if (dst->layout.image_kind != NV_IMAGE_LINEAR || (dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR) || layout->modifier != DRM_FORMAT_MOD_LINEAR) {
      return -ENOTSUP;
   }

   /* Each plane contains two independently aligned fields of 16x16 tiles.
    * MSPPP uses the same pitch, but its UV plane can start further down. */
   nv_surface_alloc fields = nv_decode_private_image(dec, layout, NV_IMAGE_MSPDEC_FIELDS);
   fields.layout.width = pic->coded.width;
   fields.layout.height = pic->coded.height;
   nv_plane *y = &fields.layout.planes[0], *uv = &fields.layout.planes[1];
   y->padded_rows = (pic->coded.height + 31u) & ~31u;
   uv->padded_rows = ((pic->coded.height + 63u) / 64u) * 32u;
   if (y->padded_rows > layout->planes[0].padded_rows || uv->padded_rows > layout->planes[1].padded_rows) {
      return -ENOTSUP;
   }
   uv->offset = (uint64_t)y->pitch * y->padded_rows;
   fields.layout.image_size = uv->offset + (uint64_t)uv->pitch * uv->padded_rows;
   *out = (nv_decode_plan){.reconstruction = fields, .output = NV_OUTPUT_MSPPP};
   return 0;
}

static int32_t mspdec_open_engine(nv_channel** channel, rm_device* dev, uint32_t type, uint32_t cls) {
   nv_channel_desc desc = {.engine_type = type};
   int32_t rc = channel_create(channel, dev, &desc);
   if (rc) {
      return rc;
   }
   return channel_set_engine(*channel, MSPDEC_SUBCHANNEL, cls, nullptr, 0, nullptr);
}

int32_t mspdec_open(nv_decoder* dec) {
   rm_device* dev = dec->dev;
   int32_t rc = mspdec_open_engine(&dec->channel, dev, dev->profile.engine, dev->profile.decoder);
   if (!rc) {
      rc = mspdec_open_engine(&dec->reconstruct, dev, dev->profile.reconstruction_engine, dev->profile.reconstruction_class);
   }
   if (!rc) {
      rc = mspdec_open_engine(&dec->present, dev, dev->profile.presentation_engine, dev->profile.presentation_class);
   }
   if (!rc) {
      rc = rm_semaphore_create(&dec->done, dev, MSPDEC_PRESENTED + 1);
   }
   return rc;
}

static int32_t begin_batch(nv_decoder* dec, nv_channel* channel, enum mspdec_stage stage, mspdec_batch* batch) {
   batch->error = 0;
   channel_writer_init(&batch->writer, batch->words, sizeof batch->words / sizeof *batch->words);
   if (stage == MSPDEC_PARSED) {
      return 0;
   }
   /* Wait for the preceding engine at the sequence this job will release. */
   uint64_t address;
   int32_t rc = rm_semaphore_address(dec->done, stage - 1, &address);
   if (rc) {
      return rc;
   }
   return channel_encode_semaphore(channel, &batch->writer, 0, channel->ops->host_semaphore, NV_SEM_ACQUIRE, address, dec->sequence + 1);
}

void mspdec_write(mspdec_batch* batch, uint32_t method, uint32_t value) {
   if (!batch->error) {
      batch->error = channel_write_packet(&batch->writer, MSPDEC_SUBCHANNEL, method, &value, 1);
   }
}

void mspdec_address(mspdec_batch* batch, uint32_t method, uint64_t va) {
   if (!batch->error && ((va >> 40) || (va & 255))) {
      batch->error = -EOVERFLOW;
   }
   mspdec_write(batch, method, va >> 8);
}

void mspdec_bind_pictures(mspdec_batch* batch, uint64_t target, uint64_t forward, uint64_t backward) {
   mspdec_address(batch, MSPDEC_TARGET, target);
   mspdec_address(batch, MSPDEC_FORWARD, forward);
   mspdec_address(batch, MSPDEC_BACKWARD, backward);
}

static int32_t mspdec_execute(nv_decoder* dec, nv_channel* channel, enum mspdec_stage stage, const mspdec_batch* batch, nv_channel_reservation* reservation) {
   if (reservation && reservation->active) {
      return channel_submit_reserved_with_release(channel, reservation, batch->words, batch->writer.count, MSPDEC_SUBCHANNEL,
                                                  NV_SEM_METHOD_VIDEO_EXECUTE, dec->done, stage, dec->sequence);
   }
   return channel_submit_with_release(channel, batch->words, batch->writer.count, MSPDEC_SUBCHANNEL, NV_SEM_METHOD_VIDEO_EXECUTE, dec->done, stage,
                                      dec->sequence);
}

int32_t mspdec_submit(nv_decoder* dec, const mspdec_job* job, nv_job* result) {
   if (job->parse.error) {
      return job->parse.error;
   }
   if (job->reconstruct.error) {
      return job->reconstruct.error;
   }
   if (job->present.error) {
      return job->present.error;
   }
   ++dec->sequence;
   nv_channel* queued[3];
   uint32_t queued_count = 0;
   nv_channel_reservation* reservations[3] = {
       result->channel_reservation_count > 0 ? &result->channel_reservations[0] : nullptr,
       result->channel_reservation_count > 1 ? &result->channel_reservations[1] : nullptr,
       result->channel_reservation_count > 2 ? &result->channel_reservations[2] : nullptr,
   };
   int32_t rc = mspdec_execute(dec, dec->channel, MSPDEC_PARSED, &job->parse, reservations[0]);
   if (rc) {
      /* Nothing was queued; keep every channel for a later frame. */
      return rc;
   }
   result->gpu_queued = true;
   queued[queued_count++] = dec->channel;
   rc = mspdec_execute(dec, dec->reconstruct, MSPDEC_RECONSTRUCTED, &job->reconstruct, reservations[1]);
   if (!rc) {
      queued[queued_count++] = dec->reconstruct;
      rc = mspdec_execute(dec, dec->present, MSPDEC_PRESENTED, &job->present, reservations[2]);
      if (!rc) {
         queued[queued_count++] = dec->present;
      }
   }
   if (!rc) {
      rc = nv_fence_assign(&result->decode_fence, dec->done, MSPDEC_RECONSTRUCTED, dec->sequence);
   }
   if (!rc) {
      rc = nv_fence_assign(&result->completion, dec->done, MSPDEC_PRESENTED, dec->sequence);
   }
   if (!rc && result->target_count) {
      rc = nv_fence_copy(&result->target_fences[0], &result->completion);
   }
   if (rc) {
      /* A partially queued job may still own the picture. */
      nv_job_cancel_channel_reservations(result);
      nv_decoder_cancel(dec, queued, queued_count);
   }
   return rc;
}

uint32_t mspdec_ring_bytes(uint32_t width, uint32_t height) {
   /* libnvcuvid 470.256.02, 0x1cb73 and 0x1da3c. The two fields
    * need equally many rows, but the row overhead uses the coded height.
    * MSVLD finishes before MSPDEC drains the ring, so size for a full
    * picture regardless of how small the compressed stream is. */
   enum { bytes_per_mb = 948, bytes_per_row = 520, min_ring = 64 * 1024 };
   uint32_t macroblocks = width * ((height + 1) & ~1u);
   uint32_t ring = bytes_per_mb * macroblocks + bytes_per_row * height;
   return ring < min_ring ? min_ring : (ring + 255) & ~255u;
}

uint32_t mspdec_parse_control(uint32_t codec, uint32_t count) {
   /* R470 0x1f3c1..0x1f3e3 skips control bits 16 through 19. */
   uint32_t slices = ((count & 0xfff) << 4) | ((count >> 12) << 20);
   return codec | slices | MSVLD_RESET_COMM | MSVLD_WATCHDOG | MSVLD_UNKNOWN_19;
}

static void setup_parse(const nv_decoder* dec, const mspdec_config* config, uint64_t base, mspdec_batch* parse) {
   const rm_channel_ops* ops = dec->channel->ops;
   mspdec_write(parse, NVC9B0_SET_WATCHDOG_TIMER, ops->decoder_watchdog);
   mspdec_write(parse, NVC9B0_SET_APPLICATION_ID, config->application);
   mspdec_write(parse, MSVLD_CONTROL, config->parse_control);
   mspdec_address(parse, MSVLD_STREAM_PARAMS, base + config->params);
   mspdec_address(parse, MSVLD_STREAM, base + config->stream);
   mspdec_address(parse, MSVLD_COMM, base + config->comm);
   mspdec_write(parse, MSVLD_INDEX, dec->sequence);
}

static void setup_reconstruct(const nv_decoder* dec, const mspdec_config* config, uint64_t base, mspdec_batch* vp) {
   const rm_channel_ops* ops = dec->channel->ops;
   uint32_t control = config->codec | MSPDEC_IRQ_RECORD | MSPDEC_WATCHDOG | MSPDEC_UNKNOWN_24;
   mspdec_write(vp, NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog);
   mspdec_write(vp, NVC9B0_SET_APPLICATION_ID, config->application);
   mspdec_write(vp, MSPDEC_CONTROL, control);
   mspdec_write(vp, MSPDEC_INDEX, dec->sequence);
   mspdec_address(vp, MSPDEC_SETUP, base + config->vp);
   mspdec_address(vp, MSPDEC_INTER, base + config->inter);
   mspdec_address(vp, MSPDEC_RING, base + config->ring);
   mspdec_address(vp, MSPDEC_TEMP, config->temp);
   mspdec_address(vp, MSPDEC_BUCKET, config->bucket_address ? config->bucket_address : base + config->bucket);
   mspdec_address(vp, MSPDEC_COMM, base + config->comm);
   mspdec_address(vp, MSPDEC_STATUS, base + config->status);
}

static void setup_present(const nv_decoder* dec, const nv_bindings* bindings, const mspdec_config* config, mspdec_batch* ppp) {
   const rm_channel_ops* ops = dec->channel->ops;
   const nv_layout* layout = bindings->target.layout;
   const nv_layout* dst = bindings->presentation.layout;
   bool tiled = dst->modifier != DRM_FORMAT_MOD_LINEAR;
   uint64_t dest = bindings->target.va, output = bindings->presentation.va;
   /* MSPPP weaves the fields directly into the exported planes. Its
    * width must cover the padded pitch, even when MSPDEC decodes fewer
    * macroblocks. See docs/msppp.md. */
   const nv_plane *luma = &layout->planes[0], *chroma = &layout->planes[1];
   uint32_t stride = luma->pitch / 16;
   uint32_t y_field = chroma->offset / 512;
   uint32_t uv_field = chroma->pitch * chroma->padded_rows / 512;
   uint32_t height_mb = (layout->height + 15) / 16;
   uint32_t y = output >> 8, uv = (output + dst->planes[1].offset) >> 8;
   uint32_t in = dest >> 8;
   uint32_t pitches = (stride << 24) | (stride << 16);
   mspdec_write(ppp, NVC9B0_SET_APPLICATION_ID, config->presentation_app);
   mspdec_write(ppp, NVC9B0_SET_WATCHDOG_TIMER, ops->reconstruction_watchdog);
   mspdec_write(ppp, MSPPP_OUTPUT_LAYOUT, pitches | MSPPP_ENABLE | (tiled ? MSPPP_BLOCK_LINEAR : 0) | config->presentation_flags);
   mspdec_write(ppp, MSPPP_INPUT_LAYOUT, pitches | (height_mb << 8) | stride);
   mspdec_write(ppp, MSPPP_IN_Y_TOP, in);
   mspdec_write(ppp, MSPPP_IN_Y_BOTTOM, in + y_field);
   mspdec_write(ppp, MSPPP_IN_UV_TOP, in + 2 * y_field);
   mspdec_write(ppp, MSPPP_IN_UV_BOTTOM, in + 2 * y_field + uv_field);
   mspdec_write(ppp, MSPPP_OUT_Y_TOP, y);
   mspdec_write(ppp, MSPPP_OUT_Y_BOTTOM, tiled ? y : y + y_field);
   mspdec_write(ppp, MSPPP_OUT_UV_TOP, uv);
   mspdec_write(ppp, MSPPP_OUT_UV_BOTTOM, tiled ? uv : uv + uv_field);
   mspdec_write(ppp, MSPPP_INDEX, dec->sequence + 1);
   mspdec_write(ppp, MSPPP_FLAGS, MSPPP_CAPS);
}

int32_t mspdec_begin(nv_decoder* dec, const nv_bindings* bindings, const mspdec_config* config, nv_decoder_input* input, mspdec_job* job) {
   const nv_layout* layout = bindings->target.layout;
   const nv_layout* dst = bindings->presentation.layout;
   if (!input || !dst || layout->planes[0].pitch != dst->planes[0].pitch || dst->planes[1].pitch != dst->planes[0].pitch) {
      return -EINVAL;
   }
   uint64_t base = input->gpu.va;
   uint64_t dest = bindings->target.va, output = bindings->presentation.va;
   uint64_t addresses = dest | output | base;
   if ((addresses >> 40) || (addresses & 255) || (output + dst->allocation_size - 1) >> 40 || (base + input->size - 1) >> 40) {
      return -EOVERFLOW;
   }
   int32_t rc = begin_batch(dec, dec->channel, MSPDEC_PARSED, &job->parse);
   if (!rc) {
      rc = begin_batch(dec, dec->reconstruct, MSPDEC_RECONSTRUCTED, &job->reconstruct);
   }
   if (!rc) {
      rc = begin_batch(dec, dec->present, MSPDEC_PRESENTED, &job->present);
   }
   if (rc) {
      return rc;
   }
   setup_parse(dec, config, base, &job->parse);
   setup_reconstruct(dec, config, base, &job->reconstruct);
   setup_present(dec, bindings, config, &job->present);
   return 0;
}
