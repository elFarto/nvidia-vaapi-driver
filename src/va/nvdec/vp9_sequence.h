#ifndef NV_VP9_SEQUENCE_H
#define NV_VP9_SEQUENCE_H

#include <stdint.h>
#include "video/vp9.h"

enum { VP9_CONTEXTS = 4 };

typedef struct vp9_det_state {
   bool have_last, last_key, last_show;
   uint32_t last_width, last_height;
   bool seg_absolute;
   uint8_t seg_tree[7], seg_pred[3];
   uint8_t seg_enable[8][4];
   int16_t seg_data[8][4];
   int8_t lf_ref[4], lf_mode[2];
   bool seg_index, mv_index;
   bool workspace_valid;
   uint32_t ws_width, ws_height, ws_fmax;
   uint64_t ws_bytes;
} vp9_det_state;

typedef struct vp9_sequence {
   nv_decode_history base;
   atomic_bool available;
   uint64_t slots[8];
   vp9_det_state det;
   nvdec_vp9EntropyProbs_t contexts[VP9_CONTEXTS];
} vp9_sequence;

/* The caller holds the selected surfaces locked. A successful claim gives
 * one fresh decoder exclusive access until it drains or abandons the claim. */
vp9_sequence* vp9_sequence_claim(const nv_picture_vp9* pic);

#endif
