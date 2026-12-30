#include "h264.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum { UNIT = 256 };

static uint64_t align_unit(uint64_t bytes) {
   return (bytes + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

h264_workspace h264_get_workspace(uint32_t width, uint32_t height, uint32_t slots) {
   /* CUVID 620.85.02 at 0x3aed7 and R470 at 0x1db50 use 104 bytes per column for
    * MBHIST and three address units per column for history. Both engines
    * index motion data in 256-byte aligned, even-row picture slots. */
   uint32_t history = 3 * width;
   uint32_t mbhist = align_unit(104 * width);
   uint64_t coloc = history * UNIT + mbhist;
   uint64_t stride = align_unit(64ull * width * ((height + 1) & ~1u));
   return (h264_workspace){
       .history_units = history,
       .mbhist_bytes = mbhist,
       .coloc_offset = coloc,
       .coloc_stride = stride,
       .bytes = coloc + slots * stride,
   };
}

int32_t h264_open(nv_decoder* dec) {
   dec->private_data = calloc(1, sizeof(h264_state));
   return dec->private_data ? 0 : -ENOMEM;
}

void h264_close(nv_decoder* dec) {
   free(dec->private_data);
   nv_decoder_release(dec);
}

static uint32_t free_dpb_position(const nvdec_h264_pic_s* p) {
   uint32_t pos = 0;
   while (pos < NV_MAX_REFERENCES && p->dpb[pos].state) {
      ++pos;
   }
   return pos;
}

/* Temporal direct prediction needs a stable DPB position independently
 * of both VA array order and the 17 picture/motion slots. An anchor only
 * joins the 16-entry DPB when the client first uses it as a reference. */
int32_t h264_bind_slots(const h264_state* state, const nv_picture_h264* pic, const nv_bindings* bindings, nvdec_h264_pic_s* p, uint64_t* bases,
                        h264_state* next) {
   if (pic->max_refs > NV_MAX_REFERENCES) {
      return -EINVAL;
   }
   uint32_t slots = pic->max_refs + 1;
   memset(p->dpb, 0, sizeof p->dpb);
   for (uint32_t i = 0; i < H264_SLOTS; ++i) {
      bases[i] = bindings->target.va;
   }
   uint32_t indices[NV_MAX_REFERENCES];
   uint32_t count = 0;
   for (; count < NV_MAX_REFERENCES && pic->base.refs[count]; ++count) {
      const nv_surface* ref = pic->base.refs[count];
      uint32_t slot = 0;
      while (slot < slots && (!state->valid[slot] || state->sequence[slot] != ref->writer_sequence)) {
         ++slot;
      }
      if (slot == slots || next->valid[slot] || !bindings->refs[count].size) {
         return -EINVAL;
      }
      next->valid[slot] = true;
      next->field[slot] = state->field[slot];
      next->sequence[slot] = ref->writer_sequence;
      bases[slot] = bindings->refs[count].va;
      indices[count] = slot;
      uint32_t pos = state->dpb_position[slot];
      next->dpb_position[slot] = pos;
      if (pos < NV_MAX_REFERENCES) {
         p->dpb[pos] = pic->setup.dpb[count];
      }
   }
   for (uint32_t i = 0; i < count; ++i) {
      uint32_t slot = indices[i];
      uint32_t pos = next->dpb_position[slot];
      if (pos == NV_MAX_REFERENCES) {
         pos = free_dpb_position(p);
         if (pos == NV_MAX_REFERENCES) {
            return -EINVAL;
         }
         next->dpb_position[slot] = pos;
         p->dpb[pos] = pic->setup.dpb[i];
      }
      p->dpb[pos].is_field |= state->field[slot];
      p->dpb[pos].index = slot;
      p->dpb[pos].col_idx = slot;
   }
   /* A complementary pair shares the target slot even when the first
    * field is absent from the DPB (e.g. a non-reference B picture). */
   uint32_t slot = 0;
   if (pic->base.part == NV_SECOND_FIELD) {
      slot = state->field_slot;
   } else {
      while (slot < slots && next->valid[slot]) {
         ++slot;
      }
   }
   if (slot >= slots || next->valid[slot]) {
      return -EINVAL;
   }
   p->CurrPicIdx = slot;
   p->CurrColIdx = slot;
   next->dpb_position[slot] = NV_MAX_REFERENCES;
   if (pic->first_field.state) {
      uint32_t pos = free_dpb_position(p);
      if (pos == NV_MAX_REFERENCES || !state->valid[slot]) {
         return -EINVAL;
      }
      p->dpb[pos] = pic->first_field;
      p->dpb[pos].index = slot;
      p->dpb[pos].col_idx = slot;
      next->dpb_position[slot] = pos;
   }
   return 0;
}

void h264_finalize_state(h264_state* next, const h264_state* state, const nvdec_h264_pic_s* p, uint32_t sequence) {
   next->legacy = state->legacy;
   next->field_slot = p->CurrColIdx;
   next->field[p->CurrColIdx] = p->field_pic_flag;
   if (p->ref_pic_flag) {
      next->sequence[p->CurrColIdx] = sequence;
      next->valid[p->CurrColIdx] = true;
   }
}

void h264_commit_state(nv_decoder* dec, const h264_state* next) {
   h264_state* state = dec->private_data;
   bool legacy = state->legacy;
   *state = *next;
   state->legacy = legacy;
}
