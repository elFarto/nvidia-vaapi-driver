#include "dmabuf.h"

#include <drm.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <nv-ioctl-numbers.h>
#include <nvkms-kapi-private.h>
#include <xf86drm.h>

#include <ctrl/ctrl0000/ctrl0000client.h>
#include <ctrl/ctrl0000/ctrl0000unix.h>

#include "nv_drm.h"
#include "rm/transport.h"

_Static_assert(sizeof(struct NvKmsKapiPrivImportMemoryParams) <= 0x20, "R470 import params exceed legacy size");

static int32_t export_handle(int32_t drm_fd, uint32_t handle, int32_t* prime_fd_out) {
   int32_t prime_fd = -1;
   int32_t rc = drmPrimeHandleToFD(drm_fd, handle, DRM_CLOEXEC | DRM_RDWR, &prime_fd);
   if (rc) {
      rc = -errno;
   }
   struct drm_gem_close release = {.handle = handle};
   if (drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &release) && !rc) {
      rc = -errno;
   }
   if (rc) {
      if (prime_fd >= 0) {
         close(prime_fd);
      }
      return rc;
   }
   *prime_fd_out = prime_fd;
   return 0;
}

static int32_t close_gem_handle(int32_t drm_fd, uint32_t handle) {
   struct drm_gem_close release = {.handle = handle};
   return drmIoctl(drm_fd, DRM_IOCTL_GEM_CLOSE, &release) ? -errno : 0;
}

int32_t nv_drm_import_memory(rm_device* dev, int32_t drm_fd, int32_t prime_fd, uint64_t size, rm_memory** out) {
   if (!dev || !out || drm_fd < 0 || prime_fd < 0 || !size || !dev->device || !dev->backend.abi || !dev->backend.abi->attach_gpu) {
      return -EINVAL;
   }
   *out = nullptr;
   struct stat st;
   if (!fstat(prime_fd, &st) && st.st_size > 0 && size > (uint64_t)st.st_size) {
      return -EINVAL;
   }
   uint32_t gem = 0;
   if (drmPrimeFDToHandle(drm_fd, prime_fd, &gem)) {
      return -errno;
   }
   int32_t rc = 0;
   struct drm_nvidia_gem_identify_object_params identify = {.handle = gem};
   if (drmIoctl(drm_fd, DRM_IOCTL_NVIDIA_GEM_IDENTIFY_OBJECT, &identify)) {
      rc = -errno;
   } else if (identify.object_type != NV_GEM_OBJECT_NVKMS) {
      rc = -ENOTSUP;
   }
   int32_t ctl_fd = -1;
   if (!rc) {
      ctl_fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
      if (ctl_fd < 0) {
         rc = -errno;
      } else {
         rc = dev->backend.abi->attach_gpu(dev, ctl_fd);
      }
   }
   if (!rc) {
      struct NvKmsKapiPrivExportMemoryParams params = {.memFd = ctl_fd};
      struct drm_nvidia_gem_export_nvkms_memory_params request = {
          .handle = gem,
          .nvkms_params_ptr = (uintptr_t)&params,
          .nvkms_params_size = sizeof params,
      };
      if (drmIoctl(drm_fd, DRM_IOCTL_NVIDIA_GEM_EXPORT_NVKMS_MEMORY, &request)) {
         rc = -errno;
      }
   }
   int32_t close_rc = close_gem_handle(drm_fd, gem);
   if (!rc) {
      rc = close_rc;
   }
   NvHandle handle = 0;
   if (!rc) {
      NV0000_CTRL_OS_UNIX_IMPORT_OBJECT_FROM_FD_PARAMS import = {
          .fd = ctl_fd,
          .object =
              {
                  .type = NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM,
                  .data.rmObject =
                      {
                          .hDevice = dev->device,
                          .hParent = dev->device,
                          .hObject = 0,
                      },
              },
      };
      rc = rm_control(dev, dev->client, NV0000_CTRL_CMD_OS_UNIX_IMPORT_OBJECT_FROM_FD, &import, sizeof import);
      if (!rc) {
         handle = import.object.data.rmObject.hObject;
         if (!handle) {
            rc = -EINVAL;
         }
      }
   }
   if (ctl_fd >= 0) {
      close(ctl_fd);
   }
   if (rc) {
      if (handle) {
         (void)rm_free(dev, dev->device, handle);
      }
      return rc;
   }

   NV0000_CTRL_CLIENT_GET_ADDR_SPACE_TYPE_PARAMS space = {.hObject = handle};
   rc = rm_control(dev, dev->client, NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE, &space, sizeof space);
   if (rc) {
      (void)rm_free(dev, dev->device, handle);
      return rc;
   }
   enum rm_memory_kind kind;
   switch (space.addrSpaceType) {
      case NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE_VIDMEM:
         kind = RM_MEMORY_KIND_LOCAL;
         break;
      case NV0000_CTRL_CMD_CLIENT_GET_ADDR_SPACE_TYPE_SYSMEM:
         kind = RM_MEMORY_KIND_SYSTEM;
         break;
      default:
         (void)rm_free(dev, dev->device, handle);
         return -ENOTSUP;
   }
   rc = rm_memory_wrap_imported(dev, kind, size, dev->device, handle, out);
   if (rc) {
      (void)rm_free(dev, dev->device, handle);
      return rc;
   }
   return 0;
}

int32_t nv_drm_export_shared(int32_t drm_fd, void* address, uint64_t size, int32_t* prime_fd_out) {
   struct drm_nvidia_gem_import_userspace_memory_params gem = {
       .size = size,
       .address = (uintptr_t)address,
   };
   if (drmIoctl(drm_fd, DRM_IOCTL_NVIDIA_GEM_IMPORT_USERSPACE_MEMORY, &gem)) {
      return -errno;
   }
   return export_handle(drm_fd, gem.handle, prime_fd_out);
}

int32_t nv_drm_export_memory(int32_t drm_fd, int32_t rm_fd, uint64_t size, uint32_t pitch, bool block_linear, bool generic_memory, uint32_t driver_major,
                             int32_t* prime_fd_out) {
   if (drm_fd < 0 || rm_fd < 0 || !size || !pitch || !prime_fd_out) {
      return -EINVAL;
   }
   struct NvKmsKapiPrivImportMemoryParams layout = {
       .memFd = rm_fd,
       .surfaceParams =
           {
               .layout = NvKmsSurfaceMemoryLayoutPitch,
           },
   };
   if (block_linear) {
      layout.surfaceParams.layout = NvKmsSurfaceMemoryLayoutBlockLinear;
      layout.surfaceParams.blockLinear.genericMemory = generic_memory;
      layout.surfaceParams.blockLinear.log2GobsPerBlock.y = 1;
      layout.surfaceParams.blockLinear.pitchInBlocks = pitch / 64;
   }
   uint8_t legacy_layout[0x20] = {0};
   const void* params = &layout;
   size_t params_size = sizeof layout;
   if (driver_major == 470) {
      memcpy(legacy_layout, &layout, sizeof layout);
      params = legacy_layout;
      params_size = sizeof legacy_layout;
   }
   struct drm_nvidia_gem_import_nvkms_memory_params gem = {
       .mem_size = size,
       .nvkms_params_ptr = (uintptr_t)params,
       .nvkms_params_size = params_size,
   };
   if (drmIoctl(drm_fd, DRM_IOCTL_NVIDIA_GEM_IMPORT_NVKMS_MEMORY, &gem)) {
      return -errno;
   }
   return export_handle(drm_fd, gem.handle, prime_fd_out);
}
