#include "input.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void input_free(nv_decoder_input* input) {
   if (!input) {
      return;
   }
   rm_device* dev = input->memory ? input->memory->dev : nullptr;
   if (input->gpu.va && dev) {
      rm_memory_gpu_unmap(dev, &input->gpu);
   }
   if (input->cpu.base && input->memory) {
      rm_memory_cpu_unmap(input->memory, &input->cpu);
   }
   if (input->memory) {
      rm_memory_unref(input->memory);
   }
   free(input);
}

nv_decoder_input* nv_input_pool_acquire(nv_input_pool* pool, rm_device* dev, uint64_t bytes) {
   if (!pool || !dev || !bytes || bytes > UINT64_MAX - 0xffff) {
      return nullptr;
   }
   bytes = (bytes + 0xffff) & ~0xffffull;
   nv_decoder_input** link = &pool->idle;
   while (*link) {
      nv_decoder_input* input = *link;
      if (input->size >= bytes) {
         *link = input->next;
         input->next = nullptr;
         return input;
      }
      link = &input->next;
   }
   nv_decoder_input* input = calloc(1, sizeof *input);
   if (!input) {
      return nullptr;
   }
   input->pool = pool;
   input->size = bytes;
   int32_t rc = rm_memory_alloc(dev, RM_MEMORY_KIND_SYSTEM, bytes, 0, RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED, &input->memory);
   if (rc) {
      free(input);
      return nullptr;
   }
   rc = rm_memory_cpu_map(input->memory, 0, bytes, &input->cpu);
   if (rc) {
      input_free(input);
      return nullptr;
   }
   memset(input->cpu.ptr, 0, (size_t)bytes);
   rc = rm_memory_gpu_map(dev, (rm_region){.memory = input->memory, .offset = 0, .size = bytes}, RM_GPU_MAP_4KB | RM_GPU_MAP_COHERENT, &input->gpu);
   if (rc) {
      input_free(input);
      return nullptr;
   }
   return input;
}

void nv_decoder_input_release(nv_decoder_input* input) {
   if (!input) {
      return;
   }
   nv_input_pool* pool = input->pool;
   if (pool && !pool->closing) {
      input->next = pool->idle;
      pool->idle = input;
      return;
   }
   input_free(input);
}

void nv_decoder_input_detach(nv_decoder_input* input, rm_gpu_mapping* gpu, rm_cpu_mapping* cpu, rm_memory** memory) {
   if (!input) {
      return;
   }
   rm_device* dev = input->memory ? input->memory->dev : nullptr;
   if (gpu && dev) {
      rm_memory_gpu_move(dev, gpu, &input->gpu);
   } else if (input->gpu.va && dev) {
      rm_memory_gpu_unmap(dev, &input->gpu);
   }
   if (cpu) {
      *cpu = input->cpu;
   } else if (input->cpu.base && input->memory) {
      rm_memory_cpu_unmap(input->memory, &input->cpu);
   }
   if (memory) {
      *memory = input->memory;
   } else if (input->memory) {
      rm_memory_unref(input->memory);
   }
   free(input);
}

void nv_input_pool_fini(nv_input_pool* pool) {
   if (!pool) {
      return;
   }
   pool->closing = true;
   nv_decoder_input* input = pool->idle;
   pool->idle = nullptr;
   while (input) {
      nv_decoder_input* next = input->next;
      input->pool = nullptr;
      input_free(input);
      input = next;
   }
}
