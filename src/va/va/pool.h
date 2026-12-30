#ifndef NV_VA_POOL_H
#define NV_VA_POOL_H

#include <stdbool.h>
#include <stdint.h>

#include <va/va.h>

typedef struct nv_driver nv_driver;

typedef struct nv_va_entry {
   uint32_t id;
   void* object;
} nv_va_entry;

/* Zero-initialised. Callers serialize lookup and mutation externally. */
typedef struct nv_va_pool {
   nv_va_entry* entries;
   uint32_t capacity;
   uint32_t count;
} nv_va_pool;

bool nv_va_id_alloc(nv_driver* drv, uint32_t* id);
VAStatus nv_va_pool_insert(nv_driver* drv, nv_va_pool* pool, void* object, uint32_t* id);
void* nv_va_pool_get(const nv_va_pool* pool, uint32_t id);
void* nv_va_pool_remove(nv_va_pool* pool, uint32_t id);
void nv_va_pool_fini(nv_va_pool* pool, void (*destroy)(void*));

#endif
