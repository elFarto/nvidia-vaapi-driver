#include "submit.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

#include "driver.h"
#include "log.h"
#include "quarantine.h"
#include "video/job.h"
#include "video/submit.h"

/* Preserve reference slots for the backend, but lock each surface once. */
static uint32_t lock_picture(const nv_picture* pic, nv_surface** locked) {
   uint32_t count = 0;
   for (uint32_t i = 0; i < NV_MAX_REFERENCES + 2; ++i) {
      nv_surface* surface = i < NV_MAX_REFERENCES ? pic->refs[i] : i == NV_MAX_REFERENCES ? pic->target : pic->display_target;
      if (!surface) {
         continue;
      }
      uint32_t j = 0;
      while (j < count && (uintptr_t)locked[j] < (uintptr_t)surface) {
         ++j;
      }
      if (j < count && locked[j] == surface) {
         continue;
      }
      for (uint32_t k = count++; k > j; --k) {
         locked[k] = locked[k - 1];
      }
      locked[j] = surface;
   }
   for (uint32_t i = 0; i < count; ++i) {
      pthread_mutex_lock(&locked[i]->lock);
   }
   return count;
}

static uint32_t lock_outputs(nv_surface* const* outputs, uint32_t count, nv_surface** locked) {
   uint32_t locked_count = 0;
   for (uint32_t i = 0; i < count; ++i) {
      nv_surface* surface = outputs[i];
      if (!surface) {
         continue;
      }
      uint32_t j = 0;
      while (j < locked_count && (uintptr_t)locked[j] < (uintptr_t)surface) {
         ++j;
      }
      if (j < locked_count && locked[j] == surface) {
         continue;
      }
      for (uint32_t k = locked_count++; k > j; --k) {
         locked[k] = locked[k - 1];
      }
      locked[j] = surface;
   }
   for (uint32_t i = 0; i < locked_count; ++i) {
      pthread_mutex_lock(&locked[i]->lock);
   }
   return locked_count;
}

static void quarantine_job(nv_job* job, nv_decoder* dec) {
   /* The first job moves the guard. Other jobs on the same detached
    * channels must still retain their own pins if their fences time out. */
   if (dec->quarantined) {
      (void)nv_quarantine_add_job(job->drv, job, &dec->guard);
   }
}

static int32_t job_retire_callback(nv_job* job) {
   nv_va_context* ctx = job->ctx;
   if (!ctx || !ctx->decoder.ops || !ctx->decoder.ops->retire) {
      return 0;
   }
   return ctx->decoder.ops->retire(&ctx->decoder, job);
}

static void pin_surfaces(nv_job* job, const nv_picture* pic) {
   if (pic->target) {
      surface_ref(pic->target);
      job->targets[job->target_count++] = pic->target;
   }
   if (pic->display_target) {
      surface_ref(pic->display_target);
      job->targets[job->target_count++] = pic->display_target;
   }
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (pic->refs[i]) {
         surface_ref(pic->refs[i]);
         job->references[i] = pic->refs[i];
         job->ref_generations[i] = pic->refs[i]->generation;
      }
   }
}

static int32_t pin_storage(nv_job* job, const nv_picture* pic, const nv_picture_update* update, const nv_bindings* bindings) {
   const nv_surface_update* updates[] = {&update->target, &update->display_target};
   for (uint32_t i = 0; i < 2; ++i) {
      if (!updates[i]->surface) {
         continue;
      }
      const nv_surface_update* out = updates[i];
      enum nv_output_op op = i == 0 && pic->display_target ? bindings->clean_output : bindings->output;
      bool indirect = op != NV_OUTPUT_DIRECT;
      bool read_decode = indirect && (!out->display || op == NV_OUTPUT_COMPOSITE);
      if ((out->decode && nv_job_add_storage(job, out->decode, NV_DECODE_WRITE | (read_decode ? NV_PRESENT_READ : 0))) ||
          (out->display && nv_job_add_storage(job, out->display, NV_DECODE_WRITE | (indirect ? NV_PRESENT_READ : 0))) ||
          nv_job_add_storage(job, out->presentation, indirect ? NV_PRESENT_WRITE : NV_DECODE_WRITE)) {
         return -ENOSPC;
      }
   }
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (pic->refs[i] && nv_job_add_storage(job, pic->refs[i]->decode, NV_DECODE_READ)) {
         return -ENOSPC;
      }
   }
   return 0;
}

static int32_t add_pending_dependency(nv_job* job, uint64_t dependency_id) {
   if (!dependency_id) {
      return 0;
   }
   nv_job* dependency = nv_job_registry_get(&job->drv->jobs, dependency_id);
   if (!dependency) {
      return -EINVAL;
   }
   int32_t rc = nv_job_add_dependency(job, dependency);
   nv_job_unref(dependency);
   return rc;
}

static int32_t add_pending_dependencies(nv_job* job, const nv_picture* pic) {
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (pic->refs[i] && pic->refs[i]->pending_job) {
         int32_t rc = add_pending_dependency(job, pic->refs[i]->pending_job);
         if (rc) {
            return rc;
         }
      }
   }
   if (pic->part == NV_SECOND_FIELD && pic->target && pic->target->pending_job) {
      int32_t rc = add_pending_dependency(job, pic->target->pending_job);
      if (rc) {
         return rc;
      }
   }
   return 0;
}

static void record_writer(nv_surface* target, const nv_va_context* ctx, const nv_picture* pic) {
   nv_decode_history_set(&target->history, ctx->decoder.history);
   target->writer_job = 0;
   target->writer_id = ctx->id;
   target->writer_codec = ctx->decoder.ops->codec;
   target->writer_sequence = ctx->decoder.sequence;
   target->first_field = pic->part == NV_FIRST_FIELD;
   target->coded_width = pic->coded.width;
   target->coded_height = pic->coded.height;
}

static void publish_pending(nv_job* job, nv_va_context* ctx, const nv_picture* pic) {
   for (uint32_t i = 0; i < job->target_count; ++i) {
      nv_surface* target = job->targets[i];
      record_writer(target, ctx, pic);
      target->error = (nv_surface_error){0};
      target->content = NV_CONTENT_PENDING;
      target->writer_job = job->id;
      target->pending_job = job->id;
      target->generation = job->target_generations[i];
      const nv_fence* decode_fence = nv_fence_valid(&job->decode_fence) ? &job->decode_fence : nv_job_target_fence(job, i);
      const nv_fence* output_fence = nv_job_target_fence(job, i);
      surface_set_write_fences(target, decode_fence, decode_fence, output_fence);
   }
}

static void publish_result(nv_job* job, int32_t rc) {
   nv_surface* outputs[NV_JOB_MAX_TARGETS] = {0};
   for (uint32_t i = 0; i < job->target_count; ++i) {
      outputs[i] = job->targets[i];
   }
   nv_surface* locked[NV_JOB_MAX_TARGETS];
   uint32_t count = lock_outputs(outputs, job->target_count, locked);
   for (uint32_t i = 0; i < job->target_count; ++i) {
      nv_surface* target = job->targets[i];
      if (target->generation != job->target_generations[i]) {
         continue;
      }
      target->pending_job = 0;
      if (rc) {
         target->content = NV_CONTENT_FAILED;
         target->error = (nv_surface_error){
             .type = rc == -EIO ? NV_DECODE_ERROR_MB : NV_DECODE_ERROR_RESET,
         };
      } else {
         target->content = NV_CONTENT_READY;
         target->error = (nv_surface_error){0};
      }
   }
   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
}

static int32_t wait_job(nv_job* job) {
   if (!nv_fence_valid(&job->completion)) {
      return 0;
   }
   return nv_fence_wait(&job->completion, 2000);
}

static int32_t fail_queued_job(nv_job* job, int32_t result) {
   nv_va_context* ctx = job->ctx;
   nv_decoder* dec = ctx ? &ctx->decoder : nullptr;
   if (dec && !dec->quarantined) {
      bool copy_failed = false;
      if (dec->copy) {
         int32_t copy_rc = nv_copy_cancel(dec->copy);
         if (copy_rc) {
            copy_failed = true;
         }
      }
      nv_channel* queued[] = {dec->channel, dec->reconstruct, dec->present};
      nv_decoder_cancel(dec, queued, 3);
      if (copy_failed) {
         dec->quarantined = true;
      }
   }
   if (dec) {
      quarantine_job(job, dec);
   }
   job->result = result;
   job->state = NV_JOB_FAILED;
   publish_result(job, result);
   nv_job_release_dependencies(job);
   if (ctx) {
      nv_decoder_state_tail_clear(&ctx->decoder, job);
   }
   if (job->drv) {
      nv_job_registry_remove(&job->drv->jobs, job);
   }
   return result;
}

static int32_t retire_job_locked(nv_job* job) {
   if (!job) {
      return 0;
   }
   if (job->state != NV_JOB_QUEUED) {
      if (job->ctx) {
         nv_decoder_state_tail_clear(&job->ctx->decoder, job);
      }
      if (job->drv) {
         nv_job_registry_remove(&job->drv->jobs, job);
      }
      return job->result;
   }
   int32_t result = 0;
   for (uint32_t i = 0; i < job->dependency_count; ++i) {
      int32_t dep_result = retire_job_locked(job->dependencies[i]);
      if (dep_result && !result) {
         result = dep_result;
      }
   }
   int32_t wait_rc = wait_job(job);
   if (wait_rc) {
      int32_t fail_result = result ? result : (wait_rc == -ETIMEDOUT ? -ETIMEDOUT : -EIO);
      return fail_queued_job(job, fail_result);
   }
   if (!result) {
      result = job->retire ? job->retire(job) : 0;
   }
   job->result = result;
   job->state = result ? NV_JOB_FAILED : NV_JOB_RETIRED;
   publish_result(job, result);
   if (!result && job->ctx) {
      job->ctx->decoder.coded = job->coded;
   }
   nv_job_release_dependencies(job);
   if (job->ctx) {
      nv_decoder_state_tail_clear(&job->ctx->decoder, job);
   }
   if (job->drv) {
      nv_job_registry_remove(&job->drv->jobs, job);
   }
   return result;
}

static nv_job* registry_find_context_job(nv_driver* drv, nv_va_context* ctx) {
   nv_job* found = nullptr;
   pthread_mutex_lock(&drv->jobs.lock);
   for (nv_job* job = drv->jobs.head; job; job = job->next) {
      if (job->ctx == ctx) {
         nv_job_ref(job);
         found = job;
         break;
      }
   }
   pthread_mutex_unlock(&drv->jobs.lock);
   return found;
}

void nv_va_drain_context_jobs(nv_driver* drv, nv_va_context* ctx) {
   if (!drv || !ctx) {
      return;
   }
   for (;;) {
      nv_job* job = registry_find_context_job(drv, ctx);
      if (!job) {
         return;
      }
      pthread_mutex_lock(&ctx->lock);
      if (job->state == NV_JOB_QUEUED) {
         (void)retire_job_locked(job);
      } else if (job->drv) {
         nv_job_registry_remove(&job->drv->jobs, job);
      }
      pthread_mutex_unlock(&ctx->lock);
      nv_job_unref(job);
   }
}

void nv_va_drain_all_jobs(nv_driver* drv) {
   if (!drv) {
      return;
   }
   for (;;) {
      nv_job* job = nullptr;
      pthread_mutex_lock(&drv->jobs.lock);
      if (drv->jobs.head) {
         job = drv->jobs.head;
         nv_job_ref(job);
      }
      pthread_mutex_unlock(&drv->jobs.lock);
      if (!job) {
         return;
      }
      nv_va_context* ctx = job->ctx;
      if (ctx) {
         pthread_mutex_lock(&ctx->lock);
         if (job->state == NV_JOB_QUEUED) {
            (void)retire_job_locked(job);
         } else if (job->drv) {
            nv_job_registry_remove(&job->drv->jobs, job);
         }
         pthread_mutex_unlock(&ctx->lock);
      } else if (job->drv) {
         nv_job_registry_remove(&job->drv->jobs, job);
      }
      nv_job_unref(job);
   }
}

int32_t nv_va_retire_job(nv_driver* drv, uint64_t job_id) {
   if (!drv || !job_id) {
      return 0;
   }
   nv_job* job = nv_job_registry_get(&drv->jobs, job_id);
   if (!job) {
      return 0;
   }
   nv_va_context* ctx = job->ctx;
   int32_t result = job->result;
   if (ctx) {
      pthread_mutex_lock(&ctx->lock);
      result = retire_job_locked(job);
      pthread_mutex_unlock(&ctx->lock);
   } else {
      nv_job_registry_remove(&drv->jobs, job);
   }
   nv_job_unref(job);
   return result;
}

/* Keep the consumer context locked, but never block acquiring a second
 * context. Opposite-direction submissions can otherwise deadlock. No
 * surface or registry locks are held during producer retirement. */
static VAStatus retire_foreign_writer(nv_va_context* ctx, uint64_t id) {
   nv_job* job = nv_job_registry_get(&ctx->drv->jobs, id);
   if (!job) {
      /* Another waiter retired it. Recheck the published result below. */
      return VA_STATUS_SUCCESS;
   }
   nv_va_context* producer = job->ctx;
   VAStatus status = VA_STATUS_SUCCESS;
   if (!producer || producer == ctx) {
      status = VA_STATUS_ERROR_INVALID_SURFACE;
   } else if (pthread_mutex_trylock(&producer->lock)) {
      status = VA_STATUS_ERROR_SURFACE_BUSY;
   } else {
      NV_LOG(NV_LOG_DEBUG, "retiring foreign writer %llu before decode", (unsigned long long)id);
      int32_t rc = retire_job_locked(job);
      pthread_mutex_unlock(&producer->lock);
      if (rc) {
         status = rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_DECODING_ERROR;
      }
   }
   nv_job_unref(job);
   return status;
}

typedef struct foreign_refs {
   uint64_t writers[NV_MAX_REFERENCES];
   uint64_t pending[NV_MAX_REFERENCES];
   uint32_t count;
} foreign_refs;

static VAStatus validate_picture_locked(nv_va_context* ctx, nv_decoder* dec, const nv_picture* pic, nv_surface* const* outputs,
                                        foreign_refs* foreign, bool preflight) {
   for (uint32_t i = 0; i < 2 && outputs[i]; ++i) {
      const nv_surface* target = outputs[i];
      if (target->width < pic->coded.width || target->height < pic->coded.height ||
          (pic->part == NV_SECOND_FIELD && (!target->first_field || target->writer_id != ctx->id || target->writer_sequence != dec->sequence ||
                                            nv_surface_decode_failed(target) || target->coded_width != pic->coded.width || target->coded_height != pic->coded.height))) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
   }
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      const nv_surface* ref = pic->refs[i];
      if (!ref) {
         continue;
      }
      if (ref == pic->target || ref == pic->display_target || !ref->decode || ref->first_field || nv_surface_decode_failed(ref) ||
          (!dec->ops->variable_reference_size && (ref->coded_width != pic->coded.width || ref->coded_height != pic->coded.height))) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      if (ref->writer_id == ctx->id) {
         continue;
      }
      bool pending = ref->pending_job != 0;
      if (!ref->writer_id || !ref->writer_job || ref->dev != dec->dev || ref->writer_codec != dec->ops->codec ||
          !dec->ops->allow_foreign_references || !dec->ops->allow_foreign_references(pic, pending)) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      /* Planning can drop and reacquire the locks several times. Never
       * substitute a newer reconstruction for the one we checked. */
      if (!preflight && foreign->writers[i] != ref->writer_job) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      foreign->writers[i] = ref->writer_job;
      if (!pending) {
         if (ref->content != NV_CONTENT_READY) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
         }
         continue;
      }
      if (!preflight || ref->content != NV_CONTENT_PENDING || ref->pending_job != ref->writer_job) {
         return VA_STATUS_ERROR_INVALID_SURFACE;
      }
      uint32_t j = 0;
      while (j < foreign->count && foreign->pending[j] != ref->pending_job) {
         ++j;
      }
      if (j == foreign->count) {
         foreign->pending[foreign->count++] = ref->pending_job;
      }
   }
   return VA_STATUS_SUCCESS;
}

static int32_t reserve_decoder_channels(nv_decoder* dec, nv_job* job) {
   nv_channel* channels[3];
   uint32_t count = 0;
   if (dec->reconstruct || dec->present) {
      if (dec->channel) {
         channels[count++] = dec->channel;
      }
      if (dec->reconstruct) {
         channels[count++] = dec->reconstruct;
      }
      if (dec->present) {
         channels[count++] = dec->present;
      }
   } else if (dec->channel) {
      channels[count++] = dec->channel;
   }
   for (uint32_t i = 0; i < count; ++i) {
      int32_t rc = channel_reserve_wait(channels[i], &job->channel_reservations[i], 2000);
      if (rc) {
         for (uint32_t j = 0; j < i; ++j) {
            channel_reservation_cancel(&job->channel_reservations[j]);
         }
         return rc;
      }
      job->channel_reservation_count = i + 1;
   }
   return 0;
}

VAStatus nv_va_submit_picture(nv_va_context* ctx, const nv_picture* pic) {
   nv_decoder* dec = &ctx->decoder;
   nv_surface* outputs[] = {pic->target, pic->display_target};
   const nv_decode_codec_caps* caps = &ctx->drv->profiles.hardware.codecs[ctx->config.desc.codec];
   if (!nv_decode_picture_fits(caps, pic->coded.width, pic->coded.height)) {
      return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
   }
   if (dec->failed) {
      return VA_STATUS_ERROR_DECODING_ERROR;
   }
   if (!pic->target || pic->display_target == pic->target) {
      return VA_STATUS_ERROR_INVALID_SURFACE;
   }
   nv_surface* locked[NV_MAX_REFERENCES + 2];
   uint32_t count = lock_picture(pic, locked);
   foreign_refs foreign = {0};
   VAStatus status = validate_picture_locked(ctx, dec, pic, outputs, &foreign, true);
   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }

   for (uint32_t i = 0; i < foreign.count; ++i) {
      status = retire_foreign_writer(ctx, foreign.pending[i]);
      if (status != VA_STATUS_SUCCESS) {
         return status;
      }
   }

   nv_job* job = nv_job_create();
   if (!job) {
      return VA_STATUS_ERROR_ALLOCATION_FAILED;
   }
   job->drv = ctx->drv;
   job->ctx = ctx;
   job->retire = job_retire_callback;
   job->context_unref = nv_va_context_unref;
   job->coded = pic->coded;
   nv_va_context_ref(ctx);
   int32_t rc = nv_decoder_start(dec);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "open %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
      nv_job_unref(job);
      return VA_STATUS_ERROR_OPERATION_FAILED;
   }
   rc = reserve_decoder_channels(dec, job);
   if (rc) {
      status = rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
      nv_job_unref(job);
      return status;
   }

   count = 0;
   nv_bindings bindings;
   nv_picture_update update;
   bool update_staged = false;
   bool copy_reserved = false;

   for (;;) {
      count = lock_picture(pic, locked);
      status = validate_picture_locked(ctx, dec, pic, outputs, &foreign, false);
      if (status != VA_STATUS_SUCCESS) {
         goto done;
      }

      rc = nv_prepare_picture_locked(&ctx->drv->presentation, dec, pic, &bindings, &update);
      if (rc) {
         NV_LOG(NV_LOG_ERROR, "prepare %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
         status = rc == -ENOTSUP ? VA_STATUS_ERROR_UNIMPLEMENTED : rc == -EINVAL ? VA_STATUS_ERROR_INVALID_SURFACE : VA_STATUS_ERROR_ALLOCATION_FAILED;
         goto done;
      }
      update_staged = true;

      bool needs_copy = nv_output_uses_copy(bindings.output) || nv_output_uses_copy(bindings.clean_output);
      if (needs_copy && !copy_reserved) {
         if (!dec->copy) {
            status = VA_STATUS_ERROR_UNIMPLEMENTED;
            goto done;
         }
         rc = nv_copy_context_reserve(dec->copy, &job->copy_reservation);
         if (rc == -EAGAIN) {
            nv_finish_picture_locked(&update, false);
            update_staged = false;
            while (count) {
               pthread_mutex_unlock(&locked[--count]->lock);
            }
            rc = nv_copy_context_reserve_wait(dec->copy, &job->copy_reservation, 2000);
            if (rc) {
               status = rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
               goto done;
            }
            copy_reserved = true;
            continue;
         }
         if (rc) {
            status = rc == -ENOTSUP ? VA_STATUS_ERROR_UNIMPLEMENTED : VA_STATUS_ERROR_OPERATION_FAILED;
            goto done;
         }
         copy_reserved = true;
      } else if (!needs_copy && copy_reserved) {
         channel_reservation_cancel(&job->copy_reservation);
         copy_reserved = false;
      }
      if (pin_storage(job, pic, &update, &bindings)) {
         status = VA_STATUS_ERROR_ALLOCATION_FAILED;
         goto done;
      }
      nv_job* blocker = nullptr;
      rc = nv_job_reserve_storage(&ctx->drv->jobs, job, &blocker);
      if (!rc) {
         break;
      }
      if (rc != -EAGAIN) {
         status = rc == -EBUSY ? VA_STATUS_ERROR_SURFACE_BUSY : VA_STATUS_ERROR_DECODING_ERROR;
         goto done;
      }

      /* A previous copy or MSPPP read can outlive reconstruction. Drop
       * provisional bindings and revalidate every surface after the wait. */
      nv_job_reset_storage(job);
      nv_finish_picture_locked(&update, false);
      update_staged = false;
      while (count) {
         pthread_mutex_unlock(&locked[--count]->lock);
      }
      rc = wait_job(blocker);
      nv_job_unref(blocker);
      if (rc) {
         status = rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_OPERATION_FAILED;
         goto done;
      }
   }

   for (uint32_t i = 0; i < 2 && outputs[i]; ++i) {
      job->target_generations[i] = outputs[i]->generation + 1;
   }
   pin_surfaces(job, pic);
   if (add_pending_dependencies(job, pic)) {
      status = VA_STATUS_ERROR_INVALID_SURFACE;
      goto done;
   }

   uint32_t sequence = dec->sequence;
   rc = dec->ops->decode(dec, pic, &bindings, job);
   if (rc) {
      quarantine_job(job, dec);
      bool committed = job->gpu_queued || dec->failed || dec->sequence != sequence;
      nv_finish_picture_locked(&update, false);
      update_staged = false;
      if (committed) {
         for (uint32_t i = 0; i < 2 && outputs[i]; ++i) {
            nv_surface* target = outputs[i];
            record_writer(target, ctx, pic);
            target->content = NV_CONTENT_FAILED;
            target->error = (nv_surface_error){.type = rc == -EIO ? NV_DECODE_ERROR_MB : NV_DECODE_ERROR_RESET};
            target->pending_job = 0;
            ++target->generation;
         }
      }
      NV_LOG(NV_LOG_ERROR, "decode %s: %s (%d)", dec->ops->name, rm_error_string(rc), rc);
      status = VA_STATUS_ERROR_DECODING_ERROR;
      goto done;
   }
   job->gpu_queued = true;
   job->state = NV_JOB_QUEUED;
   if (!nv_job_registry_add(&ctx->drv->jobs, job)) {
      nv_channel* queued[] = {dec->channel, dec->reconstruct, dec->present};
      nv_decoder_cancel(dec, queued, 3);
      quarantine_job(job, dec);
      status = VA_STATUS_ERROR_OPERATION_FAILED;
      goto done;
   }

   nv_finish_picture_locked(&update, true);
   update_staged = false;
   publish_pending(job, ctx, pic);

   /* Snapshot both outputs under their locks. Some DMA-BUF consumers
    * sample the image without first calling vaSyncSurface. */
   bool wait = ctx->drv->wait_on_end_picture &&
               (pic->target->exported || (pic->display_target && pic->display_target->exported));

   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
   count = 0;

   if (dec->ops->job_queued) {
      dec->ops->job_queued(dec, job);
   }
   status = VA_STATUS_SUCCESS;
   if (wait) {
      NV_LOG(NV_LOG_DEBUG, "waiting for exported output at vaEndPicture");
      rc = retire_job_locked(job);
      if (rc) {
         status = rc == -ETIMEDOUT ? VA_STATUS_ERROR_TIMEDOUT : VA_STATUS_ERROR_DECODING_ERROR;
      }
   }
   nv_job_unref(job);
   job = nullptr;
done:
   if (update_staged) {
      nv_finish_picture_locked(&update, false);
   }
   if (job) {
      nv_job_release_storage(job);
      nv_decoder_state_tail_clear(dec, job);
      nv_job_cancel_channel_reservations(job);
      nv_job_unref(job);
   }
   while (count) {
      pthread_mutex_unlock(&locked[--count]->lock);
   }
   return status;
}
