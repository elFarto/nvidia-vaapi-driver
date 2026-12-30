#ifndef NV_PICTURE_VP9_H
#define NV_PICTURE_VP9_H

#include <stdbool.h>
#include <stdint.h>

#include <classes/video/nvdec_drv.h>

#include "picture.h"

enum { VP9_REF_LAST, VP9_REF_GOLDEN, VP9_REF_ALTREF };

/* Parsed from the uncompressed and compressed headers before submission.
 * Persistent context state, such as segmentation feature values and frame
 * probabilities, stays in the backend. */
typedef struct nv_picture_vp9 {
   nv_picture base;
   nvdec_vp9_pic_s setup;
   uint8_t profile, bit_depth;
   uint8_t frame_context_idx, reset_frame_context, refresh_frame_flags;
   uint8_t ref_idx[3], sign_bias[3];
   bool key_frame, intra_only, show_frame, error_resilient;
   bool refresh_frame_context, frame_parallel_decoding;
   bool seg_enabled, seg_update_map, seg_temporal_update, seg_update_data, seg_absolute;
   uint8_t seg_tree_probs[7], seg_pred_probs[3];
   uint8_t seg_feature_enable[8][4];
   int16_t seg_feature_data[8][4];
   bool lf_delta_enabled, lf_delta_updated;
   uint8_t lf_ref_update[4], lf_mode_update[2];
   int8_t lf_ref_delta[4], lf_mode_delta[2];
   uint32_t header_size, first_partition_size, tile_offset, frame_size;
} nv_picture_vp9;

#endif
