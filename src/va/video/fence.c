#include "fence.h"

#include <errno.h>
#include <stdint.h>

bool nv_fence_valid(const nv_fence* fence) {
   return fence && fence->semaphore;
}

int32_t nv_fence_assign(nv_fence* fence, rm_semaphore* semaphore, uint32_t slot, uint32_t value) {
   if (!fence || !semaphore) {
      return -EINVAL;
   }
   int32_t rc = rm_semaphore_ref(semaphore);
   if (rc) {
      return rc;
   }
   nv_fence_clear(fence);
   *fence = (nv_fence){
       .semaphore = semaphore,
       .slot = slot,
       .value = value,
   };
   return 0;
}

int32_t nv_fence_copy(nv_fence* dst, const nv_fence* src) {
   if (!dst || !nv_fence_valid(src)) {
      return -EINVAL;
   }
   return nv_fence_assign(dst, src->semaphore, src->slot, src->value);
}

int32_t nv_fence_address(const nv_fence* fence, uint64_t* address) {
   if (!nv_fence_valid(fence)) {
      return -EINVAL;
   }
   return rm_semaphore_address(fence->semaphore, fence->slot, address);
}

int32_t nv_fence_complete(const nv_fence* fence, bool* complete) {
   if (!nv_fence_valid(fence) || !complete) {
      return -EINVAL;
   }
   return rm_semaphore_complete(fence->semaphore, fence->slot, fence->value, complete);
}

int32_t nv_fence_wait(const nv_fence* fence, uint32_t timeout_ms) {
   if (!nv_fence_valid(fence)) {
      return -EINVAL;
   }
   if (!timeout_ms) {
      bool complete = false;
      int32_t rc = nv_fence_complete(fence, &complete);
      return rc ? rc : complete ? 0 : -ETIMEDOUT;
   }
   return rm_semaphore_wait(fence->semaphore, fence->slot, fence->value, timeout_ms);
}

void nv_fence_clear(nv_fence* fence) {
   if (!fence) {
      return;
   }
   rm_semaphore* semaphore = fence->semaphore;
   *fence = (nv_fence){0};
   rm_semaphore_unref(semaphore);
}
