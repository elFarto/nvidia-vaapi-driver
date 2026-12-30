#ifndef NV_PICTURE_HEVC_H
#define NV_PICTURE_HEVC_H

#include <classes/video/nvdec_drv.h>

#include "picture.h"

enum {
   NV_HEVC_MAX_VA_REFS = 15,
   NV_HEVC_SCALING_BYTES = 1008,
   NV_HEVC_MAX_TILE_COLUMNS = 20,
   NV_HEVC_MAX_TILE_ROWS = 22,
   NV_HEVC_MAX_TILES = NV_HEVC_MAX_TILE_COLUMNS * NV_HEVC_MAX_TILE_ROWS,
};

typedef struct nv_picture_hevc {
   nv_picture base;
   nvdec_hevc_pic_s setup;
   uint8_t bit_depth;
   uint8_t chroma_format_idc;
   bool is_reference;
   uint8_t active_l0, active_l1;
   uint8_t ref_count;
   uint8_t active_ref_count;
   int8_t va_ref_to_ref[NV_HEVC_MAX_VA_REFS];
   uint16_t long_term_refs;
   uint8_t ref_list0[NV_HEVC_MAX_VA_REFS];
   uint8_t ref_list1[NV_HEVC_MAX_VA_REFS];
   uint32_t ref_rps[NV_HEVC_MAX_VA_REFS];
   int32_t curr_poc;
   int32_t ref_poc[NV_MAX_REFERENCES];
   bool have_scaling;
   uint8_t scaling[NV_HEVC_SCALING_BYTES];
   uint16_t tile_width_ctbs, tile_height_ctbs;
   uint8_t tile_columns, tile_rows;
   uint16_t tile_col_width[NV_HEVC_MAX_TILE_COLUMNS];
   uint16_t tile_row_height[NV_HEVC_MAX_TILE_ROWS];
} nv_picture_hevc;

#endif
