#ifndef NV_H264_H
#define NV_H264_H

#include <stdint.h>
#include "video/decoder.h"
#include "video/h264.h"

enum { H264_SLOTS = NV_MAX_REFERENCES + 1 };

typedef struct h264_state {
   uint32_t sequence[H264_SLOTS];
   bool valid[H264_SLOTS];
   bool field[H264_SLOTS];
   uint32_t field_slot;
   uint32_t dpb_position[H264_SLOTS];
   bool legacy;
} h264_state;

typedef struct h264_workspace {
   uint32_t history_units, mbhist_bytes;
   uint64_t coloc_offset, coloc_stride, bytes;
} h264_workspace;

h264_workspace h264_get_workspace(uint32_t width_mb, uint32_t height_mb, uint32_t slots);

int32_t h264_open(nv_decoder* dec);
void h264_close(nv_decoder* dec);
int32_t h264_bind_slots(const h264_state* state, const nv_picture_h264* pic, const nv_bindings* bindings, nvdec_h264_pic_s* p, uint64_t* bases,
                        h264_state* next);
void h264_finalize_state(h264_state* next, const h264_state* state, const nvdec_h264_pic_s* p, uint32_t sequence);
void h264_commit_state(nv_decoder* dec, const h264_state* next);

#endif
