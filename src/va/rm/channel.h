#ifndef NV_RM_CHANNEL_H
#define NV_RM_CHANNEL_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "semaphore.h"
#include "transport.h"

#define NV_MAX_CHANNEL_SUBCHANNELS 16u

enum nv_semaphore_method {
   NV_SEM_METHOD_C06F,          /* C06F SEMAPHOREA..D */
   NV_SEM_METHOD_CA6F,          /* CA6F/C56F SEM_ADDR_LO..SEM_EXECUTE */
   NV_SEM_METHOD_VIDEO,         /* C9B0/C7B0/CFB0 SEMAPHORE_A/D release */
   NV_SEM_METHOD_VIDEO_EXECUTE, /* Split Kepler video release via EXECUTE */
};

enum nv_semaphore_op {
   NV_SEM_ACQUIRE,
   NV_SEM_RELEASE,
};

/* Static card-class behavior selected alongside the wire ABI. */
typedef struct rm_channel_ops {
   const char* name;
   bool doorbell;
   bool use_virtual_range;
   uint32_t virtual_range_bytes;
   uint32_t virtual_range_alignment;
   enum nv_semaphore_method host_semaphore;
   uint32_t decoder_watchdog;
   uint32_t reconstruction_watchdog;
} rm_channel_ops;

bool rm_channel_select(const rm_capabilities* caps, rm_profile* out);
const rm_channel_ops* rm_channel_ops_select(uint32_t fifo);

typedef struct nv_channel_desc {
   uint32_t engine_type; /* 0: select from the device profile */
   uint32_t flags;
   uint32_t ring_entries;
   uint32_t pushbuffer_bytes;
   uint32_t slot_bytes;
} nv_channel_desc;

typedef struct nv_engine {
   rm_device* dev;
   rm_object object;
   uint32_t cls;
   uint32_t class_id;
   uint32_t engine_id;
   uint32_t class_engine_id;
   uint32_t subch;
   bool valid;
} nv_engine;

struct nv_channel_entry;

typedef struct nv_channel {
   rm_device* dev;
   const rm_profile* profile;
   const rm_channel_ops* ops;
   pthread_mutex_t lock;

   rm_object object;
   rm_object usermode;
   rm_memory* userd_memory;
   bool userd_owned;
   rm_memory* pb_memory;
   rm_va_range pb_range;
   bool pb_range_active;

   rm_gpu_mapping pb_map;
   rm_cpu_mapping pb_cpu;
   rm_cpu_mapping usermode_cpu;
   rm_cpu_mapping userd_cpu;
   bool usermode_mapped;
   bool userd_mapped;

   uint64_t pb_va;
   uint64_t ring_va;
   uint32_t ring_entries;
   uint32_t pushbuffer_bytes;
   uint32_t slot_bytes;
   uint32_t ring_offset;
   uint32_t command_offset;
   uint32_t put;
   uint32_t ring_get;
   uint32_t pending;
   uint32_t reserved;
   struct nv_channel_entry* entries;
   uint32_t token;

   volatile uint32_t* gpput;
   volatile uint32_t* doorbell;

   nv_engine engines[NV_MAX_CHANNEL_SUBCHANNELS];
   const char* step;
} nv_channel;

typedef struct nv_cmd_writer {
   uint32_t* words;
   size_t capacity;
   size_t count;
} nv_cmd_writer;

void channel_writer_init(nv_cmd_writer* writer, uint32_t* words, size_t capacity);
int32_t channel_write_packet(nv_cmd_writer* writer, uint32_t subch, uint32_t method, const uint32_t* data, uint32_t count);
int32_t channel_write_nonincr(nv_cmd_writer* writer, uint32_t subch, uint32_t method, const uint32_t* data, uint32_t count);
int32_t channel_encode_set_object(nv_channel* ch, nv_cmd_writer* writer, uint32_t subch, uint32_t class_engine_id);
int32_t channel_encode_semaphore(nv_channel* ch, nv_cmd_writer* writer, uint32_t subch, enum nv_semaphore_method method, enum nv_semaphore_op op,
                                 uint64_t address, uint32_t value);

int32_t channel_create(nv_channel** out, rm_device* dev, const nv_channel_desc* desc);
int32_t channel_set_engine(nv_channel* ch, uint32_t subch, uint32_t cls, const void* params, size_t size, nv_engine* out);
/* Disable, unbind and remove the channel from its runlist. If it is busy and
 * immediate is set, RM force-preempts it, falling back to a channel reset if
 * preemption times out. On success no queued command can still access GPU
 * memory; the channel must then be recreated before further submissions. */
int32_t channel_stop(nv_channel* ch, bool immediate);
int32_t channel_destroy(nv_channel* ch);

int32_t channel_submit(nv_channel* ch, const uint32_t* words, size_t count);
/* Submit whose entry is reusable once the given release point completes. */
int32_t channel_submit_with_point(nv_channel* ch, const uint32_t* words, size_t count, rm_semaphore* release_semaphore, uint32_t release_slot,
                                  uint32_t release_value);
int32_t channel_submit_with_release(nv_channel* ch, const uint32_t* words, size_t count, uint32_t subch, enum nv_semaphore_method method,
                                    rm_semaphore* semaphore, uint32_t slot, uint32_t value);
typedef struct nv_channel_reservation {
   nv_channel* channel;
   bool active;
} nv_channel_reservation;

/* Reserve ring capacity before taking surface locks; returns -EAGAIN if full. */
int32_t channel_reserve(nv_channel* ch, nv_channel_reservation* reservation);
/* Wait up to timeout_ms for ring capacity; returns -ETIMEDOUT on expiry. */
int32_t channel_reserve_wait(nv_channel* ch, nv_channel_reservation* reservation, uint32_t timeout_ms);
void channel_reservation_cancel(nv_channel_reservation* reservation);
int32_t channel_submit_reserved_with_point(nv_channel* ch, nv_channel_reservation* reservation, const uint32_t* words, size_t count,
                                           rm_semaphore* release_semaphore, uint32_t release_slot, uint32_t release_value);
int32_t channel_submit_reserved_with_release(nv_channel* ch, nv_channel_reservation* reservation, const uint32_t* words, size_t count, uint32_t subch,
                                             enum nv_semaphore_method method, rm_semaphore* semaphore, uint32_t slot, uint32_t value);
void channel_reap(nv_channel* ch);
int32_t channel_signal(nv_channel* ch, uint32_t subch, enum nv_semaphore_method method, rm_semaphore* semaphore, uint32_t slot, uint32_t value);
int32_t channel_invalidate_tlb(nv_channel* ch, uint64_t va, uint64_t size);

#endif
