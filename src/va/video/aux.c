#include "aux.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

int32_t nv_decoder_aux_alloc_local(rm_device* dev, uint64_t bytes, nv_decoder_aux** out) {
   if (!dev || !out || !bytes) {
      return -EINVAL;
   }
   nv_decoder_aux* aux = calloc(1, sizeof *aux);
   if (!aux) {
      return -ENOMEM;
   }
   atomic_init(&aux->refs, 1);
   aux->size = bytes;
   int32_t rc = rm_memory_alloc(dev, RM_MEMORY_KIND_LOCAL, bytes, 65536, RM_MEMORY_CONTIGUOUS | RM_MEMORY_PERSISTENT | RM_MEMORY_IGNORE_BANK, &aux->memory);
   if (rc) {
      free(aux);
      return rc;
   }
   uint32_t map_flags = RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB;
   if (aux->memory->system_backed) {
      map_flags |= RM_GPU_MAP_COHERENT;
   }
   rc = rm_memory_gpu_map(dev, (rm_region){.memory = aux->memory, .offset = 0, .size = bytes}, map_flags, &aux->gpu);
   if (rc) {
      rm_memory_unref(aux->memory);
      free(aux);
      return rc;
   }
   *out = aux;
   return 0;
}

int32_t nv_decoder_aux_alloc_cpu(rm_device* dev, uint64_t bytes, nv_decoder_aux** out) {
   if (!dev || !out || !bytes) {
      return -EINVAL;
   }
   nv_decoder_aux* aux = calloc(1, sizeof *aux);
   if (!aux) {
      return -ENOMEM;
   }
   atomic_init(&aux->refs, 1);
   aux->size = bytes;
   int32_t rc = rm_memory_alloc(dev, RM_MEMORY_KIND_SYSTEM, bytes, 0, RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED, &aux->memory);
   if (rc) {
      free(aux);
      return rc;
   }
   rc = rm_memory_cpu_map(aux->memory, 0, bytes, &aux->cpu);
   if (rc) {
      rm_memory_unref(aux->memory);
      free(aux);
      return rc;
   }
   rc = rm_memory_gpu_map(dev, (rm_region){.memory = aux->memory, .offset = 0, .size = bytes}, RM_GPU_MAP_4KB | RM_GPU_MAP_COHERENT | RM_GPU_MAP_DEFER_TLB, &aux->gpu);
   if (rc) {
      rm_memory_cpu_unmap(aux->memory, &aux->cpu);
      rm_memory_unref(aux->memory);
      free(aux);
      return rc;
   }
   *out = aux;
   return 0;
}

void nv_decoder_aux_ref(nv_decoder_aux* aux) {
   if (aux) {
      atomic_fetch_add_explicit(&aux->refs, 1, memory_order_relaxed);
   }
}

void nv_decoder_aux_unref(nv_decoder_aux* aux) {
   if (!aux || atomic_fetch_sub_explicit(&aux->refs, 1, memory_order_acq_rel) != 1) {
      return;
   }
   rm_device* dev = aux->memory ? aux->memory->dev : nullptr;
   if (aux->gpu.va && dev) {
      rm_memory_gpu_unmap(dev, &aux->gpu);
   }
   if (aux->cpu.base && aux->memory) {
      rm_memory_cpu_unmap(aux->memory, &aux->cpu);
   }
   if (aux->memory) {
      rm_memory_unref(aux->memory);
   }
   free(aux);
}
