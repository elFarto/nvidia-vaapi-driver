#include "decoder.h"

#include <errno.h>
#include <stdint.h>

#include "nvdec/av1_nvdec.h"
#include "nvdec/h264_mspdec.h"
#include "nvdec/h264_nvdec.h"
#include "nvdec/h264_new_nvdec.h"
#include "nvdec/hevc_nvdec.h"
#include "nvdec/mpeg2_mspdec.h"
#include "nvdec/mpeg2_nvdec.h"
#include "nvdec/mpeg4_mspdec.h"
#include "nvdec/mpeg4_nvdec.h"
#include "nvdec/vc1_mspdec.h"
#include "nvdec/vc1_nvdec.h"
#include "nvdec/vp8_nvdec.h"
#include "nvdec/vp9_nvdec.h"

const nv_decoder_ops* nv_decoder_select(enum nv_decode_codec codec, const rm_profile* profile, bool cross_gpu) {
   static const nv_decoder_ops* const backends[] = {
       &nv_mpeg2_nvdec_ops, &nv_mpeg4_nvdec_ops, &nv_mpeg4_mspdec_ops, &nv_mpeg2_mspdec_ops, &nv_vc1_nvdec_ops,
       &nv_h264_new_nvdec_ops, &nv_h264_nvdec_ops, &nv_h264_mspdec_ops, &nv_hevc_nvdec_ops, &nv_vc1_mspdec_ops, &nv_vp8_nvdec_ops, &nv_vp9_nvdec_ops, &nv_av1_nvdec_ops,
   };
   for (size_t i = 0; i < sizeof backends / sizeof *backends; ++i) {
      const nv_decoder_ops* ops = backends[i];
      if (ops->codec == codec && ops->probe(profile, cross_gpu)) {
         return ops;
      }
   }
   return nullptr;
}

int32_t nv_decoder_start(nv_decoder* dec) {
   if (dec->opened) {
      return 0;
   }
   int32_t rc = dec->ops->open(dec);
   if (rc) {
      dec->ops->close(dec);
      return rc;
   }
   dec->opened = true;
   return 0;
}

void nv_decoder_close(nv_decoder* dec) {
   if (dec->opened) {
      dec->ops->close(dec);
      dec->opened = false;
   }
}

void nv_decoder_guard_move(nv_decoder_guard* dst, nv_decoder_guard* src) {
   if (!dst || !src || dst == src) {
      return;
   }
   rm_device* dev = src->dev;
   if (dev) {
      rm_memory_gpu_move(dev, &dst->gpu, &src->gpu);
   } else {
      dst->gpu = src->gpu;
      src->gpu = (rm_gpu_mapping){0};
   }
   dst->dev = src->dev;
   dst->present = src->present;
   dst->reconstruct = src->reconstruct;
   dst->channel = src->channel;
   dst->worker_copy = src->worker_copy;
   dst->done = src->done;
   dst->worker_timeline = src->worker_timeline;
   dst->aux = src->aux;
   dst->memory = src->memory;
   dst->cpu = src->cpu;
   *src = (nv_decoder_guard){0};
}

void nv_decoder_detach(nv_decoder* dec, nv_decoder_guard* guard) {
   if (!dec || !guard) {
      return;
   }
   *guard = (nv_decoder_guard){
       .dev = dec->dev,
       .present = dec->present,
       .reconstruct = dec->reconstruct,
       .channel = dec->channel,
       .done = dec->done,
       .aux = dec->aux,
   };
   dec->present = nullptr;
   dec->reconstruct = nullptr;
   dec->channel = nullptr;
   dec->done = nullptr;
   dec->aux = nullptr;
}

void nv_decoder_guard_release(nv_decoder_guard* guard) {
   if (!guard) {
      return;
   }
   if (guard->aux) {
      nv_decoder_aux_unref(guard->aux);
      guard->aux = nullptr;
   }
   if (!guard->dev) {
      *guard = (nv_decoder_guard){0};
      return;
   }
   rm_device* dev = guard->dev;
   if (guard->present) {
      channel_destroy(guard->present);
   }
   if (guard->reconstruct) {
      channel_destroy(guard->reconstruct);
   }
   if (guard->channel) {
      channel_destroy(guard->channel);
   }
   if (guard->worker_copy) {
      channel_destroy(guard->worker_copy);
   }
   if (guard->done) {
      rm_semaphore_destroy(guard->done);
   }
   if (guard->worker_timeline) {
      rm_semaphore_destroy(guard->worker_timeline);
   }
   if (guard->gpu.va) {
      rm_memory_gpu_unmap(dev, &guard->gpu);
   }
   if (guard->cpu.base) {
      rm_memory_cpu_unmap(guard->memory, &guard->cpu);
   }
   if (guard->memory) {
      rm_memory_unref(guard->memory);
   }
   *guard = (nv_decoder_guard){0};
}

bool nv_decoder_aux_growth_blocked(const nv_decoder* dec, const nv_picture* pic, uint64_t bytes) {
   return (nv_picture_has_references(pic) || pic->part == NV_SECOND_FIELD) && (!dec->aux || dec->aux->size < bytes);
}

int32_t nv_decoder_reserve_aux(nv_decoder* dec, uint64_t bytes) {
   if (dec->aux && dec->aux->size >= bytes) {
      return 0;
   }
   if (bytes > UINT64_MAX - 0xffff) {
      return -EOVERFLOW;
   }
   bytes = (bytes + 0xffff) & ~0xffffull;
   nv_decoder_aux* aux = nullptr;
   int32_t rc = nv_decoder_aux_alloc_local(dec->dev, bytes, &aux);
   if (rc) {
      return rc;
   }
   nv_decoder_aux_unref(dec->aux);
   dec->aux = aux;
   return 0;
}

int32_t nv_decoder_replace_aux_cpu(nv_decoder* dec, uint64_t bytes) {
   if (bytes > UINT64_MAX - 0xffff) {
      return -EOVERFLOW;
   }
   bytes = (bytes + 0xffff) & ~0xffffull;
   nv_decoder_aux* aux = nullptr;
   int32_t rc = nv_decoder_aux_alloc_cpu(dec->dev, bytes, &aux);
   if (rc) {
      return rc;
   }
   nv_decoder_aux_unref(dec->aux);
   dec->aux = aux;
   return 0;
}

int32_t nv_decoder_reserve_aux_cpu(nv_decoder* dec, uint64_t bytes) {
   if (dec->aux && dec->aux->size >= bytes && dec->aux->cpu.base) {
      return 0;
   }
   return nv_decoder_replace_aux_cpu(dec, bytes);
}

void nv_decoder_aux_pin(nv_decoder* dec, nv_job* job) {
   if (!dec || !job || !dec->aux || job->aux) {
      return;
   }
   nv_decoder_aux_ref(dec->aux);
   job->aux = dec->aux;
}

nv_job* nv_decoder_state_tail(const nv_decoder* dec) {
   return dec ? dec->state_tail : nullptr;
}

void nv_decoder_state_tail_set(nv_decoder* dec, nv_job* job) {
   if (dec) {
      dec->state_tail = job;
   }
}

void nv_decoder_state_tail_clear(nv_decoder* dec, nv_job* job) {
   if (dec && dec->state_tail == job) {
      dec->state_tail = nullptr;
   }
}

void nv_decoder_release(nv_decoder* dec) {
   nv_input_pool_fini(&dec->input_pool);
   nv_decoder_guard guard;
   nv_decoder_detach(dec, &guard);
   nv_decoder_guard_release(&guard);
   if (dec->guard.dev) {
      nv_decoder_guard_release(&dec->guard);
   }
   *dec = (nv_decoder){
       .ops = dec->ops,
       .dev = dec->dev,
       .copy = dec->copy,
       .coded = dec->coded,
       .input_pool = {.closing = true},
   };
}

bool nv_decoder_cancel(nv_decoder* dec, nv_channel* const* queued, uint32_t count) {
   bool stopped = true;
   for (uint32_t i = 0; i < count; ++i) {
      if (queued[i] && channel_stop(queued[i], true)) {
         stopped = false;
      }
   }
   if (stopped) {
      nv_decoder_close(dec);
      dec->failed = true;
      return true;
   }
   /* RM could not prove the channel is idle. Keep every channel and
    * GPU-visible allocation alive until teardown. */
   dec->failed = true;
   nv_decoder_detach(dec, &dec->guard);
   dec->quarantined = true;
   return false;
}

nv_decoder_input* nv_decoder_acquire_input(nv_decoder* dec, nv_job* job, uint64_t bytes) {
   if (!dec || !job || job->input) {
      return nullptr;
   }
   nv_decoder_input* input = nv_input_pool_acquire(&dec->input_pool, dec->dev, bytes);
   if (input) {
      job->input = input;
   }
   return input;
}
