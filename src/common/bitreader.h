#ifndef NV_COMMON_BITREADER_H
#define NV_COMMON_BITREADER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bounds-checked MSB-first fixed-width bit reader. */
typedef struct nv_bitreader {
   const uint8_t* data;
   size_t bits;
   size_t pos;
   bool failed;
} nv_bitreader;

void nv_bitreader_init(nv_bitreader* reader, const uint8_t* data, size_t bytes);
uint32_t nv_bitreader_peek(const nv_bitreader* reader, uint32_t count);
uint32_t nv_bitreader_read(nv_bitreader* reader, uint32_t count);
bool nv_bitreader_skip(nv_bitreader* reader, size_t count);
void nv_bitreader_align(nv_bitreader* reader);
size_t nv_bitreader_remaining(const nv_bitreader* reader);

#endif
