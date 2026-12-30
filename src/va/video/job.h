#ifndef NV_JOB_H
#define NV_JOB_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "rm/channel.h"
#include "video/fence.h"
#include "video/picture.h"

typedef struct nv_job nv_job;
typedef struct nv_va_context nv_va_context;
typedef struct nv_driver nv_driver;
typedef struct nv_decoder_input nv_decoder_input;
typedef struct nv_decoder_aux nv_decoder_aux;

enum nv_job_state {
   NV_JOB_NEW,
   NV_JOB_QUEUED,
   NV_JOB_RETIRED,
   NV_JOB_FAILED,
};

enum {
   NV_JOB_MAX_TARGETS = 2,
   NV_JOB_MAX_STORAGES = NV_MAX_REFERENCES + 8,
};

typedef int32_t (*nv_job_retire_fn)(nv_job* job);
typedef void (*nv_job_release_fn)(nv_job* job);
typedef void (*nv_job_context_unref_fn)(nv_va_context* ctx);

/* Decode includes MSPDEC reconstruction. Presentation includes copies and MSPPP. */
enum nv_storage_use {
   NV_DECODE_READ = 1u << 0,
   NV_DECODE_WRITE = 1u << 1,
   NV_PRESENT_READ = 1u << 2,
   NV_PRESENT_WRITE = 1u << 3,
};

typedef struct nv_storage_access {
   nv_surface_storage* storage;
   nv_job* job;
   struct nv_storage_access* next;
   uint32_t uses;
} nv_storage_access;

typedef struct nv_job {
   nv_driver* drv;
   nv_va_context* ctx;
   uint64_t id;
   _Atomic uint32_t refs;
   nv_job* next;

   enum nv_job_state state;
   bool gpu_queued;
   int32_t result;
   nv_dimensions coded;

   /* Stage fences are distinct timeline points; copies share the semaphore. */
   nv_fence decode_fence;
   nv_fence completion;
   nv_fence target_fences[NV_JOB_MAX_TARGETS];

   nv_surface* targets[NV_JOB_MAX_TARGETS];
   uint64_t target_generations[NV_JOB_MAX_TARGETS];
   uint32_t target_count;

   nv_surface* references[NV_MAX_REFERENCES];
   uint64_t ref_generations[NV_MAX_REFERENCES];
   nv_job* dependencies[NV_MAX_REFERENCES + 2];
   uint32_t dependency_count;

   nv_storage_access accesses[NV_JOB_MAX_STORAGES];
   struct nv_job_registry* storage_registry;
   uint32_t storage_count;

   nv_channel_reservation channel_reservations[3];
   uint32_t channel_reservation_count;
   nv_channel_reservation copy_reservation;

   nv_decoder_input* input;
   nv_decoder_aux* aux;
   const void* next_state;
   void* backend;
   nv_job_retire_fn retire;
   nv_job_release_fn release_backend;
   nv_job_context_unref_fn context_unref;
} nv_job;

typedef struct nv_job_registry {
   pthread_mutex_t lock;
   nv_job* head;
   uint64_t next_id;
} nv_job_registry;

nv_job* nv_job_create(void);
void nv_job_ref(nv_job* job);
void nv_job_unref(nv_job* job);
int32_t nv_job_add_surface(nv_job* job, nv_surface* surface);
int32_t nv_job_add_storage(nv_job* job, nv_surface_storage* storage, uint32_t uses);
/* Reserve the entire set before queueing. On -EAGAIN, blocker receives
 * a pinned same-context presentation job. Registry removal releases the
 * reservation at retirement, independently of the lifetime of the pins. */
int32_t nv_job_reserve_storage(nv_job_registry* registry, nv_job* job, nv_job** blocker);
void nv_job_release_storage(nv_job* job);
/* Drop unreserved storage pins before replanning. */
void nv_job_reset_storage(nv_job* job);
int32_t nv_job_add_dependency(nv_job* job, nv_job* dependency);
void nv_job_release_dependencies(nv_job* job);
void nv_job_cancel_channel_reservations(nv_job* job);
const nv_fence* nv_job_target_fence(const nv_job* job, uint32_t index);

void nv_job_registry_init(nv_job_registry* registry);
void nv_job_registry_fini(nv_job_registry* registry);
uint64_t nv_job_registry_add(nv_job_registry* registry, nv_job* job);
nv_job* nv_job_registry_get(nv_job_registry* registry, uint64_t id);
bool nv_job_registry_remove(nv_job_registry* registry, nv_job* job);

#endif
