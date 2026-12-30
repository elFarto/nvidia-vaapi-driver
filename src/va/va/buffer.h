#ifndef NV_VA_BUFFER_H
#define NV_VA_BUFFER_H

#include <pthread.h>
#include <stdint.h>

#include <va/va.h>

#include "video/surface.h"

typedef struct nv_va_buffer {
   VAContextID context;
   VABufferType type;
   uint32_t size, count, capacity;
   uint32_t maps;
   void* data;
   nv_surface_storage* storage; /* image backing, otherwise nullptr */
   pthread_mutex_t lock;
} nv_va_buffer;

typedef struct nv_driver nv_driver;

void nv_va_buffer_free(void* object);

VAStatus nv_va_buffer_pool_create(nv_driver* drv, VAContextID context, VABufferType type, uint32_t size, uint32_t num_elements, const void* data,
                                  VABufferID* buf_id);
VAStatus nv_va_buffer_pool_create_image(nv_driver* drv, nv_surface_storage* storage, uint32_t size, VABufferID* buf_id);
/* Return the buffer with its own lock held. The driver lock is not held on
 * return. Callers release the buffer lock with pthread_mutex_unlock(). */
nv_va_buffer* nv_va_buffer_pool_lock(nv_driver* drv, VABufferID buf_id);
VAStatus nv_va_buffer_pool_set_count(nv_driver* drv, VABufferID buf_id, uint32_t num_elements);
VAStatus nv_va_buffer_pool_map(nv_driver* drv, VABufferID buf_id, void** pbuf);
VAStatus nv_va_buffer_pool_unmap(nv_driver* drv, VABufferID buf_id);
VAStatus nv_va_buffer_pool_info(nv_driver* drv, VABufferID buf_id, VABufferType* type, uint32_t* size, uint32_t* num_elements);
VAStatus nv_va_buffer_pool_destroy(nv_driver* drv, VABufferID buffer_id);

#endif
