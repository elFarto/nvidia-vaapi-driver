#include "channel.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

#include <alloc/alloc_channel.h>
#include <class/cl2080.h>
#include <class/clc06f.h>
#include <class/clc361.h>
#include <class/clc56f.h>
#include <class/clc661.h>
#include <class/clca6f.h>
#include <classes/host/clc46f.h>
#include <classes/video/clc9b0.h>
#include <ctrl/ctrl906f.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>
#include <ctrl/ctrlc36f.h>

#include "memory.h"
#include "transport.h"

#define NV_PB_INC(subch, method, count) \
   ((NVC46F_DMA_INCR_OPCODE_VALUE << 29) | ((uint32_t)(count) << 16) | ((uint32_t)(subch) << 13) | ((uint32_t)(method) >> 2))

typedef struct nv_channel_entry {
   bool occupied;
   bool has_release;
   rm_semaphore* release_semaphore;
   uint32_t release_slot;
   uint32_t release_value;
} nv_channel_entry;

enum {
   DEFAULT_RING_ENTRIES = 64,
   DEFAULT_PUSHBUFFER_BYTES = 0x10000,
   DEFAULT_SLOT_BYTES = 0x200,
   PB_RING_OFFSET = 0x1000,
   PB_COMMAND_OFFSET = 0x2000,
   USERD_BYTES = 0x200,
   WORK_SUBMIT_NOTIF_INDEX = 3,
   MAX_HOST_SUBCHANNELS = 8,
   MAX_PACKET_WORDS = 0xfff,
};

_Static_assert(sizeof(NV_CHANNEL_ALLOC_PARAMS) == 0x178 && offsetof(NV_CHANNEL_ALLOC_PARAMS, hUserdMemory) == 0x24 &&
                   offsetof(NV_CHANNEL_ALLOC_PARAMS, userdOffset) == 0x48 && offsetof(NV_CHANNEL_ALLOC_PARAMS, engineType) == 0x88,
               "current channel ABI");

/* NVIDIA 580.196.11 alloc_channel.h, before hHandleVASpace was inserted. */
typedef struct nv_channel_580_params {
   NvHandle hObjectError, hObjectBuffer;
   uint64_t gpFifoOffset;
   uint32_t gpFifoEntries, flags;
   NvHandle hContextShare, hVASpace;
   NvHandle hUserdMemory[NV_MAX_SUBDEVICES];
   uint64_t userdOffset[NV_MAX_SUBDEVICES];
   uint32_t engineType;
   uint8_t remaining[0x170 - 0x84];
} nv_channel_580_params;
_Static_assert(sizeof(nv_channel_580_params) == 0x170 && offsetof(nv_channel_580_params, hUserdMemory) == 0x20 &&
                   offsetof(nv_channel_580_params, userdOffset) == 0x40 && offsetof(nv_channel_580_params, engineType) == 0x80,
               "R470/R580 channel ABI");

_Static_assert(NVC56F_SEM_ADDR_LO == NVCA6F_SEM_ADDR_LO && NVC56F_SEM_EXECUTE_OPERATION_RELEASE == NVCA6F_SEM_EXECUTE_OPERATION_RELEASE &&
                   NVC56F_SEM_EXECUTE_OPERATION_ACQUIRE == NVCA6F_SEM_EXECUTE_OPERATION_ACQUIRE && NVC56F_SET_OBJECT == NVCA6F_SET_OBJECT,
               "shared host methods");
_Static_assert(offsetof(Nvc06fControl, GPPut) == offsetof(Nvca6fControl, GPPut) && offsetof(Nvc56fControl, GPPut) == offsetof(Nvca6fControl, GPPut),
               "shared USERD put offset");

void channel_writer_init(nv_cmd_writer* writer, uint32_t* words, size_t capacity) {
   if (!writer) {
      return;
   }
   *writer = (nv_cmd_writer){
       .words = words,
       .capacity = capacity,
       .count = 0,
   };
}

int32_t channel_write_packet(nv_cmd_writer* writer, uint32_t subch, uint32_t method, const uint32_t* data, uint32_t count) {
   if (!writer || !data || !count || subch >= MAX_HOST_SUBCHANNELS || (method & 3) || count > MAX_PACKET_WORDS) {
      return -EINVAL;
   }
   if (!writer->words || writer->count > writer->capacity || writer->capacity - writer->count < (size_t)count + 1) {
      return -ENOSPC;
   }
   writer->words[writer->count++] = NV_PB_INC(subch, method, count);
   memcpy(&writer->words[writer->count], data, count * sizeof *data);
   writer->count += count;
   return 0;
}

int32_t channel_write_nonincr(nv_cmd_writer* writer, uint32_t subch, uint32_t method, const uint32_t* data, uint32_t count) {
   if (!writer || !data || !count || subch >= MAX_HOST_SUBCHANNELS || (method & 3) || count > MAX_PACKET_WORDS) {
      return -EINVAL;
   }
   if (!writer->words || writer->count > writer->capacity || writer->capacity - writer->count < (size_t)count + 1) {
      return -ENOSPC;
   }
   writer->words[writer->count++] = (NVC46F_DMA_NONINCR_OPCODE_VALUE << 29) | ((uint32_t)count << 16) | (subch << 13) |
                                   ((uint32_t)method >> 2);
   memcpy(&writer->words[writer->count], data, count * sizeof *data);
   writer->count += count;
   return 0;
}

int32_t channel_encode_set_object(nv_channel* ch, nv_cmd_writer* writer, uint32_t subch, uint32_t class_engine_id) {
   (void)ch;
   return channel_write_packet(writer, subch, NVCA6F_SET_OBJECT, &class_engine_id, 1);
}

int32_t channel_encode_semaphore(nv_channel* ch, nv_cmd_writer* writer, uint32_t subch, enum nv_semaphore_method method, enum nv_semaphore_op op,
                                 uint64_t address, uint32_t value) {
   (void)ch;
   if (!writer || (address & 3)) {
      return -EINVAL;
   }
   if (op != NV_SEM_ACQUIRE && op != NV_SEM_RELEASE) {
      return -EINVAL;
   }

   switch (method) {
      case NV_SEM_METHOD_C06F: {
         uint32_t control;
         if (op == NV_SEM_RELEASE) {
            control = DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _RELEASE) | DRF_DEF(C06F, _SEMAPHORED, _RELEASE_SIZE, _4BYTE) |
                      DRF_DEF(C06F, _SEMAPHORED, _RELEASE_WFI, _DIS);
         } else {
            /* Timeline waits must pass when the semaphore already moved past
             * the requested value, not only when it equals it. */
            control = DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _ACQ_GEQ) | DRF_DEF(C06F, _SEMAPHORED, _ACQUIRE_SWITCH, _ENABLED);
         }
         const uint32_t data[] = {
             (uint32_t)(address >> 32),
             (uint32_t)address,
             value,
             control,
         };
         return channel_write_packet(writer, subch, NVC06F_SEMAPHOREA, data, 4);
      }
      case NV_SEM_METHOD_CA6F: {
         /* CA6F shares this field layout with C56F; its stripped header omits
          * ACQUIRE_SWITCH_TSG. Enable it for acquires as vendor submissions do. */
         uint32_t execute = op == NV_SEM_RELEASE ? DRF_DEF(CA6F, _SEM_EXECUTE, _OPERATION, _RELEASE)
                                                 : DRF_DEF(C56F, _SEM_EXECUTE, _OPERATION, _ACQ_CIRC_GEQ) |
                                                       DRF_DEF(C56F, _SEM_EXECUTE, _ACQUIRE_SWITCH_TSG, _EN);
         const uint32_t data[] = {
             (uint32_t)address, (uint32_t)(address >> 32), value, 0, execute,
         };
         return channel_write_packet(writer, subch, NVCA6F_SEM_ADDR_LO, data, 5);
      }
      case NV_SEM_METHOD_VIDEO:
         if (op != NV_SEM_RELEASE) {
            return -ENOTSUP;
         }
         {
            const uint32_t addr[] = {
                (uint32_t)(address >> 32),
                (uint32_t)address,
                value,
            };
            int32_t rc = channel_write_packet(writer, subch, NVC9B0_SEMAPHORE_A, addr, 3);
            if (rc) {
               return rc;
            }
            const uint32_t release = DRF_DEF(C9B0, _SEMAPHORE_D, _OPERATION, _RELEASE) | DRF_DEF(C9B0, _SEMAPHORE_D, _STRUCTURE_SIZE, _FOUR);
            return channel_write_packet(writer, subch, NVC9B0_SEMAPHORE_D, &release, 1);
         }
      case NV_SEM_METHOD_VIDEO_EXECUTE:
         if (op != NV_SEM_RELEASE) {
            return -ENOTSUP;
         }
         {
            const uint32_t addr[] = {
                (uint32_t)(address >> 32),
                (uint32_t)address,
                value,
            };
            int32_t rc = channel_write_packet(writer, subch, NVC9B0_SEMAPHORE_A, addr, 3);
            if (rc) {
               return rc;
            }
            const uint32_t execute = 1;
            return channel_write_packet(writer, subch, NVC9B0_EXECUTE, &execute, 1);
         }
      default:
         return -ENOTSUP;
   }
}

static int32_t alloc_fifo_object(nv_channel* ch, uint32_t engine_type, NvHandle userd, rm_object* out) {
   rm_device* dev = ch->dev;
   if (!dev->error || !dev->error->dma.handle) {
      return -EINVAL;
   }
   NvHandle error = dev->error->dma.handle;
   /* NVOS04_FLAGS_CHANNEL_PBDMA_ACQUIRE_TIMEOUT: fail a blocked host
    * semaphore acquire after about 2 s and trigger a robust-channel error. */
   const uint32_t flags = 1u << 27;
   /* Legacy ABI uses hObjectBuffer for the shared VA space handle. */
   NvHandle buffer = dev->va_space->object.handle;
   if (dev->driver.major < 610) {
      nv_channel_580_params params = {
          .hObjectError = error,
          .hObjectBuffer = buffer,
          .gpFifoOffset = ch->ring_va,
          .gpFifoEntries = ch->ring_entries,
          .flags = flags,
          .hUserdMemory = {userd},
          .engineType = engine_type,
      };
      return rm_object_alloc(dev, nullptr, ch->profile->fifo, &params, 0, out);
   }
   NV_CHANNEL_ALLOC_PARAMS params = {
       .hObjectError = error,
       .hObjectBuffer = buffer,
       .gpFifoOffset = ch->ring_va,
       .gpFifoEntries = ch->ring_entries,
       .flags = flags,
       .hUserdMemory = {userd},
       .engineType = engine_type,
   };
   return rm_object_alloc(dev, nullptr, ch->profile->fifo, &params, 0, out);
}

static void unmap_cpu_raw(rm_cpu_mapping* map) {
   if (map->base) {
      munmap(map->base, map->maplen);
   }
   *map = (rm_cpu_mapping){0};
}

static void release_channel(nv_channel* ch) {
   if (ch->entries) {
      for (uint32_t i = 0; i < ch->ring_entries; ++i) {
         nv_channel_entry* entry = &ch->entries[i];
         if (entry->has_release && entry->release_semaphore) {
            rm_semaphore_unref(entry->release_semaphore);
         }
         entry->has_release = false;
         entry->release_semaphore = nullptr;
         entry->occupied = false;
      }
      free(ch->entries);
      ch->entries = nullptr;
   }
   for (uint32_t i = 0; i < NV_MAX_CHANNEL_SUBCHANNELS; ++i) {
      if (ch->engines[i].valid) {
         rm_object_free(&ch->engines[i].object);
         ch->engines[i] = (nv_engine){0};
      }
   }
   if (ch->usermode_mapped) {
      unmap_cpu_raw(&ch->usermode_cpu);
      ch->usermode_mapped = false;
   }
   if (ch->userd_mapped) {
      if (ch->userd_owned) {
         rm_memory_cpu_unmap(ch->userd_memory, &ch->userd_cpu);
      } else {
         unmap_cpu_raw(&ch->userd_cpu);
      }
      ch->userd_mapped = false;
   }
   if (ch->object.handle) {
      rm_object_free(&ch->object);
   }
   if (ch->usermode.handle) {
      rm_object_free(&ch->usermode);
   }

   if (ch->userd_owned) {
      rm_memory_unref(ch->userd_memory);
      ch->userd_memory = nullptr;
      ch->userd_owned = false;
   }
   if (ch->pb_map.va) {
      rm_memory_gpu_unmap(ch->dev, &ch->pb_map);
   }
   if (ch->pb_cpu.base) {
      rm_memory_cpu_unmap(ch->pb_memory, &ch->pb_cpu);
   }
   if (ch->pb_range_active) {
      rm_va_range_free(&ch->pb_range);
      ch->pb_range_active = false;
   }
   if (ch->pb_memory) {
      rm_memory_unref(ch->pb_memory);
      ch->pb_memory = nullptr;
   }
}

int32_t channel_create(nv_channel** out, rm_device* dev, const nv_channel_desc* desc) {
   if (!out || !dev || !desc || !dev->backend.channel) {
      return -EINVAL;
   }
   if (!dev->va_space || !dev->error || !dev->profile.fifo) {
      return -ENOTSUP;
   }
   const rm_channel_ops* ops = dev->backend.channel;
   uint32_t engine_type = desc->engine_type ? desc->engine_type : dev->profile.engine;
   if (!engine_type) {
      return -ENOTSUP;
   }

   uint32_t entries = desc->ring_entries ? desc->ring_entries : DEFAULT_RING_ENTRIES;
   uint32_t slot_bytes = desc->slot_bytes ? desc->slot_bytes : DEFAULT_SLOT_BYTES;
   uint32_t pb_bytes = desc->pushbuffer_bytes ? desc->pushbuffer_bytes : DEFAULT_PUSHBUFFER_BYTES;
   if (!entries || !slot_bytes || (slot_bytes & 3) || (uint64_t)entries * 8 > PB_COMMAND_OFFSET - PB_RING_OFFSET ||
       (uint64_t)PB_COMMAND_OFFSET + (uint64_t)entries * slot_bytes > pb_bytes) {
      return -EINVAL;
   }

   nv_channel* ch = calloc(1, sizeof *ch);
   if (!ch) {
      return -ENOMEM;
   }
   ch->dev = dev;
   ch->profile = &dev->profile;
   ch->ops = ops;
   ch->ring_entries = entries;
   ch->slot_bytes = slot_bytes;
   ch->pushbuffer_bytes = pb_bytes;
   ch->ring_offset = PB_RING_OFFSET;
   ch->command_offset = PB_COMMAND_OFFSET;
   ch->entries = calloc(entries, sizeof *ch->entries);
   if (!ch->entries) {
      free(ch);
      return -ENOMEM;
   }
   pthread_mutex_init(&ch->lock, nullptr);

   int32_t rc;
   ch->step = "allocate pushbuffer";
   rc = rm_memory_alloc(dev, RM_MEMORY_KIND_SYSTEM, pb_bytes, 0, RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_WRITE_COMBINE, &ch->pb_memory);
   if (rc) {
      goto err;
   }
   ch->step = "map pushbuffer CPU";
   rc = rm_memory_cpu_map(ch->pb_memory, 0, pb_bytes, &ch->pb_cpu);
   if (rc) {
      goto err;
   }
   memset(ch->pb_cpu.ptr, 0, pb_bytes);

   if (ops->doorbell) {
      if (!dev->profile.usermode) {
         rc = -ENOTSUP;
         goto err;
      }
      rm_object subdevice_parent = {
          .dev = dev,
          .parent = dev->device,
          .handle = dev->subdevice,
          .cls = NV20_SUBDEVICE_0,
      };
      NV_HOPPER_USERMODE_A_PARAMS usermode = {.bBar1Mapping = NV_TRUE};
      void* usermode_params = dev->profile.usermode == HOPPER_USERMODE_A ? &usermode : nullptr;
      ch->step = "allocate usermode";
      rc = rm_object_alloc(dev, &subdevice_parent, dev->profile.usermode, usermode_params, 0, &ch->usermode);
      if (rc) {
         goto err;
      }
      ch->step = "map usermode";
      rc = rm_object_cpu_map(dev, &ch->usermode, NVC361_NV_USERMODE__SIZE, &ch->usermode_cpu);
      if (rc) {
         goto err;
      }
      ch->usermode_mapped = true;
   }

   ch->step = "allocate pushbuffer range";
   rc = rm_va_range_alloc(dev, &ch->pb_range, ops->virtual_range_bytes ? ops->virtual_range_bytes : pb_bytes,
                          ops->virtual_range_alignment ? ops->virtual_range_alignment : 0x1000, 0x70757368u, ops->use_virtual_range);
   if (rc) {
      goto err;
   }
   ch->pb_range_active = true;

   ch->step = "map pushbuffer GPU";
   rc = rm_memory_gpu_map_range(dev, &ch->pb_range, 0,
                                (rm_region){
                                    .memory = ch->pb_memory,
                                    .offset = 0,
                                    .size = pb_bytes,
                                },
                                0, &ch->pb_map);
   if (rc) {
      goto err;
   }
   ch->pb_va = ch->pb_map.va;
   ch->ring_va = ch->pb_va + PB_RING_OFFSET;

   NvHandle userd_handle = 0;
   if (ops->doorbell) {
      ch->step = "allocate USERD";
      rc = rm_memory_alloc(dev, RM_MEMORY_KIND_LOCAL, USERD_BYTES, USERD_BYTES, RM_MEMORY_PERSISTENT, &ch->userd_memory);
      if (rc) {
         goto err;
      }
      ch->userd_owned = true;
      ch->step = "map USERD";
      rc = rm_memory_cpu_map(ch->userd_memory, 0, USERD_BYTES, &ch->userd_cpu);
      if (rc) {
         goto err;
      }
      ch->userd_mapped = true;
      userd_handle = ch->userd_memory->object.handle;
   }

   if (ch->pb_va >> 40 || pb_bytes > (1ULL << 40) - ch->pb_va) {
      rc = -EOVERFLOW;
      goto err;
   }

   ch->step = "allocate channel";
   rc = alloc_fifo_object(ch, engine_type, userd_handle, &ch->object);
   if (rc) {
      goto err;
   }
   NVA06F_CTRL_BIND_PARAMS bind = {.engineType = engine_type};
   ch->step = "bind channel";
   rc = rm_object_control(&ch->object, NVA06F_CTRL_CMD_BIND, &bind, sizeof bind);
   if (rc) {
      goto err;
   }
   NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS schedule = {.bEnable = NV_TRUE};
   ch->step = "schedule channel";
   rc = rm_object_control(&ch->object, NVA06F_CTRL_CMD_GPFIFO_SCHEDULE, &schedule, sizeof schedule);
   if (rc) {
      goto err;
   }

   if (!ops->doorbell) {
      ch->step = "map channel USERD";
      rc = rm_object_cpu_map(dev, &ch->object, USERD_BYTES, &ch->userd_cpu);
      if (rc) {
         goto err;
      }
      ch->userd_mapped = true;
   } else {
      NVC36F_CTRL_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX_PARAMS notify = {
          .index = WORK_SUBMIT_NOTIF_INDEX,
      };
      ch->step = "set token notify index";
      rc = rm_object_control(&ch->object, NVC36F_CTRL_CMD_GPFIFO_SET_WORK_SUBMIT_TOKEN_NOTIF_INDEX, &notify, sizeof notify);
      if (rc) {
         goto err;
      }
      NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS token = {0};
      ch->step = "get work submit token";
      rc = rm_object_control(&ch->object, NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN, &token, sizeof token);
      if (rc) {
         goto err;
      }
      ch->token = token.workSubmitToken;
      ch->doorbell = &((volatile uint32_t*)ch->usermode_cpu.ptr)[NVC361_NOTIFY_CHANNEL_PENDING / 4];
   }
   ch->gpput = (volatile uint32_t*)((char*)ch->userd_cpu.ptr + offsetof(Nvca6fControl, GPPut));
   *out = ch;
   return 0;

err:
   release_channel(ch);
   pthread_mutex_destroy(&ch->lock);
   free(ch);
   return rc;
}

static void clear_entry(nv_channel_entry* entry) {
   if (entry->has_release && entry->release_semaphore) {
      rm_semaphore_unref(entry->release_semaphore);
   }
   entry->has_release = false;
   entry->release_semaphore = nullptr;
   entry->occupied = false;
}

static void reap_locked(nv_channel* ch) {
   uint32_t index = ch->ring_get;
   while (ch->pending && index != ch->put) {
      nv_channel_entry* entry = &ch->entries[index];
      if (entry->has_release && entry->release_semaphore) {
         bool complete = false;
         if (rm_semaphore_complete(entry->release_semaphore, entry->release_slot, entry->release_value, &complete) || !complete) {
            break;
         }
         uint32_t end = (index + 1) % ch->ring_entries;
         while (ch->ring_get != end) {
            clear_entry(&ch->entries[ch->ring_get]);
            ch->ring_get = (ch->ring_get + 1) % ch->ring_entries;
            --ch->pending;
         }
         index = ch->ring_get;
         continue;
      }
      index = (index + 1) % ch->ring_entries;
   }
}

static int32_t submit_locked(nv_channel* ch, const uint32_t* words, size_t count, const uint32_t* tail, size_t tail_count);

static int32_t prepare_locked(nv_channel* ch, bool reserved) {
   reap_locked(ch);
   if (reserved) {
      if (!ch->reserved) {
         return -EINVAL;
      }
      --ch->reserved;
      return 0;
   }
   if (ch->pending + ch->reserved >= ch->ring_entries - 1) {
      return -EAGAIN;
   }
   return 0;
}

static int32_t submit_tracked_locked(nv_channel* ch, const uint32_t* words, size_t count, const uint32_t* tail, size_t tail_count,
                                     rm_semaphore* release_semaphore, uint32_t release_slot, uint32_t release_value, bool reserved) {
   int32_t rc = prepare_locked(ch, reserved);
   if (rc) {
      return rc;
   }
   uint32_t index = ch->put;
   rc = submit_locked(ch, words, count, tail, tail_count);
   if (rc) {
      if (reserved) {
         ++ch->reserved;
      }
      return rc;
   }
   nv_channel_entry* entry = &ch->entries[index];
   clear_entry(entry);
   entry->occupied = true;
   if (release_semaphore) {
      if (rm_semaphore_ref(release_semaphore)) {
         entry->occupied = false;
         return -EINVAL;
      }
      entry->has_release = true;
      entry->release_semaphore = release_semaphore;
      entry->release_slot = release_slot;
      entry->release_value = release_value;
   }
   ++ch->pending;
   return 0;
}

static int32_t submit_locked(nv_channel* ch, const uint32_t* words, size_t count, const uint32_t* tail, size_t tail_count) {
   size_t total = count + tail_count;
   if (!ch || !total || (!count ? false : !words) || (tail_count > 0 && !tail)) {
      return -EINVAL;
   }
   if (count + tail_count < count || total > ch->slot_bytes / sizeof(uint32_t)) {
      return -EINVAL;
   }
   int32_t rc = rm_tlb_invalidate_if_pending(ch->dev);
   if (rc) {
      return rc;
   }

   uint64_t offset = (uint64_t)ch->command_offset + (uint64_t)ch->put * ch->slot_bytes;
   uint64_t va = ch->pb_va + offset;
   if (va >> 40 || offset + total * sizeof(uint32_t) > ch->pushbuffer_bytes) {
      return -EOVERFLOW;
   }
   uint32_t* dst = (uint32_t*)((char*)ch->pb_cpu.ptr + offset);
   if (count) {
      memcpy(dst, words, count * sizeof *words);
   }
   if (tail_count) {
      memcpy(dst + count, tail, tail_count * sizeof *tail);
   }

   uint32_t* ring = (uint32_t*)((char*)ch->pb_cpu.ptr + ch->ring_offset);
   ring[ch->put * 2] = (uint32_t)va & ~3u;
   ring[ch->put * 2 + 1] = (uint32_t)(va >> 32) | ((uint32_t)total << 10);
   __atomic_thread_fence(__ATOMIC_SEQ_CST);
   if (!ch->gpput) {
      return -EINVAL;
   }
   uint32_t next = (ch->put + 1) % ch->ring_entries;
   *ch->gpput = next;
   __atomic_thread_fence(__ATOMIC_SEQ_CST);
   if (ch->doorbell) {
      *ch->doorbell = ch->token;
   }
   ch->put = next;
   return 0;
}

int32_t channel_submit_with_point(nv_channel* ch, const uint32_t* words, size_t count, rm_semaphore* release_semaphore, uint32_t release_slot,
                                  uint32_t release_value) {
   if (!ch) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ch->lock);
   int32_t rc = submit_tracked_locked(ch, words, count, nullptr, 0, release_semaphore, release_slot, release_value, false);
   pthread_mutex_unlock(&ch->lock);
   return rc;
}

int32_t channel_submit_reserved_with_point(nv_channel* ch, nv_channel_reservation* reservation, const uint32_t* words, size_t count,
                                           rm_semaphore* release_semaphore, uint32_t release_slot, uint32_t release_value) {
   if (!ch || !reservation || !reservation->active || reservation->channel != ch) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ch->lock);
   int32_t rc = submit_tracked_locked(ch, words, count, nullptr, 0, release_semaphore, release_slot, release_value, true);
   if (!rc) {
      reservation->active = false;
      reservation->channel = nullptr;
   }
   pthread_mutex_unlock(&ch->lock);
   return rc;
}

int32_t channel_reserve(nv_channel* ch, nv_channel_reservation* reservation) {
   if (!ch || !reservation) {
      return -EINVAL;
   }
   *reservation = (nv_channel_reservation){0};
   pthread_mutex_lock(&ch->lock);
   reap_locked(ch);
   int32_t rc = ch->pending + ch->reserved >= ch->ring_entries - 1 ? -EAGAIN : 0;
   if (!rc) {
      ++ch->reserved;
      *reservation = (nv_channel_reservation){.channel = ch, .active = true};
   }
   pthread_mutex_unlock(&ch->lock);
   return rc;
}

int32_t channel_reserve_wait(nv_channel* ch, nv_channel_reservation* reservation, uint32_t timeout_ms) {
   if (!ch || !reservation) {
      return -EINVAL;
   }
   *reservation = (nv_channel_reservation){0};
   struct timespec start = {0};
   clock_gettime(CLOCK_MONOTONIC, &start);
   const struct timespec interval = {.tv_nsec = 1000000};
   for (;;) {
      int32_t rc = channel_reserve(ch, reservation);
      if (rc != -EAGAIN) {
         return rc;
      }
      struct timespec now = {0};
      clock_gettime(CLOCK_MONOTONIC, &now);
      int64_t elapsed_ms = (now.tv_sec - start.tv_sec) * 1000LL + (now.tv_nsec - start.tv_nsec) / 1000000LL;
      if (elapsed_ms >= (int64_t)timeout_ms) {
         return -ETIMEDOUT;
      }
      nanosleep(&interval, nullptr);
   }
}

void channel_reservation_cancel(nv_channel_reservation* reservation) {
   if (!reservation || !reservation->active || !reservation->channel) {
      return;
   }
   nv_channel* ch = reservation->channel;
   pthread_mutex_lock(&ch->lock);
   if (ch->reserved) {
      --ch->reserved;
   }
   pthread_mutex_unlock(&ch->lock);
   *reservation = (nv_channel_reservation){0};
}

void channel_reap(nv_channel* ch) {
   if (!ch) {
      return;
   }
   pthread_mutex_lock(&ch->lock);
   reap_locked(ch);
   pthread_mutex_unlock(&ch->lock);
}

int32_t channel_submit(nv_channel* ch, const uint32_t* words, size_t count) {
   return channel_submit_with_point(ch, words, count, nullptr, 0, 0);
}

int32_t channel_submit_with_release(nv_channel* ch, const uint32_t* words, size_t count, uint32_t subch, enum nv_semaphore_method method,
                                    rm_semaphore* semaphore, uint32_t slot, uint32_t value) {
   if (!ch || !semaphore) {
      return -EINVAL;
   }
   uint64_t address;
   int32_t rc = rm_semaphore_address(semaphore, slot, &address);
   if (rc) {
      return rc;
   }
   uint32_t tail[32];
   nv_cmd_writer writer = {0};
   channel_writer_init(&writer, tail, sizeof tail / sizeof *tail);
   rc = channel_encode_semaphore(ch, &writer, subch, method, NV_SEM_RELEASE, address, value);
   if (rc) {
      return rc;
   }
   pthread_mutex_lock(&ch->lock);
   rc = submit_tracked_locked(ch, words, count, tail, writer.count, semaphore, slot, value, false);
   pthread_mutex_unlock(&ch->lock);
   return rc;
}

int32_t channel_submit_reserved_with_release(nv_channel* ch, nv_channel_reservation* reservation, const uint32_t* words, size_t count, uint32_t subch,
                                             enum nv_semaphore_method method, rm_semaphore* semaphore, uint32_t slot, uint32_t value) {
   if (!ch || !semaphore || !reservation || !reservation->active || reservation->channel != ch) {
      return -EINVAL;
   }
   uint64_t address;
   int32_t rc = rm_semaphore_address(semaphore, slot, &address);
   if (rc) {
      return rc;
   }
   uint32_t tail[32];
   nv_cmd_writer writer = {0};
   channel_writer_init(&writer, tail, sizeof tail / sizeof *tail);
   rc = channel_encode_semaphore(ch, &writer, subch, method, NV_SEM_RELEASE, address, value);
   if (rc) {
      return rc;
   }
   pthread_mutex_lock(&ch->lock);
   rc = submit_tracked_locked(ch, words, count, tail, writer.count, semaphore, slot, value, true);
   if (!rc) {
      reservation->active = false;
      reservation->channel = nullptr;
   }
   pthread_mutex_unlock(&ch->lock);
   return rc;
}

int32_t channel_signal(nv_channel* ch, uint32_t subch, enum nv_semaphore_method method, rm_semaphore* semaphore, uint32_t slot, uint32_t value) {
   return channel_submit_with_release(ch, nullptr, 0, subch, method, semaphore, slot, value);
}

int32_t channel_set_engine(nv_channel* ch, uint32_t subch, uint32_t cls, const void* params, size_t size, nv_engine* out) {
   if (!ch || !cls || subch >= NV_MAX_CHANNEL_SUBCHANNELS || size > UINT32_MAX) {
      return -EINVAL;
   }
   nv_engine engine = {
       .dev = ch->dev,
       .cls = cls,
       .subch = subch,
   };
   int32_t rc;
   pthread_mutex_lock(&ch->lock);
   ch->step = "allocate engine";
   rc = rm_object_alloc(ch->dev, &ch->object, cls, (void*)params, (uint32_t)size, &engine.object);
   if (rc) {
      goto out;
   }

   NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS id = {
       .hObject = engine.object.handle,
   };
   ch->step = "query class engine id";
   rc = rm_control(ch->dev, ch->object.handle, NV906F_CTRL_GET_CLASS_ENGINEID, &id, sizeof id);
   if (rc) {
      goto err_engine;
   }
   engine.class_id = id.classID;
   engine.engine_id = id.engineID;
   engine.class_engine_id = id.classEngineID;

   uint32_t setup[32];
   nv_cmd_writer writer = {0};
   channel_writer_init(&writer, setup, sizeof setup / sizeof *setup);
   rc = channel_encode_set_object(ch, &writer, subch, engine.class_engine_id);
   if (rc) {
      goto err_engine;
   }
   if (ch->profile->reconstruction_class) {
      uint32_t watchdog = 0;
      if (cls == ch->profile->reconstruction_class) {
         watchdog = ch->ops->reconstruction_watchdog;
      } else if (cls == ch->profile->decoder) {
         watchdog = ch->ops->decoder_watchdog;
      }
      if (watchdog) {
         rc = channel_write_packet(&writer, subch, NVC9B0_SET_WATCHDOG_TIMER, &watchdog, 1);
         if (rc) {
            goto err_engine;
         }
      }
   }
   ch->step = "submit engine setup";
   rc = submit_tracked_locked(ch, setup, writer.count, nullptr, 0, nullptr, 0, 0, false);
   if (rc) {
      goto err_engine;
   }

   if (ch->engines[subch].valid) {
      rm_object_free(&ch->engines[subch].object);
   }
   engine.valid = true;
   ch->engines[subch] = engine;
   if (out) {
      *out = engine;
   }
   rc = 0;
   goto out;

err_engine:
   rm_object_free(&engine.object);
out:
   pthread_mutex_unlock(&ch->lock);
   return rc;
}

int32_t channel_stop(nv_channel* ch, bool immediate) {
   if (!ch) {
      return -EINVAL;
   }
   NVA06F_CTRL_STOP_CHANNEL_PARAMS params = {
       .bImmediate = immediate ? NV_TRUE : NV_FALSE,
   };
   pthread_mutex_lock(&ch->lock);
   int32_t rc = rm_object_control(&ch->object, NVA06F_CTRL_CMD_STOP_CHANNEL, &params, sizeof params);
   pthread_mutex_unlock(&ch->lock);
   return rc;
}

int32_t channel_destroy(nv_channel* ch) {
   if (!ch) {
      return -EINVAL;
   }
   /* Callers drain their fences or stop the channel before destroying it. */
   release_channel(ch);
   pthread_mutex_destroy(&ch->lock);
   free(ch);
   return 0;
}

int32_t channel_invalidate_tlb(nv_channel* ch, uint64_t va, uint64_t size) {
   (void)va;
   (void)size;
   if (!ch) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ch->lock);
   int32_t rc = rm_tlb_invalidate(ch->dev);
   pthread_mutex_unlock(&ch->lock);
   return rc;
}
