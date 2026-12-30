#include "backend.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <class/cla06f.h>
#include <class/clc06f.h>
#include <class/clc36f.h>
#include <class/clc361.h>
#include <class/clc46f.h>
#include <class/clc56f.h>
#include <class/clc661.h>
#include <class/clc86f.h>
#include <class/clca6f.h>

#include "channel.h"
#include "profile.h"
#include "transport.h"

enum {
   PUSHBUFFER_VIRTUAL_BYTES = 0x1500,
   PUSHBUFFER_VIRTUAL_ALIGNMENT = 0x2000,
   KEPLER_DECODER_WATCHDOG = 0x13ffffff,
   KEPLER_RECONSTRUCTION_WATCHDOG = 0x0effffff,
};

static const rm_channel_ops kepler = {
    .name = "Kepler",
    .doorbell = false,
    .use_virtual_range = false,
    .host_semaphore = NV_SEM_METHOD_C06F,
    .decoder_watchdog = KEPLER_DECODER_WATCHDOG,
    .reconstruction_watchdog = KEPLER_RECONSTRUCTION_WATCHDOG,
};

static const rm_channel_ops pascal = {
    .name = "Pascal",
    .doorbell = false,
    .use_virtual_range = true,
    .virtual_range_bytes = PUSHBUFFER_VIRTUAL_BYTES,
    .virtual_range_alignment = PUSHBUFFER_VIRTUAL_ALIGNMENT,
    .host_semaphore = NV_SEM_METHOD_C06F,
};

static const rm_channel_ops doorbell = {
    .name = "doorbell",
    .doorbell = true,
    .use_virtual_range = true,
    .virtual_range_bytes = PUSHBUFFER_VIRTUAL_BYTES,
    .virtual_range_alignment = PUSHBUFFER_VIRTUAL_ALIGNMENT,
    .host_semaphore = NV_SEM_METHOD_CA6F,
};

/* Preference order for GPUs exposing several compatible FIFO classes. */
static const struct {
   uint32_t fifo, usermode;
   const rm_channel_ops* ops;
} channels[] = {
    {BLACKWELL_CHANNEL_GPFIFO_B, HOPPER_USERMODE_A, &doorbell},
    {HOPPER_CHANNEL_GPFIFO_A, HOPPER_USERMODE_A, &doorbell},
    {AMPERE_CHANNEL_GPFIFO_A, VOLTA_USERMODE_A, &doorbell},
    {TURING_CHANNEL_GPFIFO_A, VOLTA_USERMODE_A, &doorbell},
    {VOLTA_CHANNEL_GPFIFO_A, VOLTA_USERMODE_A, &doorbell},
    {PASCAL_CHANNEL_GPFIFO_A, 0, &pascal},
    {KEPLER_CHANNEL_GPFIFO_A, 0, &kepler},
};

const rm_channel_ops* rm_channel_ops_select(uint32_t fifo) {
   for (size_t i = 0; i < sizeof channels / sizeof *channels; ++i) {
      if (channels[i].fifo == fifo) {
         return channels[i].ops;
      }
   }
   return nullptr;
}

static bool gpu_has_class(const rm_capabilities* caps, uint32_t cls) {
   for (uint32_t i = 0; i < caps->class_count; ++i) {
      if (caps->classes[i] == cls) {
         return true;
      }
   }
   return false;
}

bool rm_channel_select(const rm_capabilities* caps, rm_profile* out) {
   for (size_t i = 0; i < sizeof channels / sizeof *channels; ++i) {
      if (gpu_has_class(caps, channels[i].fifo) && (!channels[i].usermode || gpu_has_class(caps, channels[i].usermode))) {
         out->fifo = channels[i].fifo;
         out->usermode = channels[i].usermode;
         out->virtual_ranges = channels[i].ops->use_virtual_range;
         return true;
      }
   }
   return false;
}

int32_t rm_backend_select(uint32_t branch, const rm_profile* profile, rm_backend* out) {
   if (!profile || !out) {
      return -EINVAL;
   }
   const rm_abi_ops* abi = rm_abi_select(branch);
   if (!abi) {
      return -ENOTSUP;
   }
   const rm_channel_ops* channel = rm_channel_ops_select(profile->fifo);
   if (!channel) {
      return -ENOTSUP;
   }
   out->abi = abi;
   out->channel = channel;
   return 0;
}
