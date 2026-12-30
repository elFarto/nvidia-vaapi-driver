#ifndef NV_MSVLD_STREAM_H
#define NV_MSVLD_STREAM_H

#include <stdint.h>

/* MSVLD method 0x704. Offsets are relative to the stream base at 0x708.
 * The R470 trace uses slot 1 for slices and slot 3 for a separate trailer
 * at +4 MiB. Our trailer follows the slices, so slot 1 covers both. */
typedef struct msvld_stream {
    uint32_t length[4];
    uint32_t offset[4];
} msvld_stream;

_Static_assert(sizeof(msvld_stream) == 32, "MSVLD stream parameters");

static inline msvld_stream msvld_contiguous_stream(uint32_t bytes)
{
    return (msvld_stream){ .length[1] = bytes };
}

#endif
