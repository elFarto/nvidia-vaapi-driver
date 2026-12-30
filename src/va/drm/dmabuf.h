#ifndef NV_VA_DRM_DMABUF_H
#define NV_VA_DRM_DMABUF_H

#include <stdbool.h>
#include <stdint.h>

#include "rm/device.h"
#include "rm/memory.h"

int32_t nv_drm_export_shared(int32_t drm_fd, void* address, uint64_t size, int32_t* prime_fd_out);
int32_t nv_drm_export_memory(int32_t drm_fd, int32_t rm_fd, uint64_t size, uint32_t pitch, bool block_linear, bool generic_memory, uint32_t driver_major,
                             int32_t* prime_fd_out);
/* Import an NVKMS-backed client DMA-BUF as an RM memory object. */
int32_t nv_drm_import_memory(rm_device* dev, int32_t drm_fd, int32_t prime_fd, uint64_t size, rm_memory** out);

#endif
