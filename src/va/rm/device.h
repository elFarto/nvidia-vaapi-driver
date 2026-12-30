#ifndef NV_RM_DEVICE_H
#define NV_RM_DEVICE_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <nv-ioctl.h>
#include <nvlimits.h>
#include <nvos.h>

#include "backend.h"
#include "profile.h"

typedef struct rm_device rm_device;

typedef struct rm_object {
   rm_device* dev;
   NvHandle parent;
   NvHandle handle;
   uint32_t cls;
} rm_object;

typedef struct rm_driver_version {
   uint32_t major;
   uint32_t minor;
   char string[64];
} rm_driver_version;

typedef struct rm_card_info {
   uint32_t gpu_id;
   uint32_t minor_number;
   nv_pci_info_t pci;
   nv_ioctl_card_info_t raw;
   char name[128];
} rm_card_info;

typedef struct rm_inventory {
   rm_driver_version driver;
   const rm_abi_ops* abi;
   rm_card_info cards[NV_MAX_DEVICES];
   size_t count;
} rm_inventory;

typedef struct rm_va_space rm_va_space;
typedef struct rm_error_context rm_error_context;

typedef struct rm_device {
   int32_t ctl_fd;
   int32_t gpu_fd;

   rm_card_info card;
   rm_driver_version driver;

   rm_profile profile;
   rm_backend backend;

   NvHandle client;
   NvHandle device;
   NvHandle subdevice;
   uint32_t device_instance;

   rm_va_space* va_space;
   rm_error_context* error;

   bool unified_memory; /* Zero-FB GPU backed by system memory. */
   bool fully_coherent; /* COHERENCE_INFO reported FULLY_COHERENT. */

   pthread_mutex_t rm_lock;
   const char* step;
   bool abandoned; /* RM client is gone; wrapper cleanup must not call RM. */
} rm_device;

int32_t rm_query_cards(rm_inventory* out);
/* Query whether this GPU is a zero-FB/unified-memory device. Returns an RM
 * status or negative errno; unsupported queries leave both outputs false. */
int32_t rm_query_memory_architecture(rm_device* dev, bool* unified, bool* coherent);
int32_t rm_open(rm_device** out, const rm_inventory* inventory, const rm_card_info* card);
/* Tear down the RM client and mappings, then mark the device abandoned so
 * remaining wrapper objects can be released without further RM calls. */
void rm_disconnect(rm_device* dev);
void rm_device_free(rm_device* dev);
void rm_close(rm_device* dev);
const char* rm_error_string(int32_t rc);

#endif
