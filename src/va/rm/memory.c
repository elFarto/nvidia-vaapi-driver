#include "memory.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <class/cl0002.h>
#include <class/cl003e.h>
#include <class/cl0040.h>
#include <class/cl0070.h>
#include <class/cl0071.h>
#include <class/cl50a0.h>
#include <ctrl/ctrl0000/ctrl0000unix.h>

#include "transport.h"

typedef struct rm_error_context_size {
   char bytes[0xb0];
} rm_error_context_size;

static bool add_overflow(uint64_t a, uint64_t b, uint64_t* out) {
   if (a > UINT64_MAX - b) {
      return true;
   }
   *out = a + b;
   return false;
}

int32_t rm_va_space_create(rm_device* dev, rm_va_space** out) {
   if (!dev || !out) {
      return -EINVAL;
   }
   rm_va_space* space = calloc(1, sizeof *space);
   if (!space) {
      return -ENOMEM;
   }
   space->dev = dev;
   NV_MEMORY_VIRTUAL_ALLOCATION_PARAMS params = {0};
   int32_t rc = rm_object_alloc(dev, nullptr, NV01_MEMORY_VIRTUAL, &params, 0, &space->object);
   if (rc) {
      free(space);
      return rc;
   }
   *out = space;
   return 0;
}

void rm_va_space_destroy(rm_va_space* space) {
   if (!space) {
      return;
   }
   space->mappings = nullptr;
   rm_object_free(&space->object);
   free(space);
}

int32_t rm_va_range_alloc(rm_device* dev, rm_va_range* range, uint64_t size, uint64_t alignment, uint32_t owner, bool virtual_object) {
   if (!dev || !range) {
      return -EINVAL;
   }
   *range = (rm_va_range){0};
   range->dev = dev;
   if (!virtual_object || !dev->profile.virtual_ranges) {
      if (!dev->va_space) {
         return -EINVAL;
      }
      range->object = dev->va_space->object;
      range->owns_object = false;
      return 0;
   }
   NV_MEMORY_ALLOCATION_PARAMS params = {
       .owner = owner,
       .type = NVOS32_TYPE_DMA,
       .flags = NVOS32_ALLOC_FLAGS_VIRTUAL | NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE,
       .size = size,
       .alignment = alignment,
   };
   int32_t rc = rm_object_alloc(dev, nullptr, NV50_MEMORY_VIRTUAL, &params, 0, &range->object);
   if (rc) {
      return rc;
   }
   range->owns_object = true;
   return 0;
}

void rm_va_range_free(rm_va_range* range) {
   if (!range) {
      return;
   }
   if (range->owns_object) {
      rm_object_free(&range->object);
   }
   *range = (rm_va_range){0};
}

static void local_params(rm_device* dev, uint64_t size, uint64_t alignment, uint32_t flags, NV_MEMORY_ALLOCATION_PARAMS* params) {
   *params = (NV_MEMORY_ALLOCATION_PARAMS){0};
   params->owner = (flags & RM_MEMORY_IMAGE) ? 0xf00 : dev->client;
   params->type = (flags & RM_MEMORY_IMAGE) ? NVOS32_TYPE_IMAGE : NVOS32_TYPE_DMA;
   params->flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
   if (flags & RM_MEMORY_PERSISTENT) {
      params->flags |= NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM;
   }
   if (flags & RM_MEMORY_IGNORE_BANK) {
      params->flags |= NVOS32_ALLOC_FLAGS_IGNORE_BANK_PLACEMENT;
   }
   if (!(flags & RM_MEMORY_MAP_REQUIRED)) {
      params->flags |= NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED;
   }
   params->attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB);
   if (flags & RM_MEMORY_CONTIGUOUS) {
      params->attr |= DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS);
   }
   if (flags & RM_MEMORY_BLOCK_LINEAR) {
      params->attr |= DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR);
   }
   if (flags & RM_MEMORY_WRITE_COMBINE) {
      params->attr |= DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE);
   }
   params->size = size;
   params->alignment = alignment ? alignment : 0x100;
}

static void system_params(rm_device* dev, uint64_t size, uint64_t alignment, uint32_t flags, NV_MEMORY_ALLOCATION_PARAMS* params) {
   *params = (NV_MEMORY_ALLOCATION_PARAMS){0};
   params->owner = dev->client;
   params->type = NVOS32_TYPE_DMA;
   params->flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
   if (!(flags & RM_MEMORY_MAP_REQUIRED)) {
      params->flags |= NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED;
   }
   params->attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB) | DRF_DEF(OS32, _ATTR, _LOCATION, _PCI);
   if (flags & RM_MEMORY_CONTIGUOUS) {
      params->attr |= DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS);
   } else {
      params->attr |= DRF_DEF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS);
   }
   if (flags & RM_MEMORY_WRITE_COMBINE) {
      params->attr |= DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE);
   } else if (flags & RM_MEMORY_WRITE_BACK) {
      params->attr |= DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_BACK);
   } else {
      params->attr |= DRF_DEF(OS32, _ATTR, _COHERENCY, _CACHED);
   }
   params->size = size;
   params->alignment = alignment ? alignment : 0x100;
}

/* Zero-FB systems have no dedicated VRAM: GPU-local surfaces must be
 * allocated from the system memory class with block-linear/contiguous
 * attributes while keeping local placement semantics in the driver. */
static void unified_local_params(rm_device* dev, uint64_t size, uint64_t alignment, uint32_t flags, NV_MEMORY_ALLOCATION_PARAMS* params) {
   *params = (NV_MEMORY_ALLOCATION_PARAMS){0};
   params->owner = dev->client;
   params->type = (flags & RM_MEMORY_IMAGE) ? NVOS32_TYPE_IMAGE : NVOS32_TYPE_DMA;
   params->flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE;
   if (flags & RM_MEMORY_IGNORE_BANK) {
      params->flags |= NVOS32_ALLOC_FLAGS_IGNORE_BANK_PLACEMENT;
   }
   if (!(flags & RM_MEMORY_MAP_REQUIRED)) {
      params->flags |= NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED;
   }
   params->attr = DRF_DEF(OS32, _ATTR, _LOCATION, _PCI) | DRF_DEF(OS32, _ATTR, _DEPTH, _UNKNOWN);
   if (flags & RM_MEMORY_BLOCK_LINEAR) {
      params->attr |= DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _BIG) | DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR);
   } else {
      params->attr |= DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB);
   }
   if (flags & RM_MEMORY_CONTIGUOUS) {
      params->attr |= DRF_DEF(OS32, _ATTR, _PHYSICALITY, _CONTIGUOUS);
   } else {
      params->attr |= DRF_DEF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS);
   }
   if (flags & RM_MEMORY_WRITE_COMBINE) {
      params->attr |= DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE);
   } else if (flags & RM_MEMORY_WRITE_BACK) {
      params->attr |= DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_BACK);
   } else if (flags & RM_MEMORY_CACHED) {
      params->attr |= DRF_DEF(OS32, _ATTR, _COHERENCY, _CACHED);
   }
   if (flags & RM_MEMORY_IMAGE) {
      params->attr2 = DRF_DEF(OS32, _ATTR2, _ZBC, _PREFER_NO_ZBC) | DRF_DEF(OS32, _ATTR2, _GPU_CACHEABLE, _YES);
   }
   params->size = size;
   params->alignment = alignment ? alignment : 0x100;
}

/* R470 cannot expose the scatterlist of an NVKMS allocation to i915.
 * Register shared pages with RM and NVIDIA DRM independently instead. */
static int32_t register_shared(rm_memory* memory) {
   rm_device* dev = memory->dev;
   void* ptr = mmap(nullptr, memory->size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
   if (ptr == MAP_FAILED) {
      return -errno;
   }
   NV_OS_DESC_MEMORY_ALLOCATION_PARAMS params = {
       .type = NVOS32_TYPE_DMA,
       .flags = NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED,
       .attr = DRF_DEF(OS32, _ATTR, _LOCATION, _PCI) | DRF_DEF(OS32, _ATTR, _PHYSICALITY, _NONCONTIGUOUS) | DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_BACK),
       .attr2 = DRF_DEF(OS32, _ATTR2, _GPU_CACHEABLE, _NO),
       .descriptorType = NVOS32_DESCRIPTOR_TYPE_VIRTUAL_ADDRESS,
       .descriptor = ptr,
       .limit = memory->size - 1,
   };
   int32_t rc = rm_object_alloc(dev, nullptr, NV01_MEMORY_SYSTEM_OS_DESCRIPTOR, &params, sizeof params, &memory->object);
   if (rc) {
      munmap(ptr, memory->size);
      return rc;
   }
   memory->shared = ptr;
   return 0;
}

int32_t rm_memory_alloc(rm_device* dev, enum rm_memory_kind kind, uint64_t size, uint64_t alignment, uint32_t flags, rm_memory** out) {
   if (!dev || !out || !size || (kind != RM_MEMORY_KIND_SYSTEM && kind != RM_MEMORY_KIND_SHARED && kind != RM_MEMORY_KIND_LOCAL)) {
      return -EINVAL;
   }
   rm_memory* memory = calloc(1, sizeof *memory);
   if (!memory) {
      return -ENOMEM;
   }
   memory->dev = dev;
   memory->kind = kind;
   memory->size = size;
   memory->refs = 1;

   if (kind == RM_MEMORY_KIND_SHARED) {
      int32_t rc = register_shared(memory);
      if (rc) {
         free(memory);
         return rc;
      }
      *out = memory;
      return 0;
   }

   NV_MEMORY_ALLOCATION_PARAMS params = {0};
   bool system_class = kind == RM_MEMORY_KIND_SYSTEM || (kind == RM_MEMORY_KIND_LOCAL && dev->unified_memory);
   if (kind == RM_MEMORY_KIND_SYSTEM) {
      system_params(dev, size, alignment, flags, &params);
   } else if (dev->unified_memory) {
      unified_local_params(dev, size, alignment, flags, &params);
   } else {
      local_params(dev, size, alignment, flags, &params);
   }
   uint32_t cls = system_class ? NV01_MEMORY_SYSTEM : NV01_MEMORY_LOCAL_USER;
   int32_t rc = rm_object_alloc(dev, nullptr, cls, &params, 0, &memory->object);
   if (rc) {
      free(memory);
      return rc;
   }
   memory->system_backed = system_class;
   *out = memory;
   return 0;
}

int32_t rm_memory_wrap_imported(rm_device* dev, enum rm_memory_kind kind, uint64_t size, NvHandle parent, NvHandle handle, rm_memory** out) {
   if (!dev || !out || !size || !parent || !handle || (kind != RM_MEMORY_KIND_SYSTEM && kind != RM_MEMORY_KIND_LOCAL)) {
      return -EINVAL;
   }
   rm_memory* memory = calloc(1, sizeof *memory);
   if (!memory) {
      return -ENOMEM;
   }
   memory->dev = dev;
   memory->kind = kind;
   memory->system_backed = kind == RM_MEMORY_KIND_SYSTEM;
   memory->size = size;
   memory->refs = 1;
   memory->object = (rm_object){
       .dev = dev,
       .parent = parent,
       .handle = handle,
   };
   *out = memory;
   return 0;
}

int32_t rm_memory_ref(rm_memory* memory) {
   if (!memory || !memory->dev) {
      return -EINVAL;
   }
   pthread_mutex_lock(&memory->dev->rm_lock);
   ++memory->refs;
   pthread_mutex_unlock(&memory->dev->rm_lock);
   return 0;
}

void rm_memory_unref(rm_memory* memory) {
   if (!memory || !memory->dev) {
      return;
   }
   pthread_mutex_lock(&memory->dev->rm_lock);
   bool last = --memory->refs == 0;
   pthread_mutex_unlock(&memory->dev->rm_lock);
   if (!last) {
      return;
   }
   if (!memory->dev->abandoned) {
      rm_object_free(&memory->object);
   }
   if (memory->shared) {
      munmap(memory->shared, memory->size);
   }
   free(memory);
}

int32_t rm_memory_export_fd(rm_memory* memory, int32_t* fd_out) {
   if (!memory || !memory->dev || !fd_out || memory->kind == RM_MEMORY_KIND_SHARED) {
      return -EINVAL;
   }
   rm_device* dev = memory->dev;
   if (!dev->backend.abi || !dev->backend.abi->attach_gpu) {
      return -ENOTSUP;
   }
   int32_t fd = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
   if (fd < 0) {
      return -errno;
   }
   int32_t rc = dev->backend.abi->attach_gpu(dev, fd);
   if (!rc) {
      NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TO_FD_PARAMS params = {
          .fd = fd,
          .object =
              {
                  .type = NV0000_CTRL_OS_UNIX_EXPORT_OBJECT_TYPE_RM,
                  .data.rmObject =
                      {
                          .hDevice = memory->object.parent,
                          .hParent = memory->object.parent,
                          .hObject = memory->object.handle,
                      },
              },
      };
      rc = rm_control(dev, dev->client, NV0000_CTRL_CMD_OS_UNIX_EXPORT_OBJECT_TO_FD, &params, sizeof params);
   }
   if (rc) {
      close(fd);
      return rc;
   }
   *fd_out = fd;
   return 0;
}

int32_t rm_memory_cpu_map(rm_memory* memory, uint64_t offset, uint64_t size, rm_cpu_mapping* out) {
   if (!memory || !memory->dev || !out || !size) {
      return -EINVAL;
   }
   uint64_t end;
   if (add_overflow(offset, size, &end) || end > memory->size) {
      return -EINVAL;
   }
   rm_device* dev = memory->dev;
   if (!dev->backend.abi || !dev->backend.abi->map_cpu) {
      return -ENOTSUP;
   }

   /* Map the whole object at offset zero, then present the requested view.
    * Linux picks the mapping path from the actual allocation class, not the
    * semantic local placement kind. */
   rm_cpu_mapping mapping = {0};
   enum rm_memory_kind map_kind = memory->system_backed ? RM_MEMORY_KIND_SYSTEM : memory->kind;
   int32_t rc = dev->backend.abi->map_cpu(dev, map_kind, memory->object.handle, memory->size, &mapping);
   if (rc) {
      return rc;
   }
   mapping.ptr = (char*)mapping.ptr + offset;
   *out = mapping;
   return 0;
}

void rm_memory_cpu_unmap(rm_memory* memory, rm_cpu_mapping* map) {
   (void)memory;
   if (!map || !map->base) {
      return;
   }
   munmap(map->base, map->maplen);
   *map = (rm_cpu_mapping){0};
}

static int32_t map_gpu_locked(rm_device* dev, rm_va_range* range, uint64_t range_offset, rm_region region, uint32_t flags, rm_gpu_mapping* out) {
   if (!dev->va_space) {
      return -EINVAL;
   }
   if (!region.memory || region.memory->dev != dev || !region.size || !out) {
      return -EINVAL;
   }
   uint64_t region_end;
   if (add_overflow(region.offset, region.size, &region_end) || region_end > region.memory->size) {
      return -EINVAL;
   }
   if (!dev->backend.abi || !dev->backend.abi->map_dma) {
      return -ENOTSUP;
   }

   if (range && (range->dev != dev || !range->object.handle)) {
      return -EINVAL;
   }
   if (range_offset && (!range || !range->owns_object || range_offset > UINT64_MAX - region.size)) {
      return -EINVAL;
   }
   NvHandle h_dma = range ? range->object.handle : dev->va_space->object.handle;
   uint64_t va = range_offset;
   int32_t rc = dev->backend.abi->map_dma(dev, dev->device, h_dma, region.memory->object.handle, region.offset, region.size, flags, &va);
   if (rc) {
      return rc;
   }
   uint64_t va_end;
   if (add_overflow(va, region.size, &va_end)) {
      if (dev->backend.abi->unmap_dma) {
         dev->backend.abi->unmap_dma(dev, dev->device, h_dma, region.memory->object.handle, 0, va, region.size);
      }
      return -EOVERFLOW;
   }

   *out = (rm_gpu_mapping){
       .region = region,
       .space = dev->va_space,
       .va = va,
       .flags = flags,
       .tlb_pending = (flags & RM_GPU_MAP_DEFER_TLB) != 0,
       .h_dma = h_dma,
       .next = dev->va_space->mappings,
       .prev = nullptr,
   };
   if (out->tlb_pending) {
      dev->va_space->tlb_needs_flush = true;
   }
   if (dev->va_space->mappings) {
      dev->va_space->mappings->prev = out;
   }
   dev->va_space->mappings = out;
   return 0;
}

int32_t rm_memory_gpu_map_range(rm_device* dev, rm_va_range* range, uint64_t range_offset, rm_region region, uint32_t flags, rm_gpu_mapping* out) {
   if (!dev) {
      return -EINVAL;
   }
   pthread_mutex_lock(&dev->rm_lock);
   int32_t rc = map_gpu_locked(dev, range, range_offset, region, flags, out);
   pthread_mutex_unlock(&dev->rm_lock);
   return rc;
}

int32_t rm_memory_gpu_map(rm_device* dev, rm_region region, uint32_t flags, rm_gpu_mapping* out) {
   return rm_memory_gpu_map_range(dev, nullptr, 0, region, flags, out);
}

void rm_memory_gpu_unmap(rm_device* dev, rm_gpu_mapping* map) {
   if (!dev || !map || !map->space || !map->va) {
      return;
   }
   if (dev->abandoned) {
      *map = (rm_gpu_mapping){0};
      return;
   }
   rm_va_space* space = map->space;
   pthread_mutex_lock(&dev->rm_lock);
   for (rm_gpu_mapping* it = space->mappings; it; it = it->next) {
      if (it != map) {
         continue;
      }
      if (it->prev) {
         it->prev->next = it->next;
      } else {
         space->mappings = it->next;
      }
      if (it->next) {
         it->next->prev = it->prev;
      }
      break;
   }

   bool deferred = map->tlb_pending;
   uint32_t unmap_flags = deferred ? DRF_DEF(OS47, _FLAGS, _DEFER_TLB_INVALIDATION, _TRUE) : 0;
   int32_t rc = -ENOTSUP;
   if (dev->backend.abi && dev->backend.abi->unmap_dma) {
      rc = dev->backend.abi->unmap_dma(dev, dev->device, map->h_dma, map->region.memory->object.handle, unmap_flags, map->va, 0);
   }
   if (rc || deferred) {
      space->tlb_needs_flush = true;
   }
   *map = (rm_gpu_mapping){0};
   pthread_mutex_unlock(&dev->rm_lock);
}

/* Move a live mapping into its stable owner without unmapping it. */
void rm_memory_gpu_move(rm_device* dev, rm_gpu_mapping* dst, rm_gpu_mapping* src) {
   if (!dev || !dst || !src || dst == src || !src->space || !src->va) {
      return;
   }
   if (dev->abandoned) {
      *dst = *src;
      *src = (rm_gpu_mapping){0};
      return;
   }
   rm_va_space* space = src->space;
   pthread_mutex_lock(&dev->rm_lock);
   if (src->prev) {
      src->prev->next = dst;
   } else {
      space->mappings = dst;
   }
   if (src->next) {
      src->next->prev = dst;
   }
   *dst = *src;
   *src = (rm_gpu_mapping){0};
   pthread_mutex_unlock(&dev->rm_lock);
}

static int32_t invalidate_tlb_locked(rm_device* dev) {
   if (!dev->va_space) {
      return -EINVAL;
   }
   if (!dev->backend.abi || !dev->backend.abi->invalidate_tlb) {
      return -ENOTSUP;
   }
   int32_t rc = dev->backend.abi->invalidate_tlb(dev, dev->va_space->object.handle, true);
   if (rc) {
      return rc;
   }
   dev->va_space->tlb_needs_flush = false;
   for (rm_gpu_mapping* it = dev->va_space->mappings; it; it = it->next) {
      it->tlb_pending = false;
   }
   return 0;
}

int32_t rm_tlb_invalidate(rm_device* dev) {
   if (!dev) {
      return -EINVAL;
   }
   if (dev->abandoned) {
      return 0;
   }
   pthread_mutex_lock(&dev->rm_lock);
   int32_t rc = invalidate_tlb_locked(dev);
   pthread_mutex_unlock(&dev->rm_lock);
   return rc;
}

int32_t rm_tlb_invalidate_if_pending(rm_device* dev) {
   if (!dev) {
      return -EINVAL;
   }
   if (dev->abandoned) {
      return 0;
   }
   pthread_mutex_lock(&dev->rm_lock);
   int32_t rc = 0;
   if (dev->va_space && dev->va_space->tlb_needs_flush) {
      rc = invalidate_tlb_locked(dev);
   }
   pthread_mutex_unlock(&dev->rm_lock);
   return rc;
}

int32_t rm_error_context_create(rm_device* dev, rm_error_context** out) {
   if (!dev || !out) {
      return -EINVAL;
   }
   rm_error_context* ctx = calloc(1, sizeof *ctx);
   if (!ctx) {
      return -ENOMEM;
   }
   ctx->dev = dev;
   const uint64_t bytes = sizeof(rm_error_context_size);
   int32_t rc = rm_memory_alloc(dev, RM_MEMORY_KIND_SYSTEM, bytes, 0, RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_WRITE_BACK, &ctx->memory);
   if (rc) {
      goto err;
   }
   rc = rm_memory_cpu_map(ctx->memory, 0, bytes, &ctx->cpu);
   if (rc) {
      goto err_memory;
   }
   memset(ctx->cpu.ptr, 0, (size_t)bytes);
   rc = rm_memory_gpu_map(dev,
                          (rm_region){
                              .memory = ctx->memory,
                              .offset = 0,
                              .size = bytes,
                          },
                          RM_GPU_MAP_COHERENT, &ctx->gpu);
   if (rc) {
      goto err_cpu;
   }
   ctx->va = ctx->gpu.va;

   NV_CONTEXT_DMA_ALLOCATION_PARAMS params = {
       .flags = DRF_DEF(OS03, _FLAGS, _TYPE, _NOTIFIER) | DRF_DEF(OS03, _FLAGS, _HASH_TABLE, _DISABLE),
       .hMemory = ctx->memory->object.handle,
       .limit = bytes - 1,
   };
   rc = rm_object_alloc(dev, nullptr, NV01_CONTEXT_DMA_FROM_MEMORY, &params, 0, &ctx->dma);
   if (rc) {
      goto err_gpu;
   }
   *out = ctx;
   return 0;

err_gpu:
   rm_memory_gpu_unmap(dev, &ctx->gpu);
err_cpu:
   rm_memory_cpu_unmap(ctx->memory, &ctx->cpu);
err_memory:
   rm_memory_unref(ctx->memory);
err:
   free(ctx);
   return rc;
}

void rm_error_context_destroy(rm_error_context* ctx) {
   if (!ctx) {
      return;
   }
   rm_object_free(&ctx->dma);
   rm_memory_gpu_unmap(ctx->dev, &ctx->gpu);
   rm_memory_cpu_unmap(ctx->memory, &ctx->cpu);
   rm_memory_unref(ctx->memory);
   free(ctx);
}
