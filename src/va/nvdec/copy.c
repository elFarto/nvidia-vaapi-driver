#include "copy.h"

#include <class/cl2080.h>
#include <class/clb0b5sw.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clcab5.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include "video/surface.h"

enum { COPY_SUBCHANNEL = 4 };

_Static_assert(NVA0B5_SET_SRC_BLOCK_SIZE == NVC1B5_SET_SRC_BLOCK_SIZE && NVC1B5_SET_SRC_BLOCK_SIZE == NVCAB5_SET_SRC_BLOCK_SIZE, "source block method");
_Static_assert(NVA0B5_SET_DST_BLOCK_SIZE == NVC1B5_SET_DST_BLOCK_SIZE && NVC1B5_SET_DST_BLOCK_SIZE == NVCAB5_SET_DST_BLOCK_SIZE, "destination block method");
_Static_assert(NVA0B5_OFFSET_IN_UPPER == NVC1B5_OFFSET_IN_UPPER && NVC1B5_OFFSET_IN_UPPER == NVCAB5_OFFSET_IN_UPPER, "address method");
_Static_assert(NVA0B5_SET_SEMAPHORE_A == NVC1B5_SET_SEMAPHORE_A && NVC1B5_SET_SEMAPHORE_A == NVCAB5_SET_SEMAPHORE_A, "semaphore method");
_Static_assert(NVA0B5_LAUNCH_DMA == NVC1B5_LAUNCH_DMA && NVC1B5_LAUNCH_DMA == NVCAB5_LAUNCH_DMA, "launch method");
_Static_assert(DRF_DEF(A0B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) == DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) &&
                   DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) == DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS),
               "copy block height");
_Static_assert(DRF_DEF(A0B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8) ==
                       DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8) &&
                   DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8) ==
                       DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8),
               "copy GOB height");
_Static_assert(DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_32) == 0, "CAB5 32bpp block kind");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) ==
                       DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) ==
                       DRF_DEF(CAB5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED),
               "copy transfer type");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) == DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) == DRF_DEF(CAB5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE),
               "copy flush");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE) == DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE) == DRF_DEF(CAB5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE),
               "copy no semaphore");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) ==
                       DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) ==
                       DRF_DEF(CAB5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE),
               "copy release semaphore");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) ==
                       DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) ==
                       DRF_DEF(CAB5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR),
               "copy source layout");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) == DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) == DRF_DEF(CAB5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH),
               "copy destination layout");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE) == DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE) == DRF_DEF(CAB5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE),
               "copy multi-line");
_Static_assert(NVA0B5_OFFSET_OUT_UPPER == NVC1B5_OFFSET_OUT_UPPER && NVC1B5_OFFSET_OUT_UPPER == NVCAB5_OFFSET_OUT_UPPER &&
                   NVA0B5_LINE_LENGTH_IN == NVC1B5_LINE_LENGTH_IN && NVC1B5_LINE_LENGTH_IN == NVCAB5_LINE_LENGTH_IN,
               "copy memset destination methods");
_Static_assert(NVA0B5_SET_REMAP_CONST_B == NVC1B5_SET_REMAP_CONST_B && NVC1B5_SET_REMAP_CONST_B == NVCAB5_SET_REMAP_CONST_B &&
                   NVA0B5_SET_REMAP_COMPONENTS == NVC1B5_SET_REMAP_COMPONENTS && NVC1B5_SET_REMAP_COMPONENTS == NVCAB5_SET_REMAP_COMPONENTS,
               "copy remap methods");
_Static_assert(DRF_DEF(A0B5, _SET_REMAP_COMPONENTS, _DST_X, _CONST_B) == DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_X, _CONST_B) &&
                   DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_X, _CONST_B) == DRF_DEF(CAB5, _SET_REMAP_COMPONENTS, _DST_X, _CONST_B) &&
                   DRF_DEF(A0B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _ONE) ==
                       DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _ONE) &&
                   DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _ONE) ==
                       DRF_DEF(CAB5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _ONE) &&
                   DRF_DEF(A0B5, _SET_REMAP_COMPONENTS, _NUM_DST_COMPONENTS, _ONE) ==
                       DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _NUM_DST_COMPONENTS, _ONE) &&
                   DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _NUM_DST_COMPONENTS, _ONE) ==
                       DRF_DEF(CAB5, _SET_REMAP_COMPONENTS, _NUM_DST_COMPONENTS, _ONE),
               "copy remap fields");
_Static_assert(DRF_DEF(A0B5, _LAUNCH_DMA, _REMAP_ENABLE, _TRUE) == DRF_DEF(C1B5, _LAUNCH_DMA, _REMAP_ENABLE, _TRUE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _REMAP_ENABLE, _TRUE) == DRF_DEF(CAB5, _LAUNCH_DMA, _REMAP_ENABLE, _TRUE) &&
                   DRF_DEF(A0B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _FALSE) ==
                       DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _FALSE) &&
                   DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _FALSE) ==
                       DRF_DEF(CAB5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _FALSE),
               "copy launch fields");

/* Presentation reads block-linear reconstruction with NON_PIPELINED launches.
 * Older drivers without a caps query retain the supported class defaults. */
bool nv_copy_can_present(const rm_profile* profile, bool system_memory) {
   return profile && nv_copy_class_supported(profile->copy_class) &&
          (!profile->copy_caps_known || (profile->copy_nonpipelined_bl && (!system_memory || profile->copy_sysmem)));
}

bool nv_copy_supports_semiplanar(const rm_profile* profile, const nv_surface_alloc* dst) {
   if (!dst || !nv_copy_can_present(profile, dst->placement.kind != RM_MEMORY_KIND_LOCAL) || !nv_format_is_yuv_semiplanar(dst->layout.fourcc) ||
       (dst->placement.kind != RM_MEMORY_KIND_LOCAL && dst->placement.kind != RM_MEMORY_KIND_SYSTEM && dst->placement.kind != RM_MEMORY_KIND_SHARED)) {
      return false;
   }
   if (dst->layout.image_kind == NV_IMAGE_BLOCK_LINEAR) {
      if (dst->placement.kind == RM_MEMORY_KIND_SYSTEM) {
         return true;
      }
      return dst->placement.kind == RM_MEMORY_KIND_LOCAL && (dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR);
   }
   return dst->layout.image_kind == NV_IMAGE_LINEAR && !(dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR) && dst->layout.modifier == DRM_FORMAT_MOD_LINEAR;
}

bool nv_copy_supports_nv12(const rm_profile* profile, const nv_surface_alloc* dst) {
   return dst && dst->layout.fourcc == DRM_FORMAT_NV12 && nv_copy_supports_semiplanar(profile, dst);
}

bool nv_copy_supports_444_planar(const rm_profile* profile, const nv_surface_alloc* dst) {
   if (!dst || !nv_copy_can_present(profile, dst->placement.kind != RM_MEMORY_KIND_LOCAL) || !nv_format_is_444_planar(dst->layout.fourcc)) {
      return false;
   }
   if (dst->layout.image_kind != NV_IMAGE_LINEAR || (dst->placement.memory_flags & RM_MEMORY_BLOCK_LINEAR) ||
       dst->layout.modifier != DRM_FORMAT_MOD_LINEAR) {
      return false;
   }
   return dst->placement.kind == RM_MEMORY_KIND_LOCAL || dst->placement.kind == RM_MEMORY_KIND_SYSTEM || dst->placement.kind == RM_MEMORY_KIND_SHARED;
}

static uint32_t ceil_div(uint32_t value, uint32_t divisor) {
   return (uint32_t)(((uint64_t)value + divisor - 1) / divisor);
}

static int32_t write_method(nv_cmd_writer* writer, uint32_t method, uint32_t value) {
   return channel_write_packet(writer, COPY_SUBCHANNEL, method, &value, 1);
}

static int32_t write_values(nv_cmd_writer* writer, uint32_t method, const uint32_t* values, uint32_t count) {
   return channel_write_packet(writer, COPY_SUBCHANNEL, method, values, count);
}

static uint32_t block_bpp_kind(const rm_profile* profile, uint32_t plane_bpp) {
   if (profile->copy_class != BLACKWELL_DMA_COPY_B) {
      return 0;
   }
   uint32_t kind;
   switch (plane_bpp) {
      case 1:
         kind = DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_8);
         break;
      case 2:
         kind = DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_16);
         break;
      case 3:
         kind = DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_24);
         break;
      case 4:
         kind = DRF_DEF(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, _BL_32);
         break;
      default:
         return UINT32_MAX;
   }
   return kind;
}

static bool has_separate_origin(const rm_profile* profile) {
   /* Only Kepler among the supported classes packs X and Y into one word. */
   return profile->copy_class != KEPLER_DMA_COPY_A;
}

static int32_t write_block(const rm_profile* profile, nv_cmd_writer* writer, bool destination, const nv_layout* layout, uint32_t plane_width,
                           uint32_t plane_height, uint32_t origin_x, uint32_t origin_y, uint32_t plane_bpp) {
   uint32_t kind = block_bpp_kind(profile, plane_bpp);
   if (kind == UINT32_MAX) {
      return -ENOTSUP;
   }
   uint32_t block = DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _WIDTH, _ONE_GOB) |
                    DRF_NUM(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, layout->gob_height) |
                    DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8);
   if (profile->copy_class == BLACKWELL_DMA_COPY_B) {
      block |= kind;
   }
   uint32_t method = destination ? NVC1B5_SET_DST_BLOCK_SIZE : NVC1B5_SET_SRC_BLOCK_SIZE;
   uint32_t origin_x_method = destination ? NVC1B5_DST_ORIGIN_X : NVC1B5_SRC_ORIGIN_X;

   /* Block-linear surface setup: block width uses the row stride in bytes,
    * or the pixel width when component remapping makes each component one
    * block. LINE_LENGTH_IN/LINE_COUNT describe the copied rectangle. */
   if (has_separate_origin(profile)) {
      const uint32_t block_words[] = {block, plane_width, plane_height, 1, 0};
      int32_t rc = write_values(writer, method, block_words, 5);
      if (!rc) {
         const uint32_t origins[] = {origin_x, origin_y};
         rc = write_values(writer, origin_x_method, origins, 2);
      }
      return rc;
   }
   if (origin_x > UINT16_MAX || origin_y > UINT16_MAX) {
      return -EOVERFLOW;
   }
   const uint32_t block_words[] = {
       block,
       plane_width,
       plane_height,
       1,
       0,
       (origin_x & 0xffffu) | ((origin_y & 0xffffu) << 16),
   };
   return write_values(writer, method, block_words, 6);
}

static int32_t copy_plane_ex(const rm_profile* profile, nv_cmd_writer* writer, const nv_image_view* src, const nv_plane* src_plane,
                             const nv_plane_format* src_pf, const nv_image_view* dst, const nv_plane* dst_plane, const nv_plane_format* dst_pf,
                             int32_t remap_component, nv_rect rect, uint64_t done, uint32_t value, bool release) {
   if (!src_plane->pitch || !dst_plane->pitch || (rect.x % src_pf->x_divisor) || (rect.y % src_pf->y_divisor)) {
      return -EINVAL;
   }
   uint32_t src_bpp = (uint32_t)src_pf->channels * src_pf->bytes_per_channel;
   uint32_t dst_bpp = (uint32_t)dst_pf->channels * dst_pf->bytes_per_channel;
   if (!src_bpp || src_bpp > 4 || !dst_bpp || dst_bpp > 4) {
      return -ENOTSUP;
   }
   bool remap = remap_component >= 0;
   uint32_t row_bytes, line_length, rows, sx, sy;
   if (remap) {
      if (src_pf->channels != 2 || dst_pf->channels != 1 || src_pf->bytes_per_channel != dst_pf->bytes_per_channel ||
          src_pf->x_divisor != 1 || src_pf->y_divisor != 1 || dst_pf->x_divisor != 1 || dst_pf->y_divisor != 1 || remap_component > 1 ||
          src_pf->bytes_per_channel > 2) {
         return -ENOTSUP;
      }
      if (rect.x || rect.y) {
         return -EINVAL;
      }
      sx = 0;
      sy = 0;
      rows = rect.height;
      /* With component remapping enabled, LINE_LENGTH_IN counts blocks
       * (one component per block) and both pitches stay in bytes. */
      line_length = rect.width;
      row_bytes = rect.width * src_bpp;
      if (!line_length || !rows || row_bytes > src_plane->pitch || rows > src_plane->padded_rows || rect.width * dst_bpp > dst_plane->pitch ||
          rows > dst_plane->padded_rows) {
         return -EINVAL;
      }
   } else {
      if (src_pf->x_divisor != dst_pf->x_divisor || src_pf->y_divisor != dst_pf->y_divisor || src_pf->channels != dst_pf->channels ||
          src_pf->bytes_per_channel != dst_pf->bytes_per_channel) {
         return -EINVAL;
      }
      row_bytes = ceil_div(rect.width, src_pf->x_divisor) * src_bpp;
      line_length = row_bytes;
      rows = ceil_div(rect.height, src_pf->y_divisor);
      sx = rect.x / src_pf->x_divisor;
      sy = rect.y / src_pf->y_divisor;
      if (!row_bytes || !rows || row_bytes > src_plane->pitch || row_bytes > dst_plane->pitch || sy + rows > src_plane->padded_rows ||
          rows > dst_plane->padded_rows) {
         return -EINVAL;
      }
   }
   if (src_plane->offset > src->size || dst_plane->offset > dst->size ||
       (uint64_t)src_plane->padded_rows * src_plane->pitch > src->size - src_plane->offset ||
       (uint64_t)dst_plane->padded_rows * dst_plane->pitch > dst->size - dst_plane->offset) {
      return -EOVERFLOW;
   }

   bool src_block = src->layout->image_kind == NV_IMAGE_BLOCK_LINEAR;
   bool dst_block = dst->layout->image_kind == NV_IMAGE_BLOCK_LINEAR;
   if (remap && dst_block) {
      return -ENOTSUP;
   }
   uint64_t src_addr = src->va + src_plane->offset;
   uint64_t dst_addr = dst->va + dst_plane->offset;
   uint32_t origin_x = sx * src_bpp;
   uint32_t origin_y = sy;
   if (!src_block) {
      src_addr += (uint64_t)sy * src_plane->pitch + (uint64_t)origin_x;
      origin_x = 0;
      origin_y = 0;
   }
   /* The destination rectangle is always anchored at (0,0). */
   if ((src_addr >> 40) || (dst_addr >> 40)) {
      return -EOVERFLOW;
   }
   if (release && (done & 3)) {
      return -EINVAL;
   }

   int32_t rc = 0;
   if (remap) {
      uint32_t dst_x = remap_component == 0 ? DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_X, _SRC_X)
                                            : DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_X, _SRC_Y);
      uint32_t component = src_pf->bytes_per_channel == 1 ? DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _ONE)
                                                          : DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _TWO);
      uint32_t remap_word = dst_x | DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_Y, _NO_WRITE) |
                            DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_Z, _NO_WRITE) |
                            DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_W, _NO_WRITE) | component |
                            DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _NUM_SRC_COMPONENTS, _TWO) |
                            DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _NUM_DST_COMPONENTS, _ONE);
      rc = write_method(writer, NVC1B5_SET_REMAP_COMPONENTS, remap_word);
      if (rc) {
         return rc;
      }
   }
   /* SET_SRC/DST_WIDTH/HEIGHT describe the block-linear surface extent;
    * LINE_LENGTH_IN/LINE_COUNT below describe the actual copied rectangle. */
   if (src_block) {
      uint32_t block_width = remap ? rect.width : src_plane->pitch;
      rc = write_block(profile, writer, false, src->layout, block_width, src_plane->padded_rows, origin_x, origin_y, src_bpp);
   }
   if (!rc && dst_block) {
      uint32_t block_width = remap ? rect.width : dst_plane->pitch;
      rc = write_block(profile, writer, true, dst->layout, block_width, dst_plane->padded_rows, 0, 0, dst_bpp);
   }
   if (rc) {
      return rc;
   }

   /* PITCH_IN/PITCH_OUT come from each layout independently; LINE_LENGTH_IN
    * and LINE_COUNT describe the source rectangle being copied. */
   const uint32_t transfer[] = {
       (uint32_t)(src_addr >> 32),
       (uint32_t)src_addr,
       (uint32_t)(dst_addr >> 32),
       (uint32_t)dst_addr,
       src_plane->pitch,
       dst_plane->pitch,
       line_length,
       rows,
   };
   rc = write_values(writer, NVC1B5_OFFSET_IN_UPPER, transfer, sizeof transfer / sizeof *transfer);
   if (rc) {
      return rc;
   }
   if (release) {
      const uint32_t semaphore[] = {(uint32_t)(done >> 32), (uint32_t)done, value};
      rc = write_values(writer, NVC1B5_SET_SEMAPHORE_A, semaphore, sizeof semaphore / sizeof *semaphore);
      if (rc) {
         return rc;
      }
   }
   uint32_t launch = DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) | DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) |
                     (release ? DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE)
                              : DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE)) |
                     DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE);
   if (remap) {
      launch |= DRF_DEF(C1B5, _LAUNCH_DMA, _REMAP_ENABLE, _TRUE);
   }
   launch |= src_block ? DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR)
                       : DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _PITCH);
   launch |= dst_block ? DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _BLOCKLINEAR)
                       : DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH);
   return write_method(writer, NVC1B5_LAUNCH_DMA, launch);
}

int32_t nv_copy_encode_regions(const rm_profile* profile, nv_cmd_writer* writer, const nv_copy_region* regions, uint32_t count, uint64_t done_address,
                               uint32_t done_value, bool release_at_end) {
   if (!profile || !writer || !regions || !count) {
      return -EINVAL;
   }
   if (!nv_copy_class_supported(profile->copy_class)) {
      return -ENOTSUP;
   }
   if (release_at_end && (done_address & 3)) {
      return -EINVAL;
   }
   for (uint32_t i = 0; i < count; ++i) {
      const nv_copy_region* region = &regions[i];
      const nv_image_view* src = region->src;
      const nv_image_view* dst = region->dst;
      if (!src || !dst || !src->layout || !dst->layout) {
         return -EINVAL;
      }
      const nv_layout* src_layout = src->layout;
      const nv_layout* dst_layout = dst->layout;
      if (!nv_layout_valid(src_layout) || !nv_layout_valid(dst_layout) || src_layout->image_kind == NV_IMAGE_MSPDEC_FIELDS ||
          dst_layout->image_kind == NV_IMAGE_MSPDEC_FIELDS) {
         return -EINVAL;
      }
      const nv_format* src_format = nv_format_find(src_layout->fourcc);
      const nv_format* dst_format = nv_format_find(dst_layout->fourcc);
      if (!src_format || !dst_format || src_format->plane_count != src_layout->plane_count || dst_format->plane_count != dst_layout->plane_count) {
         return -ENOTSUP;
      }
      nv_rect rect = region->rect;
      if (!rect.width || !rect.height || (uint64_t)rect.x + rect.width > src_layout->width ||
          (uint64_t)rect.y + rect.height > src_layout->height || !nv_layout_covers(dst_layout, rect.width, rect.height)) {
         return -EINVAL;
      }
      bool last_region = release_at_end && i + 1 == count;
      if (src_layout->fourcc == dst_layout->fourcc) {
         if (src_layout->plane_count != dst_layout->plane_count) {
            return -EINVAL;
         }
         uint32_t all = (1u << src_format->plane_count) - 1;
         uint32_t selected = region->planes ? region->planes : all;
         if (selected & ~all) {
            return -EINVAL;
         }
         uint32_t last = 0;
         for (uint32_t p = 0; p < src_format->plane_count; ++p) {
            if (selected & (1u << p)) {
               last = p;
            }
         }
         for (uint32_t p = 0; p < src_format->plane_count; ++p) {
            if (!(selected & (1u << p))) {
               continue;
            }
            bool release = last_region && p == last;
            int32_t rc = copy_plane_ex(profile, writer, src, &src_layout->planes[p], &src_format->planes[p], dst, &dst_layout->planes[p],
                                   &dst_format->planes[p], -1, rect, done_address, done_value, release);
            if (rc) {
               return rc;
            }
         }
      } else if (!region->planes && src_layout->plane_count == 2 && dst_layout->plane_count == 3 && nv_format_is_444_semiplanar(src_layout->fourcc) &&
                 nv_format_is_444_planar(dst_layout->fourcc) && src_format->planes[0].bytes_per_channel == dst_format->planes[0].bytes_per_channel &&
                 src_format->planes[1].bytes_per_channel == dst_format->planes[1].bytes_per_channel &&
                 src_format->planes[1].bytes_per_channel == src_format->planes[0].bytes_per_channel) {
         /* NVDEC HEVC 4:4:4 reconstructs Y plus interleaved UV; the VA surface
          * is three-planar. Copy Y directly and split U/V with component remap. */
         int32_t rc = copy_plane_ex(profile, writer, src, &src_layout->planes[0], &src_format->planes[0], dst, &dst_layout->planes[0],
                                &dst_format->planes[0], -1, rect, done_address, done_value, false);
         if (!rc) {
            rc = copy_plane_ex(profile, writer, src, &src_layout->planes[1], &src_format->planes[1], dst, &dst_layout->planes[1],
                               &dst_format->planes[1], 0, rect, done_address, done_value, false);
         }
         if (!rc) {
            rc = copy_plane_ex(profile, writer, src, &src_layout->planes[1], &src_format->planes[1], dst, &dst_layout->planes[2],
                               &dst_format->planes[2], 1, rect, done_address, done_value, last_region);
         }
         if (rc) {
            return rc;
         }
      } else {
         return -EINVAL;
      }
   }
   return 0;
}

int32_t nv_copy_encode_memset(const rm_profile* profile, nv_cmd_writer* writer, uint64_t address, uint64_t bytes, uint64_t done_address, uint32_t done_value,
                              bool release) {
   if (!profile || !writer || !bytes) {
      return -EINVAL;
   }
   if (!nv_copy_class_supported(profile->copy_class)) {
      return -ENOTSUP;
   }
   if (release && (done_address & 3)) {
      return -EINVAL;
   }
   if ((address >> 40) || bytes > (1ull << 40) - address) {
      return -EOVERFLOW;
   }
   const uint32_t remap = DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_X, _CONST_B) |
                          DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _ONE) |
                          DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _NUM_DST_COMPONENTS, _ONE);
   int32_t rc = write_method(writer, NVC1B5_SET_REMAP_CONST_B, 0);
   if (!rc) {
      rc = write_method(writer, NVC1B5_SET_REMAP_COMPONENTS, remap);
   }
   for (uint64_t offset = 0; !rc && offset < bytes;) {
      uint32_t chunk = bytes - offset > UINT32_MAX ? UINT32_MAX : (uint32_t)(bytes - offset);
      bool last = offset + chunk == bytes;
      uint64_t destination = address + offset;
      const uint32_t out_words[] = {(uint32_t)(destination >> 32), (uint32_t)destination};
      rc = write_values(writer, NVC1B5_OFFSET_OUT_UPPER, out_words, sizeof out_words / sizeof *out_words);
      if (!rc) {
         rc = write_method(writer, NVC1B5_LINE_LENGTH_IN, chunk);
      }
      if (!rc && release && last) {
         const uint32_t semaphore[] = {(uint32_t)(done_address >> 32), (uint32_t)done_address, done_value};
         rc = write_values(writer, NVC1B5_SET_SEMAPHORE_A, semaphore, sizeof semaphore / sizeof *semaphore);
      }
      if (!rc) {
         uint32_t launch = DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) |
                           DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) |
                           DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _FALSE) |
                           DRF_DEF(C1B5, _LAUNCH_DMA, _REMAP_ENABLE, _TRUE) |
                           DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _PITCH) |
                           DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) |
                           (release && last ? DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE)
                                            : DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, _NONE));
         rc = write_method(writer, NVC1B5_LAUNCH_DMA, launch);
      }
      offset += chunk;
   }
   return rc;
}

int32_t nv_copy_init(nv_copy_context* ctx, rm_device* dev) {
   if (!ctx || !dev) {
      return -EINVAL;
   }
   memset(ctx, 0, sizeof *ctx);
   int32_t rc = pthread_mutex_init(&ctx->lock, nullptr);
   if (rc) {
      return -rc;
   }
   ctx->dev = dev;
   return 0;
}

static int32_t copy_open(nv_copy_context* ctx) {
   const rm_profile* profile = &ctx->dev->profile;
   if (!nv_copy_class_supported(profile->copy_class) || !profile->copy_engine) {
      return -ENOTSUP;
   }
   nv_channel_desc desc = {.engine_type = profile->copy_engine};
   int32_t rc = channel_create(&ctx->channel, ctx->dev, &desc);
   if (rc) {
      return rc;
   }
   if (profile->copy_class == KEPLER_DMA_COPY_A) {
      /* R470 accepts A0B5 with no allocation parameters. */
      rc = channel_set_engine(ctx->channel, COPY_SUBCHANNEL, profile->copy_class, nullptr, 0, nullptr);
   } else {
      NVB0B5_ALLOCATION_PARAMETERS params = {
          .version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1,
          .engineType = desc.engine_type,
      };
      rc = channel_set_engine(ctx->channel, COPY_SUBCHANNEL, profile->copy_class, &params, sizeof params, nullptr);
   }
   if (!rc) {
      rc = rm_semaphore_create(&ctx->timeline, ctx->dev, 1);
   }
   if (rc) {
      if (ctx->channel) {
         channel_destroy(ctx->channel);
         ctx->channel = nullptr;
      }
      if (ctx->timeline) {
         rm_semaphore_destroy(ctx->timeline);
         ctx->timeline = nullptr;
      }
   }
   return rc;
}

void nv_copy_close(nv_copy_context* ctx) {
   if (!ctx) {
      return;
   }
   pthread_mutex_lock(&ctx->lock);
   if (ctx->channel) {
      channel_destroy(ctx->channel);
      ctx->channel = nullptr;
   }
   if (ctx->timeline) {
      rm_semaphore_destroy(ctx->timeline);
      ctx->timeline = nullptr;
   }
   ctx->sequence = 0;
   pthread_mutex_unlock(&ctx->lock);
   pthread_mutex_destroy(&ctx->lock);
   ctx->dev = nullptr;
}

void nv_copy_orphan(nv_copy_context* ctx, nv_channel** channel, rm_semaphore** timeline) {
   if (!ctx) {
      return;
   }
   if (channel) {
      *channel = ctx->channel;
   } else if (ctx->channel) {
      channel_destroy(ctx->channel);
   }
   if (timeline) {
      *timeline = ctx->timeline;
   } else if (ctx->timeline) {
      rm_semaphore_destroy(ctx->timeline);
   }
   ctx->channel = nullptr;
   ctx->timeline = nullptr;
   ctx->dev = nullptr;
   ctx->sequence = 0;
   pthread_mutex_destroy(&ctx->lock);
}

int32_t nv_copy_reserve_fence(nv_copy_context* ctx, nv_fence* fence) {
   if (!ctx || !ctx->dev || !fence) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ctx->lock);
   int32_t rc = 0;
   if (ctx->quarantined) {
      rc = -EIO;
   } else if (!ctx->channel) {
      rc = copy_open(ctx);
   }
   if (!rc && !nv_copy_class_supported(ctx->dev->profile.copy_class)) {
      rc = -ENOTSUP;
   }
   if (!rc) {
      uint32_t next = ctx->sequence + 1;
      if (!next) {
         next = 1;
      }
      rc = nv_fence_assign(fence, ctx->timeline, 0, next);
      if (!rc) {
         ctx->sequence = next;
      }
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

int32_t nv_copy_context_reserve(nv_copy_context* ctx, nv_channel_reservation* reservation) {
   if (!ctx || !ctx->dev || !reservation) {
      return -EINVAL;
   }
   *reservation = (nv_channel_reservation){0};
   pthread_mutex_lock(&ctx->lock);
   int32_t rc = 0;
   if (ctx->quarantined) {
      rc = -EIO;
   } else if (!ctx->channel) {
      rc = copy_open(ctx);
   }
   if (!rc && !nv_copy_class_supported(ctx->dev->profile.copy_class)) {
      rc = -ENOTSUP;
   }
   if (!rc) {
      rc = channel_reserve(ctx->channel, reservation);
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

int32_t nv_copy_context_reserve_wait(nv_copy_context* ctx, nv_channel_reservation* reservation, uint32_t timeout_ms) {
   if (!ctx || !ctx->dev || !reservation) {
      return -EINVAL;
   }
   *reservation = (nv_channel_reservation){0};
   pthread_mutex_lock(&ctx->lock);
   int32_t rc = 0;
   if (ctx->quarantined) {
      rc = -EIO;
   } else if (!ctx->channel) {
      rc = copy_open(ctx);
   }
   if (!rc && !nv_copy_class_supported(ctx->dev->profile.copy_class)) {
      rc = -ENOTSUP;
   }
   if (!rc) {
      rc = channel_reserve_wait(ctx->channel, reservation, timeout_ms);
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

static int32_t copy_submit_common(nv_copy_context* ctx, const nv_copy_region* regions, uint32_t count, const nv_fence* wait, const nv_fence* done,
                                  nv_channel_reservation* reservation) {
   if (!ctx || !ctx->dev || !regions || !count || count > NV_COPY_MAX_REGIONS || !nv_fence_valid(done) ||
       (wait && !nv_fence_valid(wait))) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ctx->lock);
   if (ctx->quarantined) {
      pthread_mutex_unlock(&ctx->lock);
      return -EIO;
   }
   int32_t rc = 0;
   if (!ctx->channel) {
      rc = copy_open(ctx);
   }
   if (rc || !nv_copy_class_supported(ctx->dev->profile.copy_class)) {
      pthread_mutex_unlock(&ctx->lock);
      return rc ? rc : -ENOTSUP;
   }
   uint64_t wait_address = 0, done_address = 0;
   if (!rc && wait) {
      rc = nv_fence_address(wait, &wait_address);
   }
   if (!rc) {
      rc = nv_fence_address(done, &done_address);
   }
   uint32_t words[512];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, sizeof words / sizeof *words);
   if (!rc && wait) {
      rc = channel_encode_semaphore(ctx->channel, &writer, 0, ctx->channel->ops->host_semaphore, NV_SEM_ACQUIRE, wait_address, wait->value);
   }
   if (!rc) {
      rc = nv_copy_encode_regions(&ctx->dev->profile, &writer, regions, count, done_address, done->value, true);
   }
   if (!rc) {
      if (reservation) {
         rc = channel_submit_reserved_with_point(ctx->channel, reservation, writer.words, writer.count, done->semaphore, done->slot, done->value);
      } else {
         rc = channel_submit_with_point(ctx->channel, writer.words, writer.count, done->semaphore, done->slot, done->value);
      }
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

int32_t nv_copy_submit(nv_copy_context* ctx, const nv_copy_region* regions, uint32_t count, const nv_fence* wait, const nv_fence* done) {
   return copy_submit_common(ctx, regions, count, wait, done, nullptr);
}

int32_t nv_copy_submit_reserved(nv_copy_context* ctx, const nv_copy_region* regions, uint32_t count, const nv_fence* wait, const nv_fence* done,
                                nv_channel_reservation* reservation) {
   if (!reservation || !reservation->active) {
      return -EINVAL;
   }
   return copy_submit_common(ctx, regions, count, wait, done, reservation);
}

static int32_t copy_submit_memset_common(nv_copy_context* ctx, uint64_t address, uint64_t bytes, const nv_fence* wait, const nv_fence* done) {
   if (!ctx || !ctx->dev || !bytes || !nv_fence_valid(done) || (wait && !nv_fence_valid(wait))) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ctx->lock);
   if (ctx->quarantined) {
      pthread_mutex_unlock(&ctx->lock);
      return -EIO;
   }
   int32_t rc = 0;
   if (!ctx->channel) {
      rc = copy_open(ctx);
   }
   if (rc || !nv_copy_class_supported(ctx->dev->profile.copy_class)) {
      pthread_mutex_unlock(&ctx->lock);
      return rc ? rc : -ENOTSUP;
   }
   uint64_t wait_address = 0, done_address = 0;
   if (!rc && wait) {
      rc = nv_fence_address(wait, &wait_address);
   }
   if (!rc) {
      rc = nv_fence_address(done, &done_address);
   }
   uint32_t words[512];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, sizeof words / sizeof *words);
   if (!rc && wait) {
      rc = channel_encode_semaphore(ctx->channel, &writer, 0, ctx->channel->ops->host_semaphore, NV_SEM_ACQUIRE, wait_address, wait->value);
   }
   if (!rc) {
      rc = nv_copy_encode_memset(&ctx->dev->profile, &writer, address, bytes, done_address, done->value, true);
   }
   if (!rc) {
      rc = channel_submit_with_point(ctx->channel, writer.words, writer.count, done->semaphore, done->slot, done->value);
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

int32_t nv_copy_memset(nv_copy_context* ctx, uint64_t address, uint64_t bytes, const nv_fence* wait, const nv_fence* done) {
   return copy_submit_memset_common(ctx, address, bytes, wait, done);
}

int32_t nv_copy_cancel(nv_copy_context* ctx) {
   if (!ctx) {
      return -EINVAL;
   }
   pthread_mutex_lock(&ctx->lock);
   int32_t rc = 0;
   if (ctx->channel) {
      rc = channel_stop(ctx->channel, true);
      if (rc) {
         __atomic_store_n(&ctx->quarantined, true, __ATOMIC_RELEASE);
      } else {
         channel_destroy(ctx->channel);
         ctx->channel = nullptr;
         if (ctx->timeline) {
            rm_semaphore_destroy(ctx->timeline);
            ctx->timeline = nullptr;
         }
         ctx->sequence = 0;
      }
   }
   pthread_mutex_unlock(&ctx->lock);
   return rc;
}

bool nv_copy_context_quarantined(const nv_copy_context* ctx) {
   if (!ctx) {
      return false;
   }
   return __atomic_load_n(&ctx->quarantined, __ATOMIC_ACQUIRE);
}
