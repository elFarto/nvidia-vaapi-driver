#include <stdint.h>
#include "bitreader.h"

void nv_bitreader_init(nv_bitreader* reader, const uint8_t* data, size_t bytes) {
   if (!reader) {
      return;
   }
   *reader = (nv_bitreader){.data = data};
   if ((!data && bytes) || bytes > SIZE_MAX / 8) {
      reader->failed = true;
      return;
   }
   reader->bits = bytes * 8;
}

size_t nv_bitreader_remaining(const nv_bitreader* reader) {
   if (!reader || reader->pos >= reader->bits) {
      return 0;
   }
   return reader->bits - reader->pos;
}

uint32_t nv_bitreader_peek(const nv_bitreader* reader, uint32_t count) {
   if (!reader || count > 32) {
      return 0;
   }
   uint32_t value = 0;
   for (uint32_t i = 0; i < count; ++i) {
      size_t pos = reader->pos + i;
      value <<= 1;
      if (pos < reader->bits) {
         value |= (reader->data[pos >> 3] >> (7 - (pos & 7))) & 1u;
      }
   }
   return value;
}

uint32_t nv_bitreader_read(nv_bitreader* reader, uint32_t count) {
   if (!reader || count > 32 || reader->failed || count > nv_bitreader_remaining(reader)) {
      if (reader) {
         reader->failed = true;
      }
      return 0;
   }
   uint32_t value = nv_bitreader_peek(reader, count);
   reader->pos += count;
   return value;
}

bool nv_bitreader_skip(nv_bitreader* reader, size_t count) {
   if (!reader || reader->failed || count > nv_bitreader_remaining(reader)) {
      if (reader) {
         reader->failed = true;
      }
      return false;
   }
   reader->pos += count;
   return true;
}

void nv_bitreader_align(nv_bitreader* reader) {
   if (!reader || reader->failed) {
      return;
   }
   uint32_t remainder = (uint32_t)(reader->pos & 7);
   if (remainder) {
      (void)nv_bitreader_skip(reader, 8 - remainder);
   }
}
