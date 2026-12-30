#ifndef TRACE_RM_LAYOUT_H
#define TRACE_RM_LAYOUT_H
#include <stddef.h>
#include <stdint.h>

/* Byte offsets in the ioctl envelope. Zero denotes an absent field.
 * Before R525, status precedes four bytes of unused alignment padding.
 * R525 added paramsSize to NVOS21 and flags to NVOS64. */
struct alloc_layout {
    uint32_t status, params_size, flags, rights;
};

static inline struct alloc_layout alloc_layout(size_t size, uint32_t branch)
{
    int32_t legacy = branch && branch < 525;
    switch (size) {
    case 32: return (struct alloc_layout){ legacy ? 24 : 28, legacy ? 0 : 24, 0, 0 };
    case 40: return (struct alloc_layout){ legacy ? 32 : 36, 0, legacy ? 0 : 32, 24 };
    case 48: return (struct alloc_layout){ 40, 32, 36, 24 };
    default: return (struct alloc_layout){0};
    }
}

/* NVOS46 returns a 64-bit DMA offset immediately before status. */
static inline uint32_t dma_map_va(size_t size)
{
    return size == 56 ? 40 : size >= 60 ? 48 : 0;
}

static inline uint32_t dma_unmap_status(size_t size)
{
    return size == 40 ? 32 : size >= 44 ? 40 : 0;
}
#endif
