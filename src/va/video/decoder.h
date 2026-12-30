#ifndef NV_DECODER_H
#define NV_DECODER_H

#include <stdint.h>
#include "rm/channel.h"
#include "rm/decode_caps.h"
#include "rm/memory.h"
#include "drm/device.h"
#include "video/aux.h"
#include "video/fence.h"
#include "video/input.h"
#include "video/job.h"
#include "video/picture.h"

typedef struct nv_decoder nv_decoder;
typedef struct nv_copy_context nv_copy_context;

enum nv_output_op {
   NV_OUTPUT_DIRECT,
   NV_OUTPUT_MSPPP,
   NV_OUTPUT_COPY,
   NV_OUTPUT_COMPOSITE,
};

static inline bool nv_output_uses_copy(enum nv_output_op output) {
   return output == NV_OUTPUT_COPY || output == NV_OUTPUT_COMPOSITE;
}

typedef struct nv_decode_plan {
   nv_surface_alloc reconstruction;
   nv_surface_alloc display;       /* zero fourcc when reconstruction is the only output */
   enum nv_output_op output;       /* display (or reconstruction) to presentation */
   enum nv_output_op clean_output; /* reconstruction to its own client target */
} nv_decode_plan;

/* Layout is borrowed while the picture is locked. A zero size denotes an unbound slot. */
typedef struct nv_image_view {
   uint64_t va;
   uint64_t size;
   const nv_layout* layout;
   nv_dimensions coded; /* Picture bindings only, independent of allocation padding. */
} nv_image_view;

typedef struct nv_rect {
   uint32_t x, y, width, height;
} nv_rect;

typedef struct nv_bindings {
   enum nv_output_op output;       /* display (or reconstruction) to presentation */
   enum nv_output_op clean_output; /* reconstruction to its own client target */
   nv_image_view target;
   nv_image_view refs[NV_MAX_REFERENCES];
   nv_image_view display;
   nv_image_view presentation;       /* final output, possibly aliased */
   nv_image_view clean_presentation; /* only for two client targets */
} nv_bindings;

typedef struct nv_decoder_ops {
   const char* name;
   enum nv_decode_codec codec;
   bool (*probe)(const rm_profile* profile, bool cross_gpu);
   int32_t (*open)(nv_decoder* dec);
   /* Pure checks on the proposed or already published destination. */
   int32_t (*plan)(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* presentation, const nv_surface_alloc* display_presentation,
               nv_decode_plan* out);
   bool variable_reference_size;
   /* Opt in to foreign reconstructions and optional producer retirement. The backend verifies
    * any required codec history before submitting commands. */
   bool (*allow_foreign_references)(const nv_picture* pic, bool pending);
   bool (*reference_compatible)(nv_dimensions coded, const nv_surface_alloc* target, nv_dimensions ref_coded, const nv_surface_alloc* ref);
   /* Build and queue commands. Must not wait. */
   int32_t (*decode)(nv_decoder* dec, const nv_picture* pic, const nv_bindings* bindings, nv_job* job);
   /* Validate status and commit CPU state after job->completion. */
   int32_t (*retire)(nv_decoder* dec, nv_job* job);
   void (*close)(nv_decoder* dec);
   /* Called after a job is published and may be processed by a backend worker. */
   void (*job_queued)(nv_decoder* dec, nv_job* job);
   /* Stop and release worker-held job references after all context jobs drain. */
   void (*drain_worker)(nv_decoder* dec);
} nv_decoder_ops;

/* Detached GPU-visible decoder allocations retained when RM could not prove
 * that a channel stopped. Released only after channel shutdown or device
 * teardown. */
typedef struct nv_decoder_guard {
   rm_device* dev;
   nv_channel *present, *reconstruct, *channel;
   nv_channel* worker_copy;
   rm_semaphore* done;
   rm_semaphore* worker_timeline;
   nv_decoder_aux* aux;
   rm_gpu_mapping gpu;
   rm_memory* memory;
   rm_cpu_mapping cpu;
} nv_decoder_guard;

struct nv_decoder {
   nv_decode_history* history;
   const nv_decoder_ops* ops;
   bool opened;
   void* private_data; /* backend state, owned between open and close */
   rm_device* dev;
   nv_drm_device_info drm_info; /* decode device metadata for native modifiers */
   bool have_drm_info;
   nv_dimensions coded; /* last successful picture */
   const struct nvdec_features* nvdec; /* selected at NVDEC open */
   nv_channel* channel;
   nv_channel* reconstruct; /* MSPDEC */
   nv_channel* present;     /* MSPPP */
   nv_copy_context* copy;   /* device-owned DMA copy channel */
   rm_semaphore* done;
   uint32_t sequence;
   nv_decoder_aux* aux; /* decoder-owned state, pinned by in-flight jobs */
   nv_input_pool input_pool; /* per-job input workspaces, reused after retirement */
   nv_job* state_tail; /* weak pointer to latest queued state-bearing job */
   bool failed;      /* no further submissions until the context is recreated */
   bool quarantined; /* channel stop unconfirmed, including after guard transfer */
   nv_decoder_guard guard;
};

const nv_decoder_ops* nv_decoder_select(enum nv_decode_codec codec, const rm_profile* profile, bool cross_gpu);
int32_t nv_decoder_start(nv_decoder* dec);
void nv_decoder_close(nv_decoder* dec);

void nv_decoder_detach(nv_decoder* dec, nv_decoder_guard* guard);
void nv_decoder_guard_move(nv_decoder_guard* dst, nv_decoder_guard* src);
void nv_decoder_guard_release(nv_decoder_guard* guard);
void nv_decoder_release(nv_decoder* dec);
/* Cancel queued work after a wait timeout or partial submission failure.
 * Stops only channels that may have queued commands. Returns true when every
 * channel stopped cleanly and was destroyed; returns false when resources
 * were detached into dec->guard for quarantine. Marks dec failed either way. */
bool nv_decoder_cancel(nv_decoder* dec, nv_channel* const* queued, uint32_t count);
/* Growing aux would discard decoder history still needed by a reference or
 * the pending second field. */
bool nv_decoder_aux_growth_blocked(const nv_decoder* dec, const nv_picture* pic, uint64_t bytes);
int32_t nv_decoder_reserve_aux(nv_decoder* dec, uint64_t bytes);
int32_t nv_decoder_reserve_aux_cpu(nv_decoder* dec, uint64_t bytes);
int32_t nv_decoder_replace_aux_cpu(nv_decoder* dec, uint64_t bytes);
nv_job* nv_decoder_state_tail(const nv_decoder* dec);
void nv_decoder_state_tail_set(nv_decoder* dec, nv_job* job);
void nv_decoder_state_tail_clear(nv_decoder* dec, nv_job* job);
/* Pin the decoder's current auxiliary allocation to the job. */
void nv_decoder_aux_pin(nv_decoder* dec, nv_job* job);
/* Acquire a pooled input workspace owned by job until its release. */
nv_decoder_input* nv_decoder_acquire_input(nv_decoder* dec, nv_job* job, uint64_t bytes);

#endif
