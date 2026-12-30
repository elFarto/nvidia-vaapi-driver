#include "layout.h"

#include "fourcc.h"
#include "drm/fourcc.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#define NV_PLANE(ch, bpc, xd, yd) {.channels = (ch), .bytes_per_channel = (bpc), .x_divisor = (xd), .y_divisor = (yd)}

static const nv_format formats[] = {
    {
        .fourcc = DRM_FORMAT_NV12,
        .bit_depth = 8,
        .container_bits = 8,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 2, 2)},
    },
    {
        .fourcc = DRM_FORMAT_NV21,
        .bit_depth = 8,
        .container_bits = 8,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 2, 2)},
    },
    {
        .fourcc = DRM_FORMAT_NV16,
        .bit_depth = 8,
        .container_bits = 8,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 2, 1)},
    },
    {
        .fourcc = DRM_FORMAT_NV61,
        .bit_depth = 8,
        .container_bits = 8,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 2, 1)},
    },
    {
        .fourcc = DRM_FORMAT_P010,
        .bit_depth = 10,
        .container_bits = 16,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 2)},
    },
    {
        .fourcc = DRM_FORMAT_P012,
        .bit_depth = 12,
        .container_bits = 16,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 2)},
    },
    {
        .fourcc = DRM_FORMAT_P016,
        .bit_depth = 16,
        .container_bits = 16,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 2)},
    },
    {
        .fourcc = DRM_FORMAT_P210,
        .bit_depth = 10,
        .container_bits = 16,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 1)},
    },
    {
        .fourcc = DRM_FORMAT_P212,
        .bit_depth = 12,
        .container_bits = 16,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 2, 1)},
    },
    {
        .fourcc = DRM_FORMAT_YUV420,
        .bit_depth = 8,
        .container_bits = 8,
        .plane_count = 3,
        .planes = {NV_PLANE(1, 1, 1, 1), NV_PLANE(1, 1, 2, 2), NV_PLANE(1, 1, 2, 2)},
    },
    {
        .fourcc = DRM_FORMAT_YUV444,
        .bit_depth = 8,
        .container_bits = 8,
        .plane_count = 3,
        .planes = {NV_PLANE(1, 1, 1, 1), NV_PLANE(1, 1, 1, 1), NV_PLANE(1, 1, 1, 1)},
    },
    {
        .fourcc = DRM_FORMAT_S416,
        .bit_depth = 16,
        .container_bits = 16,
        .plane_count = 3,
        .planes = {NV_PLANE(1, 2, 1, 1), NV_PLANE(1, 2, 1, 1), NV_PLANE(1, 2, 1, 1)},
    },
    {
        .fourcc = DRM_FORMAT_NV24,
        .bit_depth = 8,
        .container_bits = 8,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 1, 1, 1), NV_PLANE(2, 1, 1, 1)},
    },
    {
        .fourcc = DRM_FORMAT_P410,
        .bit_depth = 10,
        .container_bits = 16,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 1, 1)},
    },
    {
        .fourcc = DRM_FORMAT_P412,
        .bit_depth = 12,
        .container_bits = 16,
        .plane_count = 2,
        .planes = {NV_PLANE(1, 2, 1, 1), NV_PLANE(2, 2, 1, 1)},
    },
};

const nv_format* nv_format_find(uint32_t fourcc) {
   for (size_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
      if (formats[i].fourcc == fourcc) {
         return &formats[i];
      }
   }
   return nullptr;
}

_Static_assert(sizeof formats / sizeof *formats <= 32, "surface format mask capacity");

uint32_t nv_format_bit(uint32_t fourcc) {
   const nv_format* format = nv_format_find(fourcc);
   return format ? 1u << (format - formats) : 0;
}

const nv_format* nv_format_table(size_t* count) {
   if (count) {
      *count = sizeof formats / sizeof *formats;
   }
   return formats;
}

uint32_t nv_fourcc_for_420_depth(uint8_t bit_depth) {
   switch (bit_depth) {
      case 8:
         return DRM_FORMAT_NV12;
      case 10:
         return DRM_FORMAT_P010;
      case 12:
         return DRM_FORMAT_P012;
      default:
         return 0;
   }
}

uint32_t nv_fourcc_for_422_depth(uint8_t bit_depth) {
   switch (bit_depth) {
      case 8:
         return DRM_FORMAT_NV16;
      case 10:
         return DRM_FORMAT_P210;
      case 12:
         return DRM_FORMAT_P212;
      default:
         return 0;
   }
}

uint32_t nv_fourcc_for_444_decode_depth(uint8_t bit_depth) {
   switch (bit_depth) {
      case 8:
         return DRM_FORMAT_NV24;
      case 10:
         return DRM_FORMAT_P410;
      case 12:
         return DRM_FORMAT_P412;
      default:
         return 0;
   }
}

uint32_t nv_fourcc_for_444_surface_depth(uint8_t bit_depth) {
   switch (bit_depth) {
      case 8:
         return DRM_FORMAT_YUV444;
      case 10:
      case 12:
         return DRM_FORMAT_S416;
      default:
         return 0;
   }
}

bool nv_format_is_420_8_10_12(uint32_t fourcc) {
   return fourcc == DRM_FORMAT_NV12 || fourcc == DRM_FORMAT_P010 || fourcc == DRM_FORMAT_P012;
}

bool nv_format_is_422_8_10_12(uint32_t fourcc) {
   return fourcc == DRM_FORMAT_NV16 || fourcc == DRM_FORMAT_P210 || fourcc == DRM_FORMAT_P212;
}

bool nv_format_is_444_semiplanar(uint32_t fourcc) {
   return fourcc == DRM_FORMAT_NV24 || fourcc == DRM_FORMAT_P410 || fourcc == DRM_FORMAT_P412;
}

bool nv_format_is_444_planar(uint32_t fourcc) {
   return fourcc == DRM_FORMAT_YUV444 || fourcc == DRM_FORMAT_S416;
}

bool nv_format_is_yuv_semiplanar(uint32_t fourcc) {
   return nv_format_is_420_8_10_12(fourcc) || nv_format_is_422_8_10_12(fourcc) || nv_format_is_444_semiplanar(fourcc);
}

static bool add_overflow(uint64_t a, uint64_t b, uint64_t* out) {
   if (a > UINT64_MAX - b) {
      return true;
   }
   *out = a + b;
   return false;
}

static bool mul_overflow(uint64_t a, uint64_t b, uint64_t* out) {
   if (a && b > UINT64_MAX / a) {
      return true;
   }
   *out = a * b;
   return false;
}

static bool align_up(uint64_t value, uint64_t alignment, uint64_t* out) {
   if (!alignment) {
      alignment = 1;
   }
   uint64_t remainder = value % alignment;
   if (!remainder) {
      *out = value;
      return false;
   }
   return add_overflow(value, alignment - remainder, out);
}

static uint32_t ceil_div(uint32_t value, uint32_t divisor) {
   if (!divisor) {
      return value;
   }
   return (uint32_t)(((uint64_t)value + divisor - 1) / divisor);
}

const nv_layout_params* nv_layout_default_params(void) {
   static const nv_layout_params defaults = {
       .pitch_alignment = 256,
       .row_alignment = 1,
       .plane_alignment = 256,
       .allocation_alignment = NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT,
   };
   return &defaults;
}

int32_t nv_layout_build(const nv_layout_params* params, uint32_t width, uint32_t height, uint32_t fourcc, nv_layout* out) {
   if (!params || !out || !width || !height) {
      return -EINVAL;
   }
   const nv_format* format = nv_format_find(fourcc);
   if (!format) {
      return -ENOTSUP;
   }

   nv_layout layout = {0};
   layout.width = width;
   layout.height = height;
   layout.fourcc = fourcc;
   layout.plane_count = format->plane_count;
   layout.object_count = 1;
   layout.image_kind = NV_IMAGE_LINEAR;
   layout.gob_height = 0;

   uint64_t pitch_align = params->pitch_alignment ? params->pitch_alignment : 1;
   uint64_t row_align = params->row_alignment ? params->row_alignment : 1;
   uint64_t plane_align = params->plane_alignment ? params->plane_alignment : 1;

   uint64_t offset = 0;
   uint64_t image_end = 0;
   for (uint32_t i = 0; i < format->plane_count; ++i) {
      const nv_plane_format* pf = &format->planes[i];
      uint64_t tw = ceil_div(width, pf->x_divisor);
      uint64_t th = ceil_div(height, pf->y_divisor);
      uint64_t row_bytes;
      if (mul_overflow(tw, pf->channels, &row_bytes) || mul_overflow(row_bytes, pf->bytes_per_channel, &row_bytes)) {
         return -EOVERFLOW;
      }
      uint64_t pitch;
      if (align_up(row_bytes, pitch_align, &pitch) || pitch > UINT32_MAX) {
         return -EOVERFLOW;
      }
      uint64_t rows;
      if (align_up(th, row_align, &rows) || rows > UINT32_MAX) {
         return -EOVERFLOW;
      }
      uint64_t plane_offset;
      if (align_up(offset, plane_align, &plane_offset)) {
         return -EOVERFLOW;
      }
      uint64_t plane_size, plane_end;
      if (mul_overflow(pitch, rows, &plane_size) || add_overflow(plane_offset, plane_size, &plane_end)) {
         return -EOVERFLOW;
      }
      layout.planes[i].object_index = 0;
      layout.planes[i].pitch = (uint32_t)pitch;
      layout.planes[i].padded_rows = (uint32_t)rows;
      layout.planes[i].offset = plane_offset;
      offset = plane_end;
      if (plane_end > image_end) {
         image_end = plane_end;
      }
   }
   layout.image_size = image_end;

   uint64_t allocation_align = params->allocation_alignment ? params->allocation_alignment : 1;
   if (align_up(image_end, allocation_align, &layout.allocation_size)) {
      return -EOVERFLOW;
   }
   *out = layout;
   return 0;
}

bool nv_layout_valid(const nv_layout* layout) {
   return layout && layout->width && layout->height && layout->object_count == 1 && layout->plane_count && layout->plane_count <= 4 && layout->image_size &&
          layout->image_size <= layout->allocation_size && (uint32_t)layout->image_kind <= (uint32_t)NV_IMAGE_MSPDEC_FIELDS && layout->gob_height <= 5;
}

bool nv_nvidia_block_modifier_h(uint64_t modifier, uint8_t* gob_height) {
   if (!gob_height || !fourcc_mod_is_vendor(modifier, NVIDIA)) {
      return false;
   }
   /* Uncompressed NVIDIA block-linear layout: bits 4..5 encode the format
    * marker, 12..19 the page kind, 20..21 the page-kind generation,
    * 22 and 25..27 the sector layout and 0..3 log2 GOBs per block. */
   const uint64_t fixed = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 0, 0, 0, 0);
   const uint64_t variable = (0xffULL << 12) | (0x3ULL << 20) | (0x1ULL << 22) | (0x6ULL << 25) | 0xfULL;
   if ((modifier & ~variable) != fixed) {
      return false;
   }
   uint32_t h = (uint32_t)(modifier & 0xf);
   if (h > 5) {
      return false;
   }
   *gob_height = (uint8_t)h;
   return true;
}

int32_t nv_layout_apply_modifier(nv_layout* layout, uint64_t modifier) {
   if (!layout) {
      return -EINVAL;
   }
   if (modifier == DRM_FORMAT_MOD_LINEAR) {
      layout->image_kind = NV_IMAGE_LINEAR;
      layout->gob_height = 0;
      layout->modifier = modifier;
      return 0;
   }
   uint8_t h = 0;
   if (!nv_nvidia_block_modifier_h(modifier, &h) || !h || !nv_format_is_yuv_semiplanar(layout->fourcc)) {
      return -ENOTSUP;
   }
   layout->image_kind = NV_IMAGE_BLOCK_LINEAR;
   layout->gob_height = h;
   layout->modifier = modifier;
   return 0;
}

/* Compare plane geometry independently of tiling for detile copies. */
bool nv_layout_same_geometry(const nv_layout* a, const nv_layout* b) {
   if (a->fourcc != b->fourcc || a->object_count != b->object_count || a->plane_count != b->plane_count || a->image_size != b->image_size ||
       a->allocation_size != b->allocation_size) {
      return false;
   }
   for (uint32_t i = 0; i < a->plane_count; ++i) {
      const nv_plane *x = &a->planes[i], *y = &b->planes[i];
      if (x->object_index != y->object_index || x->pitch != y->pitch || x->offset != y->offset || x->padded_rows != y->padded_rows) {
         return false;
      }
   }
   return true;
}
