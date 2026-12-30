#include "pool.h"

#include <stddef.h>
#include <stdlib.h>

#include "driver.h"

bool nv_va_id_alloc(nv_driver* drv, uint32_t* id) {
   if (!drv || !id) {
      return false;
   }
   uint32_t current = __atomic_load_n(&drv->next_id, __ATOMIC_RELAXED);
   for (;;) {
      if (current >= UINT32_MAX - 1) {
         return false;
      }
      uint32_t next = current + 1;
      if (__atomic_compare_exchange_n(&drv->next_id, &current, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
         *id = next;
         return true;
      }
   }
}

VAStatus nv_va_pool_insert(nv_driver* drv, nv_va_pool* pool, void* object, uint32_t* id) {
   if (!drv || !pool || !object || !id) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   if (pool->count == pool->capacity) {
      size_t capacity = pool->capacity ? (size_t)pool->capacity * 2 : 16;
      if (capacity > UINT32_MAX || capacity > SIZE_MAX / sizeof *pool->entries) {
         return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
      }
      nv_va_entry* entries = realloc(pool->entries, capacity * sizeof *entries);
      if (!entries) {
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
      pool->entries = entries;
      pool->capacity = (uint32_t)capacity;
   }
   uint32_t new_id;
   if (!nv_va_id_alloc(drv, &new_id)) {
      return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
   }
   pool->entries[pool->count++] = (nv_va_entry){
       .id = new_id,
       .object = object,
   };
   *id = new_id;
   return VA_STATUS_SUCCESS;
}

void* nv_va_pool_get(const nv_va_pool* pool, uint32_t id) {
   if (!pool || !id) {
      return nullptr;
   }
   for (uint32_t i = 0; i < pool->count; ++i) {
      if (pool->entries[i].id == id) {
         return pool->entries[i].object;
      }
   }
   return nullptr;
}

void* nv_va_pool_remove(nv_va_pool* pool, uint32_t id) {
   if (!pool || !id) {
      return nullptr;
   }
   for (uint32_t i = 0; i < pool->count; ++i) {
      if (pool->entries[i].id == id) {
         void* object = pool->entries[i].object;
         pool->entries[i] = pool->entries[--pool->count];
         return object;
      }
   }
   return nullptr;
}

void nv_va_pool_fini(nv_va_pool* pool, void (*destroy)(void*)) {
   if (!pool) {
      return;
   }
   for (uint32_t i = 0; i < pool->count; ++i) {
      destroy(pool->entries[i].object);
   }
   free(pool->entries);
   *pool = (nv_va_pool){0};
}
