#ifndef NV_DRM_LAYOUT_H
#define NV_DRM_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum nv_surface_usage {
   NV_SURFACE_USAGE_DECODE = 1u << 0,
   NV_SURFACE_USAGE_REFERENCE = 1u << 1,
   NV_SURFACE_USAGE_EXPORT = 1u << 2,
};

typedef struct nv_plane_format {
   uint8_t channels;
   uint8_t bytes_per_channel;
   uint8_t x_divisor;
   uint8_t y_divisor;
} nv_plane_format;

typedef struct nv_format {
   uint32_t fourcc;
   uint8_t bit_depth;
   uint8_t container_bits;
   uint8_t plane_count;
   nv_plane_format planes[4];
} nv_format;

enum nv_image_kind {
   NV_IMAGE_LINEAR,
   NV_IMAGE_BLOCK_LINEAR,
   NV_IMAGE_MSPDEC_FIELDS,
};

typedef struct nv_plane {
   uint32_t object_index;
   uint32_t pitch;
   uint32_t padded_rows;
   uint64_t offset;
} nv_plane;

typedef struct nv_layout {
   uint32_t width;
   uint32_t height;
   uint32_t fourcc;
   uint32_t plane_count;
   uint32_t object_count;
   nv_plane planes[4];

   enum nv_image_kind image_kind;
   uint8_t gob_height; /* log2 GOBs per block (DRM modifier h) */
   uint64_t modifier;
   uint64_t image_size;
   uint64_t allocation_size;
} nv_layout;

typedef struct nv_layout_params {
   uint32_t pitch_alignment;
   uint32_t row_alignment;
   uint32_t plane_alignment;
   uint64_t allocation_alignment;
} nv_layout_params;

#define NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT 0x100u

const nv_format* nv_format_find(uint32_t fourcc);
uint32_t nv_format_bit(uint32_t fourcc);
const nv_format* nv_format_table(size_t* count);
uint32_t nv_fourcc_for_420_depth(uint8_t bit_depth);
uint32_t nv_fourcc_for_422_depth(uint8_t bit_depth);
uint32_t nv_fourcc_for_444_decode_depth(uint8_t bit_depth);
uint32_t nv_fourcc_for_444_surface_depth(uint8_t bit_depth);
bool nv_format_is_420_8_10_12(uint32_t fourcc);
bool nv_format_is_422_8_10_12(uint32_t fourcc);
bool nv_format_is_444_semiplanar(uint32_t fourcc);
bool nv_format_is_444_planar(uint32_t fourcc);
bool nv_format_is_yuv_semiplanar(uint32_t fourcc);

static inline bool nv_layout_covers(const nv_layout* layout, uint32_t width, uint32_t height) {
   return layout->width >= width && layout->height >= height;
}

/* Physical plane geometry only. Check logical coverage and tiling separately. */
bool nv_layout_same_geometry(const nv_layout* a, const nv_layout* b);
bool nv_layout_valid(const nv_layout* layout);
/* Decode an uncompressed NVIDIA block-linear modifier. Returns the DRM
 * modifier's log2 GOB-height nibble in *gob_height (0..5). */
bool nv_nvidia_block_modifier_h(uint64_t modifier, uint8_t* gob_height);
const nv_layout_params* nv_layout_default_params(void);
int32_t nv_layout_build(const nv_layout_params* params, uint32_t width, uint32_t height, uint32_t fourcc, nv_layout* out);
/* Derive tiling metadata from a DRM modifier. Linear keeps pitch geometry;
 * block-linear sets image_kind/gob_height for supported semiplanar formats. */
int32_t nv_layout_apply_modifier(nv_layout* layout, uint64_t modifier);

#endif
