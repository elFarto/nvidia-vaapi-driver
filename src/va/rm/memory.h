#ifndef NV_RM_MEMORY_H
#define NV_RM_MEMORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <nvmisc.h>
#include <nvos.h>

#include "device.h"

enum rm_memory_kind {
   RM_MEMORY_KIND_SYSTEM,
   RM_MEMORY_KIND_SHARED,
   RM_MEMORY_KIND_LOCAL,
};

/* Allocation hints, translated to class-specific RM fields by memory.c. */
enum rm_memory_flags {
   RM_MEMORY_NONCONTIGUOUS = 1u << 0,
   RM_MEMORY_CONTIGUOUS = 1u << 1,
   RM_MEMORY_CACHED = 1u << 2,
   RM_MEMORY_WRITE_COMBINE = 1u << 3,
   RM_MEMORY_WRITE_BACK = 1u << 4,
   RM_MEMORY_IMAGE = 1u << 5,
   RM_MEMORY_BLOCK_LINEAR = 1u << 6,
   RM_MEMORY_PERSISTENT = 1u << 7,
   RM_MEMORY_MAP_REQUIRED = 1u << 8,
   RM_MEMORY_IGNORE_BANK = 1u << 9,
};

/* NVOS46 map flags used directly by callers. */
#define RM_GPU_MAP_4KB DRF_DEF(OS46, _FLAGS, _PAGE_SIZE, _4KB)
#define RM_GPU_MAP_COHERENT DRF_DEF(OS46, _FLAGS, _CACHE_SNOOP, _ENABLE)
#define RM_GPU_MAP_DEFER_TLB DRF_DEF(OS46, _FLAGS, _DEFER_TLB_INVALIDATION, _TRUE)

typedef struct rm_cpu_mapping {
   void* ptr;
   void* base;
   size_t maplen;
} rm_cpu_mapping;

typedef struct rm_memory {
   rm_device* dev;
   rm_object object;
   /* Semantic placement. On unified-memory devices LOCAL is backed by the
    * NV01_MEMORY_SYSTEM class while retaining local decode/export policy. */
   enum rm_memory_kind kind;
   bool system_backed; /* Allocated from or imported as NV01_MEMORY_SYSTEM. */
   void* shared;
   uint64_t size;
   uint32_t refs;
} rm_memory;

typedef struct rm_region {
   rm_memory* memory;
   uint64_t offset;
   uint64_t size;
} rm_region;

typedef struct rm_va_space rm_va_space;
typedef struct rm_gpu_mapping rm_gpu_mapping;

typedef struct rm_gpu_mapping {
   rm_region region;
   rm_va_space* space;
   uint64_t va;
   uint32_t flags;
   bool tlb_pending;

   NvHandle h_dma;
   rm_gpu_mapping* next;
   rm_gpu_mapping* prev;
} rm_gpu_mapping;

typedef struct rm_va_space {
   rm_device* dev;
   rm_object object;
   rm_gpu_mapping* mappings;
   bool tlb_needs_flush;
} rm_va_space;

typedef struct rm_va_range {
   rm_device* dev;
   rm_object object;
   bool owns_object;
} rm_va_range;

typedef struct rm_error_context {
   rm_device* dev;
   rm_memory* memory;
   rm_cpu_mapping cpu;
   rm_gpu_mapping gpu;
   rm_object dma;
   uint64_t va;
} rm_error_context;

int32_t rm_va_space_create(rm_device* dev, rm_va_space** out);
void rm_va_space_destroy(rm_va_space* space);
int32_t rm_va_range_alloc(rm_device* dev, rm_va_range* range, uint64_t size, uint64_t alignment, uint32_t owner, bool virtual_object);
void rm_va_range_free(rm_va_range* range);

int32_t rm_error_context_create(rm_device* dev, rm_error_context** out);
void rm_error_context_destroy(rm_error_context* ctx);

int32_t rm_memory_alloc(rm_device* dev, enum rm_memory_kind kind, uint64_t size, uint64_t alignment, uint32_t flags, rm_memory** out);
/* Wrap an RM memory handle imported from an external DMA-BUF. The caller
 * owns the handle; the returned wrapper frees it under the given parent. */
int32_t rm_memory_wrap_imported(rm_device* dev, enum rm_memory_kind kind, uint64_t size, NvHandle parent, NvHandle handle, rm_memory** out);
int32_t rm_memory_cpu_map(rm_memory* mem, uint64_t offset, uint64_t size, rm_cpu_mapping* out);
void rm_memory_cpu_unmap(rm_memory* mem, rm_cpu_mapping* map);
int32_t rm_memory_gpu_map(rm_device* dev, rm_region region, uint32_t flags, rm_gpu_mapping* out);
int32_t rm_memory_gpu_map_range(rm_device* dev, rm_va_range* range, uint64_t range_offset, rm_region region, uint32_t flags, rm_gpu_mapping* out);
void rm_memory_gpu_unmap(rm_device* dev, rm_gpu_mapping* map);
void rm_memory_gpu_move(rm_device* dev, rm_gpu_mapping* dst, rm_gpu_mapping* src);
int32_t rm_memory_ref(rm_memory* mem);
void rm_memory_unref(rm_memory* mem);
int32_t rm_memory_export_fd(rm_memory* mem, int32_t* fd_out);

int32_t rm_tlb_invalidate(rm_device* dev);
int32_t rm_tlb_invalidate_if_pending(rm_device* dev);

#endif
