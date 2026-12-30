#include "job_worker.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>

static void* worker_thread(void* arg) {
   nv_job_worker* worker = arg;
   for (;;) {
      pthread_mutex_lock(&worker->lock);
      while (!atomic_load_explicit(&worker->stop, memory_order_acquire) && !worker->head) {
         pthread_cond_wait(&worker->cond, &worker->lock);
      }
      if (atomic_load_explicit(&worker->stop, memory_order_acquire)) {
         pthread_mutex_unlock(&worker->lock);
         break;
      }
      nv_job_worker_item* item = worker->head;
      worker->head = item->next;
      if (!worker->head) {
         worker->tail = nullptr;
      }
      item->next = nullptr;
      pthread_mutex_unlock(&worker->lock);

      nv_job* job = item->job;
      int32_t rc = 0;
      if (nv_fence_valid(&item->wait_fence)) {
         rc = nv_job_worker_wait(worker, &item->wait_fence);
      }
      bool stopped = rc == -ECANCELED;
      if (!stopped && !rc && worker->ops->prepare) {
         rc = worker->ops->prepare(worker->context, job);
      }
      atomic_store_explicit(&item->error, rc, memory_order_release);
      if (worker->gate) {
         (void)rm_semaphore_write(worker->gate, worker->gate_slot, item->gate_value);
      }
      if (!stopped && worker->ops->finish) {
         int32_t finish_rc = worker->ops->finish(worker->context, job, rc);
         if (finish_rc == -ECANCELED) {
            stopped = true;
         } else if (finish_rc && !atomic_load_explicit(&item->error, memory_order_relaxed)) {
            atomic_store_explicit(&item->error, finish_rc, memory_order_release);
         }
      }
      nv_fence_clear(&item->wait_fence);
      item->job = nullptr;
      if (stopped) {
         pthread_mutex_lock(&worker->lock);
         worker->stopped_job = job;
         pthread_mutex_unlock(&worker->lock);
         break;
      }
      if (job) {
         nv_job_unref(job);
      }
   }
   return nullptr;
}

int32_t nv_job_worker_init(nv_job_worker* worker, const nv_job_worker_ops* ops, void* context, rm_semaphore* gate, uint32_t gate_slot) {
   if (!worker || !ops || !gate) {
      return -EINVAL;
   }
   memset(worker, 0, sizeof *worker);
   worker->ops = ops;
   worker->context = context;
   atomic_init(&worker->stop, false);
   int32_t rc = pthread_mutex_init(&worker->lock, nullptr);
   if (rc) {
      return -rc;
   }
   rc = pthread_cond_init(&worker->cond, nullptr);
   if (rc) {
      pthread_mutex_destroy(&worker->lock);
      return -rc;
   }
   rc = rm_semaphore_ref(gate);
   if (rc) {
      pthread_cond_destroy(&worker->cond);
      pthread_mutex_destroy(&worker->lock);
      return rc;
   }
   worker->gate = gate;
   worker->gate_slot = gate_slot;
   rc = pthread_create(&worker->thread, nullptr, worker_thread, worker);
   if (rc) {
      rm_semaphore_unref(worker->gate);
      pthread_cond_destroy(&worker->cond);
      pthread_mutex_destroy(&worker->lock);
      memset(worker, 0, sizeof *worker);
      return -rc;
   }
   worker->initialized = true;
   worker->started = true;
   return 0;
}

void nv_job_worker_stop(nv_job_worker* worker) {
   if (!worker || !worker->initialized) {
      return;
   }
   pthread_mutex_lock(&worker->lock);
   atomic_store_explicit(&worker->stop, true, memory_order_release);
   pthread_cond_broadcast(&worker->cond);
   pthread_mutex_unlock(&worker->lock);
   if (worker->started) {
      pthread_join(worker->thread, nullptr);
      worker->started = false;
   }
   if (worker->gate) {
      rm_semaphore_unref(worker->gate);
      worker->gate = nullptr;
   }
   pthread_mutex_lock(&worker->lock);
   nv_job* stopped_job = worker->stopped_job;
   worker->stopped_job = nullptr;
   nv_job_worker_item* item = worker->head;
   worker->head = nullptr;
   worker->tail = nullptr;
   pthread_mutex_unlock(&worker->lock);
   if (stopped_job) {
      nv_job_unref(stopped_job);
   }
   while (item) {
      nv_job_worker_item* next = item->next;
      item->next = nullptr;
      nv_job* job = item->job;
      item->job = nullptr;
      if (job) {
         nv_job_unref(job);
      }
      item = next;
   }
}

void nv_job_worker_destroy(nv_job_worker* worker) {
   if (!worker || !worker->initialized) {
      return;
   }
   nv_job_worker_stop(worker);
   pthread_cond_destroy(&worker->cond);
   pthread_mutex_destroy(&worker->lock);
   worker->initialized = false;
}

void nv_job_worker_queued(nv_job_worker* worker, nv_job_worker_item* item, nv_job* job) {
   if (!worker || !worker->initialized || !worker->started || !item || !job) {
      return;
   }
   atomic_init(&item->error, 0);
   item->job = job;
   item->next = nullptr;
   nv_job_ref(job);
   pthread_mutex_lock(&worker->lock);
   if (worker->tail) {
      worker->tail->next = item;
   } else {
      worker->head = item;
   }
   worker->tail = item;
   pthread_cond_signal(&worker->cond);
   pthread_mutex_unlock(&worker->lock);
}

int32_t nv_job_worker_wait(nv_job_worker* worker, const nv_fence* fence) {
   if (!worker || !nv_fence_valid(fence)) {
      return -EINVAL;
   }
   for (;;) {
      if (atomic_load_explicit(&worker->stop, memory_order_acquire)) {
         return -ECANCELED;
      }
      int32_t rc = nv_fence_wait(fence, 100);
      if (rc != -ETIMEDOUT) {
         return rc;
      }
   }
}

int32_t nv_job_worker_item_error(const nv_job_worker_item* item) {
   if (!item) {
      return -EINVAL;
   }
   return atomic_load_explicit(&item->error, memory_order_acquire);
}

rm_semaphore* nv_job_worker_gate(const nv_job_worker* worker) {
   return worker && worker->initialized ? worker->gate : nullptr;
}
