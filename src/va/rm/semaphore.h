#ifndef NV_RM_SEMAPHORE_H
#define NV_RM_SEMAPHORE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct rm_device rm_device;
typedef struct rm_semaphore rm_semaphore;

int32_t rm_semaphore_create(rm_semaphore** out, rm_device* dev, uint32_t slots);
void rm_semaphore_destroy(rm_semaphore* semaphore);
int32_t rm_semaphore_ref(rm_semaphore* semaphore);
void rm_semaphore_unref(rm_semaphore* semaphore);

int32_t rm_semaphore_read(const rm_semaphore* semaphore, uint32_t slot, uint32_t* value);
int32_t rm_semaphore_write(rm_semaphore* semaphore, uint32_t slot, uint32_t value);
int32_t rm_semaphore_complete(const rm_semaphore* semaphore, uint32_t slot, uint32_t value, bool* complete);
int32_t rm_semaphore_wait(rm_semaphore* semaphore, uint32_t slot, uint32_t value, uint32_t timeout_ms);
int32_t rm_semaphore_address(const rm_semaphore* semaphore, uint32_t slot, uint64_t* address);

#endif
