#ifndef NV_PICTURE_H
#define NV_PICTURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "video/surface.h"

typedef struct nv_bitstream {
   uint8_t* data;
   size_t size, capacity;
   uint32_t* offsets;
   size_t count, offset_capacity;
   bool fragment_open;
} nv_bitstream;

typedef struct nv_dimensions {
   uint32_t width, height;
} nv_dimensions;

/* Caller holds the surface lock. */
static inline nv_dimensions nv_surface_coded(const nv_surface* surface) {
   return (nv_dimensions){surface->coded_width, surface->coded_height};
}

enum { NV_MAX_REFERENCES = 16 };

/* Submission order, independent of which field is displayed first. */
enum nv_picture_part { NV_FRAME, NV_FIRST_FIELD, NV_SECOND_FIELD };

typedef struct nv_picture {
   enum nv_picture_part part;
   nv_dimensions coded;
   nv_surface* target;
   nv_surface* display_target; /* optional, separately pinned client output */
   nv_surface* refs[NV_MAX_REFERENCES];
   nv_bitstream stream;
} nv_picture;

static inline bool nv_picture_has_references(const nv_picture* pic) {
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      if (pic->refs[i]) {
         return true;
      }
   }
   return false;
}

#endif
