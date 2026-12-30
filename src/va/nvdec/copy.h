#ifndef NV_COPY_H
#define NV_COPY_H

#include <pthread.h>
#include <stdint.h>

#include "video/decoder.h"
#include "video/fence.h"

enum { NV_COPY_MAX_REGIONS = 4 };

typedef struct nv_copy_region {
   const nv_image_view* src;
   const nv_image_view* dst;
   nv_rect rect;
   uint32_t planes; /* bit mask of copied planes; zero selects all */
} nv_copy_region;

/* Device-owned DMA copy channel. Submissions are serialized on the channel;
 * wait is acquired before the first transfer and done is released by the
 * final plane launch. Fence points are owned and allocated by the caller. */
typedef struct nv_copy_context {
   rm_device* dev;
   pthread_mutex_t lock;
   nv_channel* channel;
   rm_semaphore* timeline;
   uint32_t sequence;
   bool quarantined;
} nv_copy_context;

bool nv_copy_class_supported(uint32_t copy_class);
bool nv_copy_can_present(const rm_profile* profile, bool system_memory);
bool nv_copy_supports_semiplanar(const rm_profile* profile, const nv_surface_alloc* dst);
bool nv_copy_supports_nv12(const rm_profile* profile, const nv_surface_alloc* dst);
bool nv_copy_supports_444_planar(const rm_profile* profile, const nv_surface_alloc* dst);
int32_t nv_copy_init(nv_copy_context* ctx, rm_device* dev);
void nv_copy_close(nv_copy_context* ctx);
void nv_copy_orphan(nv_copy_context* ctx, nv_channel** channel, rm_semaphore** timeline);
int32_t nv_copy_reserve_fence(nv_copy_context* ctx, nv_fence* fence);
int32_t nv_copy_context_reserve(nv_copy_context* ctx, nv_channel_reservation* reservation);
int32_t nv_copy_context_reserve_wait(nv_copy_context* ctx, nv_channel_reservation* reservation, uint32_t timeout_ms);
int32_t nv_copy_submit(nv_copy_context* ctx, const nv_copy_region* regions, uint32_t count, const nv_fence* wait, const nv_fence* done);
int32_t nv_copy_submit_reserved(nv_copy_context* ctx, const nv_copy_region* regions, uint32_t count, const nv_fence* wait, const nv_fence* done,
                                nv_channel_reservation* reservation);
/* Zero a contiguous device range without a source read, using copy-engine
 * component remapping to write the constant-zero component. */
int32_t nv_copy_memset(nv_copy_context* ctx, uint64_t address, uint64_t bytes, const nv_fence* wait, const nv_fence* done);
int32_t nv_copy_cancel(nv_copy_context* ctx);
bool nv_copy_context_quarantined(const nv_copy_context* ctx);

/* Internal encoder used by the copy context and packet unit tests. */
int32_t nv_copy_encode_regions(const rm_profile* profile, nv_cmd_writer* writer, const nv_copy_region* regions, uint32_t count, uint64_t done_address,
                               uint32_t done_value, bool release);
int32_t nv_copy_encode_memset(const rm_profile* profile, nv_cmd_writer* writer, uint64_t address, uint64_t bytes, uint64_t done_address, uint32_t done_value,
                              bool release);

#endif
