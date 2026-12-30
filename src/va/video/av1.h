#ifndef NV_PICTURE_AV1_H
#define NV_PICTURE_AV1_H

#include <stdbool.h>
#include <stdint.h>

#include <classes/video/nvdec_drv.h>

#include "av1_grain.h"
#include "picture.h"

enum {
   NV_AV1_REFS_PER_FRAME = 7,
   NV_AV1_REF_FRAMES = 8,
   NV_AV1_MAX_TILES = 256,
   NV_AV1_MAX_TILE_COLS = 64,
};

/* Parsed from the VA picture parameter buffer before submission. Hardware
 * reference bindings and persistent entropy/segmentation state are resolved
 * by the backend. */
typedef struct nv_picture_av1 {
   nv_picture base;
   nvdec_av1_pic_s setup;
   nv_av1_grain_params grain;
   AV1FilmGrainMemory grain_memory;
   uint16_t coded_width; /* super-resolution downscaled width */
   uint8_t bit_depth;
   bool frame_is_intra;
   bool enable_order_hint, disable_cdf_update, disable_frame_end_update_cdf;
   uint8_t order_hint_bits, order_hint;
   int8_t primary_ref_frame; /* active reference index, or -1 for PRIMARY_REF_NONE */
   uint8_t ref_frame_idx[NV_AV1_REFS_PER_FRAME];
   uint8_t tile_cols, tile_rows;
   bool uniform_tile_spacing;
   uint16_t width_in_sbs_minus_1[NV_AV1_MAX_TILE_COLS - 1];
   uint16_t height_in_sbs_minus_1[NV_AV1_MAX_TILE_COLS - 1];
   uint32_t global_model[NV_AV1_REFS_PER_FRAME][8];
   uint32_t tile_count;
   uint16_t tile_width_sb[NV_AV1_MAX_TILES];
   uint16_t tile_height_sb[NV_AV1_MAX_TILES];
   uint32_t tile_end[NV_AV1_MAX_TILES];
} nv_picture_av1;

#endif
