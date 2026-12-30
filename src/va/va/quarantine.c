#include "quarantine.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "driver.h"
#include "log.h"
#include "video/input.h"
#include "video/surface.h"

enum { NV_QUARANTINE_MAX_STORAGES = NV_JOB_MAX_STORAGES };

typedef struct nv_quarantine_node {
   struct nv_quarantine_node* next;
   nv_decoder_guard decoder;
   nv_decoder_aux* aux;
   nv_surface* surfaces[NV_MAX_REFERENCES + 2];
   uint32_t surface_count;
   nv_surface_storage* storages[NV_QUARANTINE_MAX_STORAGES];
   uint32_t storage_count;
} nv_quarantine_node;

/* A failed stop leaves DMA possible even after the job is unregistered.
 * Block subsequent use and retain the exact allocations until RM teardown. */
static void quarantine_storages(nv_driver* drv, nv_surface_storage* const* storages, uint32_t count) {
   pthread_mutex_lock(&drv->jobs.lock);
   for (uint32_t i = 0; i < count; ++i) {
      storages[i]->quarantined = true;
      surface_storage_ref(storages[i]);
   }
   pthread_mutex_unlock(&drv->jobs.lock);
}

bool nv_quarantine_add_job(nv_driver* drv, nv_job* job, nv_decoder_guard* guard) {
   if (!drv || !job || !guard) {
      return false;
   }
   nv_surface_storage* storages[NV_JOB_MAX_STORAGES];
   for (uint32_t i = 0; i < job->storage_count; ++i) {
      storages[i] = job->accesses[i].storage;
   }
   quarantine_storages(drv, storages, job->storage_count);
   nv_quarantine_node* node = calloc(1, sizeof *node);
   if (!node) {
      nv_job_ref(job);
      NV_LOG(NV_LOG_ERROR, "failed to track quarantined job resources; retaining job and decoder guard");
      return false;
   }
   uint32_t surface_count = 0;
   for (uint32_t i = 0; i < job->target_count; ++i) {
      if (job->targets[i]) {
         surface_ref(job->targets[i]);
         node->surfaces[surface_count++] = job->targets[i];
      }
   }
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (job->references[i]) {
         surface_ref(job->references[i]);
         node->surfaces[surface_count++] = job->references[i];
      }
   }
   memcpy(node->storages, storages, job->storage_count * sizeof *storages);
   node->storage_count = job->storage_count;
   nv_decoder_guard_move(&node->decoder, guard);
   if (!node->decoder.dev) {
      node->decoder.dev = drv->rm;
   }
   if (job->aux) {
      nv_decoder_aux_ref(job->aux);
      node->aux = job->aux;
   }
   if (job->input) {
      nv_decoder_input_detach(job->input, &node->decoder.gpu, &node->decoder.cpu, &node->decoder.memory);
      job->input = nullptr;
   }
   node->surface_count = surface_count;
   pthread_mutex_lock(&drv->lock);
   node->next = drv->quarantine;
   drv->quarantine = node;
   pthread_mutex_unlock(&drv->lock);
   NV_LOG(NV_LOG_ERROR, "quarantined failed job until teardown (%u surface(s), %u storage(s))", surface_count, node->storage_count);
   return true;
}

bool nv_quarantine_add_storages(nv_driver* drv, nv_surface_storage* const* storages, uint32_t count) {
   if (!drv || !storages || !count || count > NV_QUARANTINE_MAX_STORAGES) {
      return false;
   }
   for (uint32_t i = 0; i < count; ++i) {
      if (!storages[i]) {
         return false;
      }
   }
   quarantine_storages(drv, storages, count);
   nv_quarantine_node* node = calloc(1, sizeof *node);
   if (!node) {
      NV_LOG(NV_LOG_ERROR, "failed to track quarantined copy storage; retaining until teardown");
      return false;
   }
   node->storage_count = count;
   memcpy(node->storages, storages, count * sizeof *storages);

   pthread_mutex_lock(&drv->lock);
   node->next = drv->quarantine;
   drv->quarantine = node;
   pthread_mutex_unlock(&drv->lock);
   NV_LOG(NV_LOG_ERROR, "quarantined failed copy until teardown (%u storage(s))", count);
   return true;
}

void nv_quarantine_release_all(nv_driver* drv) {
   if (!drv) {
      return;
   }
   nv_quarantine_node* node = drv->quarantine;
   drv->quarantine = nullptr;
   while (node) {
      nv_quarantine_node* next = node->next;
      nv_decoder_guard_release(&node->decoder);
      nv_decoder_aux_unref(node->aux);
      for (uint32_t i = 0; i < node->storage_count; ++i) {
         surface_storage_unref(node->storages[i]);
      }
      for (uint32_t i = 0; i < node->surface_count; ++i) {
         surface_unref(node->surfaces[i]);
      }
      free(node);
      node = next;
   }
}
