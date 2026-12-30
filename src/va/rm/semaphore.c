#include "semaphore.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "memory.h"
#include "transport.h"

typedef struct rm_semaphore {
   rm_device* dev;
   rm_memory* memory;
   rm_cpu_mapping cpu;
   rm_gpu_mapping gpu;
   uint64_t va;
   uint32_t slots;
   uint32_t refs;
} rm_semaphore;

static bool slots_size(uint32_t slots, uint64_t* out) {
   if (!slots || slots > UINT32_MAX / sizeof(uint32_t)) {
      return false;
   }
   uint64_t bytes = (uint64_t)slots * sizeof(uint32_t);
   if (bytes > UINT64_MAX - 0xfff) {
      return false;
   }
   *out = (bytes + 0xfff) & ~(uint64_t)0xfff;
   return true;
}

int32_t rm_semaphore_create(rm_semaphore** out, rm_device* dev, uint32_t slots) {
   if (!out || !dev) {
      return -EINVAL;
   }
   uint64_t bytes;
   if (!slots_size(slots, &bytes)) {
      return -EINVAL;
   }
   rm_semaphore* semaphore = calloc(1, sizeof *semaphore);
   if (!semaphore) {
      return -ENOMEM;
   }
   semaphore->dev = dev;
   semaphore->slots = slots;
   semaphore->refs = 1;

   int32_t rc = rm_memory_alloc(dev, RM_MEMORY_KIND_SYSTEM, bytes, 0, RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED, &semaphore->memory);
   if (rc) {
      goto err;
   }
   rc = rm_memory_cpu_map(semaphore->memory, 0, bytes, &semaphore->cpu);
   if (rc) {
      goto err_memory;
   }
   memset(semaphore->cpu.ptr, 0, (size_t)bytes);
   rc = rm_memory_gpu_map(dev,
                          (rm_region){
                              .memory = semaphore->memory,
                              .offset = 0,
                              .size = bytes,
                          },
                          RM_GPU_MAP_4KB | RM_GPU_MAP_COHERENT, &semaphore->gpu);
   if (rc) {
      goto err_cpu;
   }
   semaphore->va = semaphore->gpu.va;
   *out = semaphore;
   return 0;

err_cpu:
   rm_memory_cpu_unmap(semaphore->memory, &semaphore->cpu);
err_memory:
   rm_memory_unref(semaphore->memory);
err:
   free(semaphore);
   return rc;
}

int32_t rm_semaphore_ref(rm_semaphore* semaphore) {
   if (!semaphore || !semaphore->dev) {
      return -EINVAL;
   }
   pthread_mutex_lock(&semaphore->dev->rm_lock);
   ++semaphore->refs;
   pthread_mutex_unlock(&semaphore->dev->rm_lock);
   return 0;
}

void rm_semaphore_unref(rm_semaphore* semaphore) {
   if (!semaphore || !semaphore->dev) {
      return;
   }
   rm_device* dev = semaphore->dev;
   pthread_mutex_lock(&dev->rm_lock);
   bool last = --semaphore->refs == 0;
   pthread_mutex_unlock(&dev->rm_lock);
   if (!last) {
      return;
   }
   rm_memory_gpu_unmap(dev, &semaphore->gpu);
   rm_memory_cpu_unmap(semaphore->memory, &semaphore->cpu);
   rm_memory_unref(semaphore->memory);
   free(semaphore);
}

void rm_semaphore_destroy(rm_semaphore* semaphore) {
   rm_semaphore_unref(semaphore);
}

static volatile uint32_t* slot_ptr(const rm_semaphore* semaphore, uint32_t slot) {
   if (!semaphore || !semaphore->cpu.ptr || slot >= semaphore->slots) {
      return nullptr;
   }
   return &((volatile uint32_t*)semaphore->cpu.ptr)[slot];
}

int32_t rm_semaphore_read(const rm_semaphore* semaphore, uint32_t slot, uint32_t* value) {
   if (!value) {
      return -EINVAL;
   }
   volatile uint32_t* ptr = slot_ptr(semaphore, slot);
   if (!ptr) {
      return -EINVAL;
   }
   *value = __atomic_load_n(ptr, __ATOMIC_ACQUIRE);
   return 0;
}

int32_t rm_semaphore_write(rm_semaphore* semaphore, uint32_t slot, uint32_t value) {
   volatile uint32_t* ptr = slot_ptr(semaphore, slot);
   if (!ptr) {
      return -EINVAL;
   }
   __atomic_store_n(ptr, value, __ATOMIC_RELEASE);
   __atomic_thread_fence(__ATOMIC_SEQ_CST);
   return 0;
}

static bool reached(uint32_t current, uint32_t value) {
   return (int32_t)(current - value) >= 0;
}

int32_t rm_semaphore_complete(const rm_semaphore* semaphore, uint32_t slot, uint32_t value, bool* complete) {
   if (!complete) {
      return -EINVAL;
   }
   volatile uint32_t* ptr = slot_ptr(semaphore, slot);
   if (!ptr) {
      return -EINVAL;
   }
   *complete = reached(__atomic_load_n(ptr, __ATOMIC_ACQUIRE), value);
   return 0;
}

int32_t rm_semaphore_wait(rm_semaphore* semaphore, uint32_t slot, uint32_t value, uint32_t timeout_ms) {
   volatile uint32_t* ptr = slot_ptr(semaphore, slot);
   if (!ptr) {
      return -EINVAL;
   }
   struct timespec start = {0};
   clock_gettime(CLOCK_MONOTONIC, &start);
   const struct timespec interval = {.tv_nsec = 1000000};
   for (;;) {
      if (reached(__atomic_load_n(ptr, __ATOMIC_ACQUIRE), value)) {
         return 0;
      }
      struct timespec now = {0};
      clock_gettime(CLOCK_MONOTONIC, &now);
      int64_t elapsed_ns = (now.tv_sec - start.tv_sec) * 1000000000LL + (now.tv_nsec - start.tv_nsec);
      if (elapsed_ns >= (int64_t)timeout_ms * 1000000LL) {
         return -ETIMEDOUT;
      }
      nanosleep(&interval, nullptr);
   }
}

int32_t rm_semaphore_address(const rm_semaphore* semaphore, uint32_t slot, uint64_t* address) {
   if (!semaphore || !address || slot >= semaphore->slots) {
      return -EINVAL;
   }
   *address = semaphore->va + (uint64_t)slot * sizeof(uint32_t);
   return 0;
}
