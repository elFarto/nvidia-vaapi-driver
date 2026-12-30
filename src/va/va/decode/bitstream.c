#include "bitstream.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static VAStatus append(nv_bitstream* stream, const uint8_t* data, size_t size) {
   if (size > UINT32_MAX - stream->size) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   size_t required = stream->size + size;
   if (required > stream->capacity) {
      size_t capacity = stream->capacity ? stream->capacity : 4096;
      while (capacity < required && capacity <= UINT32_MAX / 2) {
         capacity *= 2;
      }
      if (capacity < required) {
         capacity = required;
      }
      uint8_t* bytes = realloc(stream->data, capacity);
      if (!bytes) {
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
      stream->data = bytes;
      stream->capacity = capacity;
   }
   if (size) {
      memcpy(stream->data + stream->size, data, size);
      stream->size = required;
   }
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_bitstream_slice(nv_bitstream* stream, const uint8_t* data, size_t size, uint32_t flag) {
   bool start = flag == VA_SLICE_DATA_FLAG_ALL || flag == VA_SLICE_DATA_FLAG_BEGIN;
   bool continuation = flag == VA_SLICE_DATA_FLAG_MIDDLE || flag == VA_SLICE_DATA_FLAG_END;
   if (!size || (stream->fragment_open ? !continuation : !start)) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }

   /* Reserve a terminal offset in addition to the logical slice starts. */
   if (start && stream->count + 1 >= stream->offset_capacity) {
      if (stream->offset_capacity > SIZE_MAX / sizeof(uint32_t) / 2) {
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
      size_t capacity = stream->offset_capacity ? 2 * stream->offset_capacity : 32;
      uint32_t* offsets = realloc(stream->offsets, capacity * sizeof *offsets);
      if (!offsets) {
         return VA_STATUS_ERROR_ALLOCATION_FAILED;
      }
      stream->offsets = offsets;
      stream->offset_capacity = capacity;
   }

   uint32_t offset = stream->size;
   VAStatus status = append(stream, data, size);
   if (status != VA_STATUS_SUCCESS) {
      return status;
   }
   if (start) {
      stream->offsets[stream->count++] = offset;
   }
   stream->fragment_open = flag == VA_SLICE_DATA_FLAG_BEGIN || flag == VA_SLICE_DATA_FLAG_MIDDLE;
   return VA_STATUS_SUCCESS;
}

VAStatus nv_va_bitstream_finish(nv_bitstream* stream, const uint8_t* trailer, size_t size) {
   if (!stream->count || stream->fragment_open) {
      return VA_STATUS_ERROR_INVALID_PARAMETER;
   }
   stream->offsets[stream->count] = stream->size;
   return append(stream, trailer, size);
}

void nv_va_raster_order(uint8_t dst[64], const uint8_t src[64]) {
   static const uint8_t zigzag[64] = {
       0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,  7,  14, 21, 28,
       35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
   };
   for (uint32_t i = 0; i < 64; ++i) {
      dst[zigzag[i]] = src[i];
   }
}
