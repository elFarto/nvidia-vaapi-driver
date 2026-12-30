#ifndef NV_VIDEO_JOB_WORKER_H
#define NV_VIDEO_JOB_WORKER_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "rm/semaphore.h"
#include "video/fence.h"
#include "video/job.h"

typedef struct nv_job_worker nv_job_worker;
typedef struct nv_job_worker_item nv_job_worker_item;

typedef struct nv_job_worker_ops {
   /* Called on the worker thread after the item's predecessor fence completes
    * and before the host gate is released. */
   int32_t (*prepare)(void* context, nv_job* job);
   /* Called after the host gate is released. May wait for the job's decode
    * fence; return -ECANCELED when worker stop interrupted the wait. */
   int32_t (*finish)(void* context, nv_job* job, int32_t prepare_error);
} nv_job_worker_ops;

struct nv_job_worker_item {
   nv_job_worker_item* next;
   nv_job* job; /* strong reference while queued or being processed */
   nv_fence wait_fence;
   _Atomic int32_t error;
   uint32_t gate_value;
};

struct nv_job_worker {
   pthread_mutex_t lock;
   pthread_cond_t cond;
   pthread_t thread;
   const nv_job_worker_ops* ops;
   void* context;
   nv_job_worker_item* head;
   nv_job_worker_item* tail;
   nv_job* stopped_job;
   rm_semaphore* gate;
   uint32_t gate_slot;
   bool initialized;
   bool started;
   atomic_bool stop;
};

int32_t nv_job_worker_init(nv_job_worker* worker, const nv_job_worker_ops* ops, void* context, rm_semaphore* gate, uint32_t gate_slot);
void nv_job_worker_stop(nv_job_worker* worker);
void nv_job_worker_destroy(nv_job_worker* worker);
void nv_job_worker_queued(nv_job_worker* worker, nv_job_worker_item* item, nv_job* job);
int32_t nv_job_worker_wait(nv_job_worker* worker, const nv_fence* fence);
int32_t nv_job_worker_item_error(const nv_job_worker_item* item);
rm_semaphore* nv_job_worker_gate(const nv_job_worker* worker);

#endif
