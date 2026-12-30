#ifndef COMPAT_RM_CHANNEL_580_H
#define COMPAT_RM_CHANNEL_580_H

#include <stdbool.h>
#include <stddef.h>
#include <alloc/alloc_channel.h>
#include <stdint.h>

/* NVIDIA 580.196.11 alloc_channel.h, before hHandleVASpace was inserted.
 * The R470 A06F capture has the same prefix through engineType. RM infers
 * its own class-specific allocation length. The R470 tail is unknown.
 * Keep the entire output buffer even though we only set fields through engineType. */
struct rm_channel_580 {
    NvHandle hObjectError, hObjectBuffer;
    NvU64 gpFifoOffset;
    NvU32 gpFifoEntries, flags;
    NvHandle hContextShare, hVASpace;
    NvHandle hUserdMemory[NV_MAX_SUBDEVICES];
    NvU64 userdOffset[NV_MAX_SUBDEVICES];
    NvU32 engineType;
    NvU8 remaining[0x170 - 0x84];
};
_Static_assert(sizeof(struct rm_channel_580) == 0x170 &&
               offsetof(struct rm_channel_580, hUserdMemory) == 0x20 &&
               offsetof(struct rm_channel_580, userdOffset) == 0x40 &&
               offsetof(struct rm_channel_580, engineType) == 0x80, "R580 channel ABI");
_Static_assert(sizeof(NV_CHANNEL_ALLOC_PARAMS) == 0x178 &&
               offsetof(NV_CHANNEL_ALLOC_PARAMS, hUserdMemory) == 0x24 &&
               offsetof(NV_CHANNEL_ALLOC_PARAMS, userdOffset) == 0x48 &&
               offsetof(NV_CHANNEL_ALLOC_PARAMS, engineType) == 0x88, "current channel ABI");

/* Tag 610.43.02 introduced hHandleVASpace. Keep unexamined branches
 * inventory-only even when the FIFO and decoder classes match. */
enum rm_channel_abi { RM_CHANNEL_UNKNOWN, RM_CHANNEL_470, RM_CHANNEL_580, RM_CHANNEL_610 };

static inline enum rm_channel_abi rm_channel_abi_for_branch(uint32_t branch)
{
    switch (branch) {
    case 470: return RM_CHANNEL_470;
    case 580:
    case 590:
    case 595: return RM_CHANNEL_580;
    case 610:
    case 615:
    case 620: return RM_CHANNEL_610;
    default: return RM_CHANNEL_UNKNOWN;
    }
}

/* An explicit size in a captured allocation takes precedence over the
 * loaded module version. Direct submissions use class-inferred sizes. */
static inline bool rm_channel_uses_580(uint32_t branch, size_t declared)
{
    return declared ? declared == sizeof(struct rm_channel_580) :
                      (branch == 470 || rm_channel_abi_for_branch(branch) == RM_CHANNEL_580);
}

union rm_channel_params {
    NV_CHANNEL_ALLOC_PARAMS current;
    struct rm_channel_580 legacy;
};

/* The class determines the USERD handle, independently of the wire ABI. */
static inline void *rm_channel_init(union rm_channel_params *out, uint32_t branch,
                                    NvHandle error, NvHandle va, NvU64 ring, NvU32 entries,
                                    NvHandle userd, NvU32 engine)
{
    /* Both NVIDIA layouts name these fields identically. Keep typed
     * initializers so the compiler supplies each layout's padding. */
#define CHANNEL_FIELDS { .hObjectError = error, .hObjectBuffer = va, \
                         .gpFifoOffset = ring, .gpFifoEntries = entries, \
                         .hUserdMemory = {userd}, .engineType = engine }
    enum rm_channel_abi abi = rm_channel_abi_for_branch(branch);
    if (abi == RM_CHANNEL_UNKNOWN)
        return nullptr;
    if (abi == RM_CHANNEL_470 || abi == RM_CHANNEL_580) {
        out->legacy = (struct rm_channel_580)CHANNEL_FIELDS;
        return &out->legacy;
    }
    out->current = (NV_CHANNEL_ALLOC_PARAMS)CHANNEL_FIELDS;
    return &out->current;
#undef CHANNEL_FIELDS
}
#endif
