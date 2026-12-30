#include "device.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <class/cl0000.h>
#include <class/cl0080.h>
#include <class/cl2080.h>
#include <ctrl/ctrl0000/ctrl0000gpu.h>
#include <ctrl/ctrl2080/ctrl2080fb.h>

#include "channel.h"
#include "memory.h"
#include "transport.h"

static void query_card_name(rm_card_info* card) {
   char path[128];
   snprintf(path, sizeof path, "/proc/driver/nvidia/gpus/%04x:%02x:%02x.%x/information", card->pci.domain, card->pci.bus, card->pci.slot,
            card->pci.function);
   FILE* file = fopen(path, "r");
   if (!file) {
      return;
   }
   char line[256];
   while (fgets(line, sizeof line, file)) {
      if (strncmp(line, "Model:", 6) != 0) {
         continue;
      }
      char* name = line + 6;
      while (*name == ' ' || *name == '\t') {
         ++name;
      }
      name[strcspn(name, "\r\n")] = '\0';
      if (*name) {
         snprintf(card->name, sizeof card->name, "%.*s", (int32_t)sizeof card->name - 1, name);
      }
      break;
   }
   fclose(file);
}

int32_t rm_query_memory_architecture(rm_device* dev, bool* unified, bool* coherent) {
   if (!dev || !dev->subdevice) {
      return -EINVAL;
   }
   if (unified) {
      *unified = false;
   }
   if (coherent) {
      *coherent = false;
   }
#if defined(NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB) && defined(NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO)
   NV2080_CTRL_FB_GET_INFO_V2_PARAMS params = {
       .fbInfoListSize = 3,
       .fbInfoList =
           {
               {.index = NV2080_CTRL_FB_INFO_INDEX_RAM_LOCATION, .data = 0},
               {.index = NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB, .data = 0},
               {.index = NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO, .data = 0},
           },
   };
   int32_t rc = rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_FB_GET_INFO_V2, &params, sizeof params);
   if (rc) {
      return rc;
   }
   uint32_t ram_location = params.fbInfoList[0].data;
   uint32_t is_zero_fb = params.fbInfoList[1].data;
   uint32_t coherence = params.fbInfoList[2].data;
   /* RAM_LOCATION is currently hardcoded to GPU_DEDICATED in RM. Keep it as
    * a fallback for future kernels that report SYS_SHARED correctly. */
   bool is_unified = is_zero_fb == 1 || ram_location == NV2080_CTRL_FB_INFO_RAM_LOCATION_SYS_SHARED;
   if (unified) {
      *unified = is_unified;
   }
   if (coherent) {
      *coherent = is_unified && coherence == NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO_FULLY_COHERENT;
   }
   return 0;
#else
   return -ENOTSUP;
#endif
}

int32_t rm_query_cards(rm_inventory* out) {
   if (!out) {
      return -EINVAL;
   }
   *out = (rm_inventory){0};

   int32_t fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      return -errno;
   }

   const rm_abi_ops* abi = nullptr;
   int32_t rc = rm_abi_detect(fd, &out->driver, &abi);
   if (rc) {
      close(fd);
      return rc;
   }
   out->abi = abi;

   nv_ioctl_card_info_t cards[NV_MAX_DEVICES] = {0};
   rc = rm_card_info_query(fd, cards);
   close(fd);
   if (rc) {
      return rc;
   }

   for (uint32_t i = 0; i < NV_MAX_DEVICES; ++i) {
      if (!cards[i].valid) {
         continue;
      }
      rm_card_info* card = &out->cards[out->count++];
      card->gpu_id = cards[i].gpu_id;
      card->minor_number = cards[i].minor_number;
      card->pci = cards[i].pci_info;
      card->raw = cards[i];
      query_card_name(card);
   }
   return 0;
}

static int32_t open_gpu(const rm_card_info* card) {
   char path[64];
   snprintf(path, sizeof path, "/dev/nvidia%u", card->minor_number);
   return open(path, O_RDWR | O_CLOEXEC);
}

int32_t rm_open(rm_device** out, const rm_inventory* inventory, const rm_card_info* card) {
   if (!out || !inventory || !card || !card->raw.valid) {
      return -EINVAL;
   }

   bool known = false;
   for (size_t i = 0; i < inventory->count && i < NV_MAX_DEVICES; ++i) {
      const rm_card_info* candidate = &inventory->cards[i];
      if (candidate->gpu_id == card->gpu_id && candidate->minor_number == card->minor_number && candidate->pci.domain == card->pci.domain &&
          candidate->pci.bus == card->pci.bus && candidate->pci.slot == card->pci.slot && candidate->pci.function == card->pci.function) {
         known = true;
         break;
      }
   }
   if (!known) {
      return -ENOENT;
   }

   const rm_abi_ops* abi = inventory->abi;
   if (!abi) {
      abi = rm_abi_select(inventory->driver.major);
   }
   if (!abi) {
      return -ENOTSUP;
   }

   rm_device* dev = calloc(1, sizeof *dev);
   if (!dev) {
      return -ENOMEM;
   }
   dev->ctl_fd = -1;
   dev->gpu_fd = -1;
   dev->card = *card;
   dev->driver = inventory->driver;
   dev->backend.abi = abi;
   pthread_mutex_init(&dev->rm_lock, nullptr);

   int32_t rc;
   dev->step = "open control";
   dev->ctl_fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
   if (dev->ctl_fd < 0) {
      rc = -errno;
      goto err;
   }
   dev->step = "open GPU";
   dev->gpu_fd = open_gpu(card);
   if (dev->gpu_fd < 0) {
      rc = -errno;
      goto err;
   }
   dev->step = "register GPU fd";
   rc = abi->register_fd(dev);
   if (rc) {
      goto err;
   }

   dev->step = "allocate client";
   NvHandle client = 0;
   rc = rm_alloc(dev, 0, &client, NV01_ROOT, nullptr, 0);
   if (rc) {
      goto err;
   }
   dev->client = client;

   NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS id = {.gpuId = card->gpu_id};
   dev->step = "query RM device instance";
   rc = rm_control(dev, dev->client, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2, &id, sizeof id);
   if (rc) {
      goto err;
   }
   dev->device_instance = id.deviceInstance;

   NV0080_ALLOC_PARAMETERS device = {.deviceId = id.deviceInstance};
   dev->step = "allocate device";
   NvHandle device_handle = 0;
   rc = rm_alloc(dev, dev->client, &device_handle, NV01_DEVICE_0, &device, sizeof device);
   if (rc) {
      goto err;
   }
   dev->device = device_handle;

   NV2080_ALLOC_PARAMETERS sub = {.subDeviceId = id.subDeviceInstance};
   dev->step = "allocate subdevice";
   NvHandle subdevice_handle = 0;
   rc = rm_alloc(dev, dev->device, &subdevice_handle, NV20_SUBDEVICE_0, &sub, sizeof sub);
   if (rc) {
      goto err;
   }
   dev->subdevice = subdevice_handle;

   dev->step = "detect unified memory";
   bool unified = false;
   bool coherent = false;
   if (rm_query_memory_architecture(dev, &unified, &coherent) == 0) {
      dev->unified_memory = unified;
      dev->fully_coherent = coherent;
   }

   dev->step = "select profile";
   rc = rm_profile_query(dev, &dev->profile);
   if (rc) {
      goto err;
   }
   rc = rm_backend_select(dev->driver.major, &dev->profile, &dev->backend);
   if (rc) {
      goto err;
   }

   dev->step = "create VA space";
   rc = rm_va_space_create(dev, &dev->va_space);
   if (rc) {
      goto err;
   }
   dev->step = "create error context";
   rc = rm_error_context_create(dev, &dev->error);
   if (rc) {
      goto err;
   }

   *out = dev;
   return 0;

err:
   rm_close(dev);
   return rc;
}

void rm_disconnect(rm_device* dev) {
   if (!dev) {
      return;
   }
   if (dev->error) {
      rm_error_context_destroy(dev->error);
      dev->error = nullptr;
   }
   if (dev->va_space) {
      rm_va_space_destroy(dev->va_space);
      dev->va_space = nullptr;
   }
   if (dev->client) {
      rm_free(dev, dev->client, dev->client);
      dev->client = 0;
   }
   if (dev->gpu_fd >= 0) {
      close(dev->gpu_fd);
      dev->gpu_fd = -1;
   }
   if (dev->ctl_fd >= 0) {
      close(dev->ctl_fd);
      dev->ctl_fd = -1;
   }
   dev->abandoned = true;
}

void rm_device_free(rm_device* dev) {
   if (!dev) {
      return;
   }
   pthread_mutex_destroy(&dev->rm_lock);
   free(dev);
}

void rm_close(rm_device* dev) {
   if (!dev) {
      return;
   }
   rm_disconnect(dev);
   rm_device_free(dev);
}

const char* rm_error_string(int32_t rc) {
   if (rc <= 0) {
      return rc ? strerror(-rc) : "OK";
   }
   switch ((uint32_t)rc) {
#define NV_STATUS_CODE(name, value, description) \
   case value:                                   \
      return #name;
#include <nvstatuscodes.h>
#undef NV_STATUS_CODE
      default:
         return "unknown RM status";
   }
}
