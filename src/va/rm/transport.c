#include "transport.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <class/cl003e.h>
#include <class/cl0071.h>
#include <ctrl/ctrl0080/ctrl0080dma.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>
#include <nv-ioctl-numbers.h>
#include <nv-unix-nvos-params-wrappers.h>
#include <nv_escape.h>

_Static_assert(sizeof(NVOS64_PARAMETERS) == 48, "RM allocation envelope");
_Static_assert(offsetof(NVOS64_PARAMETERS, paramsSize) == 32 && offsetof(NVOS64_PARAMETERS, flags) == 36, "legacy RM status offsets");
_Static_assert(sizeof(NVOS46_PARAMETERS) == 64 && offsetof(NVOS46_PARAMETERS, dmaOffset) == 0x30, "RM DMA map ABI");
_Static_assert(sizeof(nv_ioctl_nvos33_parameters_with_fd) == 56, "RM Linux map ABI");

typedef struct rm_dma_map_legacy {
   NvHandle hClient, hDevice, hDma, hMemory;
   uint64_t offset, length;
   uint32_t flags;
   uint64_t dmaOffset;
   uint32_t status;
} rm_dma_map_legacy;

_Static_assert(sizeof(rm_dma_map_legacy) == 56 && offsetof(rm_dma_map_legacy, dmaOffset) == 40, "R470 DMA map ABI");

const rm_abi_ops* detected_abi = nullptr;
rm_driver_version detected_driver = {0};

static int32_t rm_ioctl_fd(int32_t fd, uint32_t nr, void* arg, size_t size) {
   int32_t ret;
   do {
      ret = ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, NV_IOCTL_MAGIC, nr, size), arg);
   } while (ret < 0 && errno == EINTR);
   return ret < 0 ? -errno : 0;
}

static int32_t query_version_common(int32_t fd, nv_ioctl_rm_api_version_t* version) {
   *version = (nv_ioctl_rm_api_version_t){.cmd = NV_RM_API_VERSION_CMD_RELAXED};
   return rm_ioctl_fd(fd, NV_ESC_CHECK_VERSION_STR, version, sizeof *version);
}

int32_t rm_card_info_query(int32_t fd, nv_ioctl_card_info_t cards[NV_MAX_DEVICES]) {
   return rm_ioctl_fd(fd, NV_ESC_CARD_INFO, cards, NV_MAX_DEVICES * sizeof *cards);
}

static int32_t register_fd_common(rm_device* dev) {
   nv_ioctl_register_fd_t reg = {.ctl_fd = dev->ctl_fd};
   return rm_ioctl_fd(dev->gpu_fd, NV_ESC_REGISTER_FD, &reg, sizeof reg);
}

static int32_t attach_gpu_common(rm_device* dev, int32_t fd) {
   uint32_t gpu_id = dev->card.gpu_id;
   return rm_ioctl_fd(fd, NV_ESC_ATTACH_GPUS_TO_FD, &gpu_id, sizeof gpu_id);
}

/* The Unix heap ioctl pins userspace pages before creating the RM object.
 * Passing the virtual address directly to NV_ESC_RM_ALLOC fails on R470. */
static int32_t alloc_os_descriptor(rm_device* dev, NvHandle parent, NvHandle* handle, const NV_OS_DESC_MEMORY_ALLOCATION_PARAMS* params) {
   NVOS32_PARAMETERS args = {
       .hRoot = dev->client,
       .hObjectParent = parent,
       .function = NVOS32_FUNCTION_ALLOC_OS_DESCRIPTOR,
       .data.AllocOsDesc =
           {
               .type = params->type,
               .flags = params->flags,
               .attr = params->attr,
               .attr2 = params->attr2,
               .descriptor = params->descriptor,
               .limit = params->limit,
               .descriptorType = params->descriptorType,
           },
   };
   int32_t rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_VID_HEAP_CONTROL, &args, sizeof args);
   if (!rc && !args.status) {
      *handle = args.data.AllocOsDesc.hMemory;
   }
   return rc ? rc : (int32_t)args.status;
}

static int32_t alloc_common(rm_device* dev, NvHandle parent, NvHandle* handle, uint32_t cls, void* params, uint32_t size) {
   if (!dev || !handle) {
      return -EINVAL;
   }
   if (cls == NV01_MEMORY_SYSTEM_OS_DESCRIPTOR) {
      if (!params || size != sizeof(NV_OS_DESC_MEMORY_ALLOCATION_PARAMS)) {
         return -EINVAL;
      }
      return alloc_os_descriptor(dev, parent, handle, params);
   }
   NVOS64_PARAMETERS args = {
       .hRoot = dev->client,
       .hObjectParent = parent,
       .hObjectNew = 0,
       .hClass = cls,
       .pAllocParms = (NvP64)params,
       .paramsSize = size,
   };
   if (dev->driver.major < 535) {
      args.paramsSize = 0;
   }
   size_t envelope = dev->driver.major < 535 ? offsetof(NVOS64_PARAMETERS, status) : sizeof args;
   int32_t rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_ALLOC, &args, envelope);
   uint32_t status = dev->driver.major < 525 ? args.paramsSize : dev->driver.major < 535 ? args.flags : args.status;
   if (!rc && !status) {
      *handle = args.hObjectNew;
   }
   return rc ? rc : (int32_t)status;
}

static int32_t control_common(rm_device* dev, NvHandle object, uint32_t cmd, void* params, size_t size) {
   if (!dev) {
      return -EINVAL;
   }
   NVOS54_PARAMETERS args = {
       .hClient = dev->client,
       .hObject = object,
       .cmd = cmd,
       .params = (NvP64)params,
       .paramsSize = (uint32_t)size,
   };
   int32_t rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_CONTROL, &args, sizeof args);
   return rc ? rc : (int32_t)args.status;
}

static int32_t control_470(rm_device* dev, NvHandle object, uint32_t cmd, void* params, size_t size) {
   /* R470 checks the exact GPFIFO schedule payload length. */
   if (cmd == NVA06F_CTRL_CMD_GPFIFO_SCHEDULE) {
      size = offsetof(NVA06F_CTRL_GPFIFO_SCHEDULE_PARAMS, bSkipEnable);
   }
   return control_common(dev, object, cmd, params, size);
}

static int32_t free_common(rm_device* dev, NvHandle parent, NvHandle object) {
   if (!dev || !object) {
      return -EINVAL;
   }
   NVOS00_PARAMETERS args = {
       .hRoot = dev->client,
       .hObjectParent = parent,
       .hObjectOld = object,
   };
   int32_t rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_FREE, &args, sizeof args);
   return rc ? rc : (int32_t)args.status;
}

static int32_t open_gpu_fd(const rm_device* dev) {
   char path[64];
   snprintf(path, sizeof path, "/dev/nvidia%u", dev->card.minor_number);
   return open(path, O_RDWR | O_CLOEXEC);
}

static int32_t map_fd(int32_t fd, uint64_t cookie, size_t size, rm_cpu_mapping* map) {
   if (!map || !size) {
      return -EINVAL;
   }
   size_t page = (size_t)sysconf(_SC_PAGESIZE);
   if (!page) {
      return -EINVAL;
   }
   size_t offset = (size_t)(cookie % page);
   if (size > SIZE_MAX - offset - (page - 1)) {
      return -EOVERFLOW;
   }
   size_t length = (offset + size + page - 1) / page * page;
   void* base = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (base == MAP_FAILED) {
      return -errno;
   }
   *map = (rm_cpu_mapping){
       .ptr = (char*)base + offset,
       .base = base,
       .maplen = length,
   };
   return 0;
}

static int32_t map_cpu_common(rm_device* dev, enum rm_memory_kind kind, NvHandle memory, uint64_t length, rm_cpu_mapping* out) {
   if (!dev || !out || !length || length > SIZE_MAX) {
      return -EINVAL;
   }
   int32_t fd;
   if (kind == RM_MEMORY_KIND_SYSTEM) {
      fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
   } else {
      fd = open_gpu_fd(dev);
   }
   if (fd < 0) {
      return -errno;
   }

   nv_ioctl_nvos33_parameters_with_fd args = {
       .params =
           {
               .hClient = dev->client,
               .hDevice = dev->subdevice,
               .hMemory = memory,
               .length = length,
           },
       .fd = fd,
   };
   int32_t rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_MAP_MEMORY, &args, sizeof args);
   if (!rc) {
      rc = args.params.status ? (int32_t)args.params.status : map_fd(fd, (uintptr_t)args.params.pLinearAddress, (size_t)length, out);
   }
   close(fd);
   return rc;
}

static int32_t map_dma_470(rm_device* dev, NvHandle device, NvHandle dma, NvHandle memory, uint64_t offset, uint64_t length, uint32_t flags,
                           uint64_t* dma_offset) {
   if (!dev || !dma_offset || !length) {
      return -EINVAL;
   }

   rm_dma_map_legacy legacy = {
       .hClient = dev->client,
       .hDevice = device,
       .hDma = dma,
       .hMemory = memory,
       .offset = offset,
       .length = length,
       .flags = flags,
       .dmaOffset = *dma_offset,
   };
   int32_t rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_MAP_MEMORY_DMA, &legacy, sizeof legacy);
   if (!rc && !legacy.status) {
      *dma_offset = legacy.dmaOffset;
   }
   return rc ? rc : (int32_t)legacy.status;
}

static int32_t map_dma_common(rm_device* dev, NvHandle device, NvHandle dma, NvHandle memory, uint64_t offset, uint64_t length, uint32_t flags,
                              uint64_t* dma_offset) {
   if (!dev || !dma_offset || !length) {
      return -EINVAL;
   }

   NVOS46_PARAMETERS args = {
       .hClient = dev->client,
       .hDevice = device,
       .hDma = dma,
       .hMemory = memory,
       .offset = offset,
       .length = length,
       .flags = flags,
       .dmaOffset = *dma_offset,
   };
   int32_t rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_MAP_MEMORY_DMA, &args, sizeof args);
   if (!rc && !args.status) {
      *dma_offset = args.dmaOffset;
   }
   return rc ? rc : (int32_t)args.status;
}

static int32_t unmap_dma_common(rm_device* dev, NvHandle device, NvHandle dma, NvHandle memory, uint32_t flags, uint64_t dma_offset, uint64_t length) {
   if (!dev) {
      return -EINVAL;
   }
   NVOS47_PARAMETERS args = {
       .hClient = dev->client,
       .hDevice = device,
       .hDma = dma,
       .hMemory = memory,
       .flags = flags,
       .dmaOffset = dma_offset,
       .size = length,
   };
   int32_t rc = rm_ioctl_fd(dev->ctl_fd, NV_ESC_RM_UNMAP_MEMORY_DMA, &args, sizeof args);
   return rc ? rc : (int32_t)args.status;
}

static int32_t invalidate_tlb_common(rm_device* dev, NvHandle vaspace, bool all) {
   if (!dev) {
      return -EINVAL;
   }
   NV0080_CTRL_DMA_INVALIDATE_TLB_PARAMS args = {
       .hVASpace = all ? 0 : vaspace,
       .flags = all ? DRF_DEF(0080, _CTRL_DMA_INVALIDATE_TLB, _ALL, _TRUE) : DRF_DEF(0080, _CTRL_DMA_INVALIDATE_TLB, _ALL, _FALSE),
   };
   return control_common(dev, dev->device, NV0080_CTRL_CMD_DMA_INVALIDATE_TLB, &args, sizeof args);
}

int32_t rm_alloc(rm_device* dev, NvHandle parent, NvHandle* handle, uint32_t cls, void* params, uint32_t size) {
   if (!dev || !dev->backend.abi || !dev->backend.abi->alloc) {
      return -ENOTSUP;
   }
   return dev->backend.abi->alloc(dev, parent, handle, cls, params, size);
}

int32_t rm_control(rm_device* dev, NvHandle object, uint32_t cmd, void* params, size_t size) {
   if (!dev || !dev->backend.abi || !dev->backend.abi->control) {
      return -ENOTSUP;
   }
   return dev->backend.abi->control(dev, object, cmd, params, size);
}

int32_t rm_free(rm_device* dev, NvHandle parent, NvHandle object) {
   if (!dev || !dev->backend.abi || !dev->backend.abi->free) {
      return -ENOTSUP;
   }
   return dev->backend.abi->free(dev, parent, object);
}

int32_t rm_object_alloc(rm_device* dev, const rm_object* parent, uint32_t cls, void* params, uint32_t size, rm_object* out) {
   if (!dev || !out) {
      return -EINVAL;
   }
   NvHandle parent_handle = parent ? parent->handle : dev->device;
   NvHandle handle = 0;
   int32_t rc = rm_alloc(dev, parent_handle, &handle, cls, params, size);
   if (rc) {
      return rc;
   }
   *out = (rm_object){
       .dev = dev,
       .parent = parent_handle,
       .handle = handle,
       .cls = cls,
   };
   return 0;
}

int32_t rm_object_control(rm_object* obj, uint32_t cmd, void* params, size_t size) {
   if (!obj || !obj->dev || !obj->handle) {
      return -EINVAL;
   }
   return rm_control(obj->dev, obj->handle, cmd, params, size);
}

void rm_object_free(rm_object* obj) {
   if (!obj || !obj->dev || !obj->handle) {
      return;
   }
   if (!obj->dev->abandoned) {
      rm_free(obj->dev, obj->parent, obj->handle);
   }
   obj->handle = 0;
}

int32_t rm_object_cpu_map(rm_device* dev, const rm_object* obj, uint64_t length, rm_cpu_mapping* out) {
   if (!dev || !obj || !obj->handle || !out) {
      return -EINVAL;
   }
   if (!dev->backend.abi || !dev->backend.abi->map_cpu) {
      return -ENOTSUP;
   }
   return dev->backend.abi->map_cpu(dev, RM_MEMORY_KIND_LOCAL, obj->handle, length, out);
}

static const rm_abi_ops abi_470 = {
    .name = "R470",
    .register_fd = register_fd_common,
    .attach_gpu = attach_gpu_common,
    .alloc = alloc_common,
    .control = control_470,
    .free = free_common,
    .map_cpu = map_cpu_common,
    .map_dma = map_dma_470,
    .unmap_dma = unmap_dma_common,
    .invalidate_tlb = invalidate_tlb_common,
};

static const rm_abi_ops abi_580 = {
    .name = "R580",
    .register_fd = register_fd_common,
    .attach_gpu = attach_gpu_common,
    .alloc = alloc_common,
    .control = control_common,
    .free = free_common,
    .map_cpu = map_cpu_common,
    .map_dma = map_dma_common,
    .unmap_dma = unmap_dma_common,
    .invalidate_tlb = invalidate_tlb_common,
};

static const rm_abi_ops abi_610 = {
    .name = "R610",
    .register_fd = register_fd_common,
    .attach_gpu = attach_gpu_common,
    .alloc = alloc_common,
    .control = control_common,
    .free = free_common,
    .map_cpu = map_cpu_common,
    .map_dma = map_dma_common,
    .unmap_dma = unmap_dma_common,
    .invalidate_tlb = invalidate_tlb_common,
};

const rm_abi_ops* rm_abi_select(uint32_t branch) {
   switch (branch) {
      case 470:
         return &abi_470;
      case 580:
      case 590:
      case 595:
         return &abi_580;
      case 610:
      case 615:
      case 620:
         return &abi_610;
      default:
         return nullptr;
   }
}

static bool read_module_version(char* out, size_t out_size) {
   FILE* module_version = fopen("/sys/module/nvidia/version", "r");
   if (!module_version) {
      return false;
   }
   bool ok = false;
   if (fgets(out, (int32_t)out_size, module_version)) {
      out[strcspn(out, "\r\n")] = '\0';
      ok = out[0] != '\0';
   }
   fclose(module_version);
   return ok;
}

static int32_t detect_version_string(int32_t fd, char version[64]) {
   nv_ioctl_rm_api_version_t api = {0};
   int32_t rc = query_version_common(fd, &api);
   api.versionString[sizeof api.versionString - 1] = '\0';
   if (api.versionString[0]) {
      snprintf(version, 64, "%s", api.versionString);
      return 0;
   }
   if (read_module_version(version, 64)) {
      return 0;
   }
   return rc ? rc : -EINVAL;
}

static int32_t parse_driver_version(const char* string, rm_driver_version* out) {
   if (!string || !*string || !out) {
      return -EINVAL;
   }
   *out = (rm_driver_version){0};
   char* end = nullptr;
   out->major = (uint32_t)strtoul(string, &end, 10);
   if (end == string || !out->major) {
      return -EINVAL;
   }
   if (*end == '.') {
      out->minor = (uint32_t)strtoul(end + 1, nullptr, 10);
   }
   snprintf(out->string, sizeof out->string, "%s", string);
   return 0;
}

int32_t rm_abi_detect(int32_t fd, rm_driver_version* version, const rm_abi_ops** abi) {
   if (!detected_abi) {
      char version_string[64] = {0};
      int32_t rc = detect_version_string(fd, version_string);
      if (rc) {
         return rc;
      }

      rm_driver_version driver;
      rc = parse_driver_version(version_string, &driver);
      if (rc) {
         return rc;
      }

      const rm_abi_ops* ops = rm_abi_select(driver.major);
      if (!ops) {
         return -ENOTSUP;
      }

      detected_abi = ops;
      detected_driver = driver;
   }

   *abi = detected_abi;
   *version = detected_driver;

   return 0;
}