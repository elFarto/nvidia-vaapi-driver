#include "nvdec.h"
#include "copy.h"
#include "layout.h"
#include "rm/video_classes.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <class/cl2080.h>
#include <classes/video/clc9b0.h>

int32_t nvdec_check_status(const nvdec_status_check* check) {
   if (!check || !check->status) {
      return -EINVAL;
   }
   const nvdec_status_s* status = check->status;
   if (status->mbs_in_error || status->slice_header_error_code || (status->error_status && !(check->allow_error8 && status->error_status == 8))) {
      return -EIO;
   }
   if (check->require_nonzero && !status->mbs_correctly_decoded) {
      return -EIO;
   }
   if (check->check_expected && !check->skip_expected && status->mbs_correctly_decoded != check->expected) {
      return -EIO;
   }
   return 0;
}

bool nvdec_probe_nv12(const rm_profile* profile, bool cross_gpu) {
   if (!profile || profile->reconstruction_class || (cross_gpu && !nv_copy_can_present(profile, true))) {
      return false;
   }
   return nvdec_class_supported(profile->decoder);
}

static bool direct_references_compatible(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst) {
   if (!dec || !dec->ops || !dec->ops->reference_compatible) {
      return true;
   }
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      const nv_surface* ref = pic->refs[i];
      if (ref && ref->decode && !dec->ops->reference_compatible(pic->coded, dst, nv_surface_coded(ref), &ref->decode->spec)) {
         return false;
      }
   }
   return true;
}

int32_t nvdec_plan_semiplanar_max(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                                  uint32_t fourcc, uint8_t max_gob_height, nv_decode_plan* out) {
   if (!pic || !dst || !out || display_dst) {
      return -ENOTSUP;
   }
   const nv_layout* layout = &dst->layout;
   if (!fourcc || layout->fourcc != fourcc || !nv_decode_yuv_layout(pic, dst)) {
      return -ENOTSUP;
   }
   if (layout->image_kind == NV_IMAGE_BLOCK_LINEAR) {
      uint8_t h = 0;
      if (!nv_nvidia_block_modifier_h(layout->modifier, &h) || !h || h != layout->gob_height || h > 5) {
         return -ENOTSUP;
      }
      if (dst->placement.kind == RM_MEMORY_KIND_LOCAL && !nv_decode_local_modifier_matches(dec, layout)) {
         return -ENOTSUP;
      }
      uint32_t block_rows = 8u << h;
      if (layout->planes[0].padded_rows % block_rows || layout->planes[1].padded_rows % block_rows) {
         return -ENOTSUP;
      }
      /* Modern NVDEC can program a range of GOB heights in its picture
       * descriptor. Direct sharing also requires matching reference layouts. */
      bool direct = dst->placement.kind == RM_MEMORY_KIND_LOCAL && (dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR) &&
                    h <= max_gob_height && !(layout->planes[0].offset & 255) && !(layout->planes[1].offset & 255) &&
                    (pic->part == NV_FRAME || (!(layout->planes[0].padded_rows % (2 * block_rows)) &&
                                               !(layout->planes[1].padded_rows % (2 * block_rows)))) &&
                    direct_references_compatible(dec, pic, dst);
      if (direct) {
         *out = (nv_decode_plan){.reconstruction = *dst, .output = NV_OUTPUT_DIRECT};
         return 0;
      }
   } else if (layout->image_kind != NV_IMAGE_LINEAR || (dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR) ||
              layout->modifier != DRM_FORMAT_MOD_LINEAR) {
      return -ENOTSUP;
   }
   if (!(nv_format_is_420_8_10_12(fourcc) || nv_format_is_444_semiplanar(fourcc)) || !dec || !dec->dev ||
       !nv_copy_supports_semiplanar(&dec->dev->profile, dst)) {
      return -ENOTSUP;
   }
   nv_surface_alloc private;
   if (nv_decode_private_layout_from(dec, layout, fourcc, &private)) {
      return -ENOTSUP;
   }
   *out = (nv_decode_plan){
       .reconstruction = private,
       .output = NV_OUTPUT_COPY,
   };
   return 0;
}

int32_t nvdec_plan_semiplanar(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, uint32_t fourcc,
                              nv_decode_plan* out) {
   return nvdec_plan_semiplanar_max(dec, pic, dst, display_dst, fourcc, 5, out);
}

int32_t nvdec_plan_444(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, uint8_t bit_depth,
                       nv_decode_plan* out) {
   if (!dec || !pic || !dst || !out || display_dst) {
      return -ENOTSUP;
   }
   uint32_t surface_fourcc = nv_fourcc_for_444_surface_depth(bit_depth);
   uint32_t decode_fourcc = nv_fourcc_for_444_decode_depth(bit_depth);
   if (!surface_fourcc || !decode_fourcc || dst->layout.fourcc != surface_fourcc ||
       !nv_layout_covers(&dst->layout, pic->coded.width, pic->coded.height) || !nv_copy_supports_444_planar(&dec->dev->profile, dst)) {
      return -ENOTSUP;
   }
   nv_surface_alloc private;
   if (nv_decode_private_layout_from(dec, &dst->layout, decode_fourcc, &private)) {
      return -ENOTSUP;
   }
   *out = (nv_decode_plan){
       .reconstruction = private,
       .output = NV_OUTPUT_COPY,
   };
   return 0;
}

int32_t nvdec_plan_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, nv_decode_plan* out) {
   return nvdec_plan_semiplanar(dec, pic, dst, display_dst, DRM_FORMAT_NV12, out);
}

int32_t nvdec_plan_display(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, uint32_t fourcc,
                           nv_decode_plan* out) {
   int32_t rc = nvdec_plan_semiplanar(dec, pic, display_dst ? display_dst : dst, nullptr, fourcc, out);
   if (rc) {
      return rc;
   }
   out->display = out->reconstruction;
   if (!display_dst) {
      /* One client image. Only the transformed pixels are exported. */
      out->reconstruction = nv_decode_private_image(dec, &dst->layout, NV_IMAGE_BLOCK_LINEAR);
      return 0;
   }

   /* A second client ID gives the clean image its own export contract. */
   nv_decode_plan clean;
   rc = nvdec_plan_semiplanar(dec, pic, dst, nullptr, fourcc, &clean);
   if (!rc) {
      out->reconstruction = clean.reconstruction;
      out->clean_output = clean.output;
   }
   return rc;
}

int32_t nvdec_plan_display_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                                nv_decode_plan* out) {
   return nvdec_plan_display(dec, pic, dst, display_dst, DRM_FORMAT_NV12, out);
}

int32_t nvdec_method(nv_cmd_writer* writer, uint32_t method, uint32_t value) {
   return channel_write_packet(writer, NVDEC_SUBCHANNEL, method, &value, 1);
}

int32_t nvdec_address(nv_cmd_writer* writer, uint32_t method, uint64_t address, bool wide) {
   if (address & 255) {
      return -EINVAL;
   }
   uint64_t value = address >> 8;
   if (!wide) {
      if (value > UINT32_MAX) {
         return -EOVERFLOW;
      }
      return nvdec_method(writer, method, (uint32_t)value);
   }
   uint32_t words[2] = {(uint32_t)value, (uint32_t)(value >> 32)};
   return channel_write_nonincr(writer, NVDEC_SUBCHANNEL, method, words, 2);
}

int32_t nvdec_open_desc(nv_decoder* dec, uint32_t application, const nv_channel_desc* desc) {
   rm_device* dev = dec->dev;
   dec->nvdec = nvdec_features_for_class(dev->profile.decoder);
   int32_t rc = channel_create(&dec->channel, dev, desc ? desc : &(nv_channel_desc){0});
   if (rc) {
      return rc;
   }
   rc = rm_semaphore_create(&dec->done, dev, NVDEC_FENCE_SLOTS);
   if (rc) {
      return rc;
   }
   NV_NVDEC_ALLOCATION_PARAMETERS params = {
       .size = sizeof params,
       .engineInstance = NV2080_ENGINE_TYPE_NVDEC_IDX(dev->profile.engine),
   };
   rc = channel_set_engine(dec->channel, NVDEC_SUBCHANNEL, dev->profile.decoder, &params, sizeof params, nullptr);
   if (rc) {
      return rc;
   }

   uint32_t words[4];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, 4);
   rc = nvdec_method(&writer, NVC9B0_SET_APPLICATION_ID, application);
   if (!rc) {
      rc = nvdec_method(&writer, NVC9B0_SET_WATCHDOG_TIMER, 0x0fffffff);
   }
   return rc ? rc : channel_submit(dec->channel, words, writer.count);
}

int32_t nvdec_open(nv_decoder* dec, uint32_t application) {
   return nvdec_open_desc(dec, application, nullptr);
}

static int32_t full_copy_rect(const nv_image_view* view, nv_rect* rect) {
   if (!view->layout) {
      return -EINVAL;
   }
   *rect = (nv_rect){
       .x = 0,
       .y = 0,
       .width = view->layout->width,
       .height = view->layout->height,
   };
   return 0;
}

static int32_t build_copy_regions(const nv_bindings* bindings, nv_copy_region* regions, uint32_t* count, uint32_t capacity) {
   *count = 0;
   if (nv_output_uses_copy(bindings->clean_output)) {
      nv_rect rect;
      int32_t rc = full_copy_rect(&bindings->target, &rect);
      if (rc) {
         return rc;
      }
      if (*count == capacity) {
         return -ENOSPC;
      }
      regions[(*count)++] = (nv_copy_region){
          .src = &bindings->target,
          .dst = &bindings->clean_presentation,
          .rect = rect,
      };
   }
   if (bindings->output == NV_OUTPUT_COMPOSITE) {
      nv_rect rect;
      int32_t rc = full_copy_rect(&bindings->target, &rect);
      if (rc) {
         return rc;
      }
      if (*count == capacity) {
         return -ENOSPC;
      }
      /* VC-1 chroma-only range mapping: restore clean luma and keep mapped
       * chroma from the display output. */
      regions[(*count)++] = (nv_copy_region){
          .src = &bindings->target,
          .dst = &bindings->presentation,
          .rect = rect,
          .planes = 1,
      };
      if (bindings->display.size) {
         rc = full_copy_rect(&bindings->display, &rect);
         if (rc) {
            return rc;
         }
         if (*count == capacity) {
            return -ENOSPC;
         }
         regions[(*count)++] = (nv_copy_region){
             .src = &bindings->display,
             .dst = &bindings->presentation,
             .rect = rect,
             .planes = 2,
         };
      }
   } else if (nv_output_uses_copy(bindings->output)) {
      const nv_image_view* source = bindings->display.size ? &bindings->display : &bindings->target;
      nv_rect rect;
      int32_t rc = full_copy_rect(source, &rect);
      if (rc) {
         return rc;
      }
      if (*count == capacity) {
         return -ENOSPC;
      }
      regions[(*count)++] = (nv_copy_region){
          .src = source,
          .dst = &bindings->presentation,
          .rect = rect,
      };
   }
   return 0;
}

static int32_t nvdec_submit_impl(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings, nv_job* job, bool host_gate) {
   uint32_t value = dec->sequence + 1;
   bool needs_copy = nv_output_uses_copy(bindings->output) || nv_output_uses_copy(bindings->clean_output);
   nv_copy_region regions[3];
   uint32_t region_count = 0;
   if (needs_copy) {
      if (!dec->copy) {
         return -ENOTSUP;
      }
      int32_t rc = build_copy_regions(bindings, regions, &region_count,
                                  sizeof regions / sizeof *regions);
      if (rc) {
         return rc;
      }
   }
   int32_t rc = 0;
   uint32_t queued_words[512];
   nv_cmd_writer combined = {0};
   const nv_cmd_writer* submit_writer = writer;
   if (host_gate) {
      uint64_t gate_address = 0;
      rc = rm_semaphore_address(dec->done, NVDEC_HOST_GATE, &gate_address);
      if (rc) {
         return rc;
      }
      channel_writer_init(&combined, queued_words, sizeof queued_words / sizeof *queued_words);
      rc = channel_encode_semaphore(dec->channel, &combined, 0, dec->channel->ops->host_semaphore, NV_SEM_ACQUIRE, gate_address, value);
      if (!rc && writer->count > combined.capacity - combined.count) {
         rc = -ENOSPC;
      }
      if (!rc) {
         memcpy(&combined.words[combined.count], writer->words, writer->count * sizeof *writer->words);
         combined.count += writer->count;
         submit_writer = &combined;
      }
      if (rc) {
         return rc;
      }
   }

   if (job->channel_reservation_count && job->channel_reservations[0].active) {
      rc = channel_submit_reserved_with_release(dec->channel, &job->channel_reservations[0], submit_writer->words, submit_writer->count,
                                                NVDEC_SUBCHANNEL, NV_SEM_METHOD_VIDEO, dec->done, NVDEC_DECODED, value);
   } else {
      rc = channel_submit_with_release(dec->channel, submit_writer->words, submit_writer->count, NVDEC_SUBCHANNEL, NV_SEM_METHOD_VIDEO, dec->done,
                                       NVDEC_DECODED, value);
   }
   if (rc) {
      /* Nothing was queued; keep the channel for a later frame. */
      return rc;
   }
   dec->sequence = value;
   job->gpu_queued = true;

   nv_fence decoded = {0}, copy_done = {0}, final = {0};
   rc = nv_fence_assign(&decoded, dec->done, NVDEC_DECODED, value);
   bool copy_queued = false;
   if (rc) {
      nv_job_cancel_channel_reservations(job);
      nv_channel* queued[] = {dec->channel};
      nv_decoder_cancel(dec, queued, 1);
      return rc;
   }
   if (needs_copy) {
      if (!rc) {
         rc = nv_fence_assign(&copy_done, dec->done, NVDEC_COPIED, value);
      }
      if (!rc) {
         if (job->copy_reservation.active) {
            rc = nv_copy_submit_reserved(dec->copy, regions, region_count, &decoded, &copy_done, &job->copy_reservation);
         } else {
            rc = nv_copy_submit(dec->copy, regions, region_count, &decoded, &copy_done);
         }
      }
      if (!rc) {
         copy_queued = true;
         rc = nv_fence_copy(&final, &copy_done);
      }
   } else if (!rc) {
      rc = nv_fence_copy(&final, &decoded);
   }
   if (!rc) {
      rc = nv_fence_copy(&job->decode_fence, &decoded);
   }
   if (!rc) {
      rc = nv_fence_copy(&job->completion, &final);
   }
   if (!rc) {
      if (job->target_count > 1) {
         const nv_fence* clean = nv_output_uses_copy(bindings->clean_output) ? &copy_done : &decoded;
         const nv_fence* display = nv_output_uses_copy(bindings->output) ? &copy_done : &decoded;
         rc = nv_fence_copy(&job->target_fences[0], clean);
         if (!rc) {
            rc = nv_fence_copy(&job->target_fences[1], display);
         }
      } else {
         const nv_fence* display = nv_output_uses_copy(bindings->output) ? &copy_done : &decoded;
         rc = nv_fence_copy(&job->target_fences[0], display);
      }
   }
   nv_fence_clear(&decoded);
   nv_fence_clear(&copy_done);
   nv_fence_clear(&final);
   if (rc) {
      nv_job_cancel_channel_reservations(job);
      int32_t copy_rc = 0;
      if (copy_queued) {
         copy_rc = nv_copy_cancel(dec->copy);
      }
      nv_channel* queued[] = {dec->channel};
      nv_decoder_cancel(dec, queued, 1);
      if (copy_rc) {
         dec->quarantined = true;
      }
   }
   return rc;
}

int32_t nvdec_submit(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings, nv_job* job) {
   return nvdec_submit_impl(dec, writer, bindings, job, false);
}

int32_t nvdec_submit_with_host_gate(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings, nv_job* job) {
   return nvdec_submit_impl(dec, writer, bindings, job, true);
}
