#include "h264_new_nvdec.h"
#include "h264.h"
#include "h264_nvdec.h"
#include "layout.h"
#include "nvdec.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <classes/video/clc9b0.h>
#include <classes/video/nvdec_drv.h>

enum {
   UNIT = 256,
   SCALING_OFFSET = 0x200,
   SCALING_BYTES = 224,
   SETUP_BYTES = NV_H264_NEW_SETUP_BYTES,
   SCRATCH_SIZE = 0x10000,
   NVDEC_SET_BLK_BUF_OFFSET = 0x4dc,
};

_Static_assert(sizeof(nvdec_h264_pic_s) > offsetof(nvdec_h264_pic_s, WeightScale) + SCALING_BYTES, "scaling list storage");
_Static_assert(offsetof(nvdec_h264_pic_s, WeightScale8x8) == offsetof(nvdec_h264_pic_s, WeightScale) + 96, "contiguous scaling lists");
_Static_assert(sizeof(nvdec_dpb_entry_s) == 16, "compact DPB entry");

static uint64_t align_unit(uint64_t bytes)
{
   return (bytes + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

static void put16(uint8_t* p, uint32_t offset, uint16_t v)
{
   memcpy(p + offset, &v, sizeof v);
}

static void put32(uint8_t* p, uint32_t offset, uint32_t v)
{
   memcpy(p + offset, &v, sizeof v);
}

static void put64(uint8_t* p, uint32_t offset, uint64_t v)
{
   memcpy(p + offset, &v, sizeof v);
}

static int32_t method_addr(nv_cmd_writer* writer, uint32_t method, uint32_t value)
{
   if (writer->count + 3 > writer->capacity) {
      return -ENOSPC;
   }
   uint32_t header = (3u << 29) | (2u << 16) | (NVDEC_SUBCHANNEL << 13) | (method >> 2);
   writer->words[writer->count++] = header;
   writer->words[writer->count++] = value;
   writer->words[writer->count++] = 0;
   return 0;
}

typedef struct h264_sort_entry {
   uint32_t pos;
   int32_t key;
} h264_sort_entry;

static void stable_sort(h264_sort_entry* entries, uint32_t count, bool ascending)
{
   /* Selection order mirrors libnvcuvid's repeated best-match scan. */
   for (uint32_t out = 0; out < count; ++out) {
      uint32_t best = out;
      for (uint32_t i = out + 1; i < count; ++i) {
         if (ascending ? entries[i].key < entries[best].key : entries[i].key > entries[best].key) {
            best = i;
         }
      }
      h264_sort_entry tmp = entries[out];
      entries[out] = entries[best];
      entries[best] = tmp;
   }
}

static int32_t field_poc_key(const nvdec_dpb_entry_s* e)
{
   int32_t a = (int32_t)e->FieldOrderCnt[0], b = (int32_t)e->FieldOrderCnt[1];
   if (e->state == 1) {
      return a;
   }
   if (e->state == 2) {
      return b;
   }
   return a <= b ? a : b;
}

static bool field_present(const nvdec_dpb_entry_s* e, uint32_t bottom)
{
   return bottom ? e->bottom_field_marking != 0 : e->top_field_marking != 0;
}

/* libnvcuvid 0x48800 interleaves the two field parities, starting with the
 * current field, while each parity walks the source list independently. */
static uint32_t emit_field_list(uint8_t* out, uint32_t start, const h264_sort_entry* source, uint32_t count, const nvdec_dpb_entry_s* dpb,
                                bool bottom)
{
   uint32_t cursor[2] = {0, 0};
   uint32_t parity = bottom ? 1 : 0;
   while (out && start < 32 && (cursor[0] < count || cursor[1] < count)) {
      bool emitted = false;
      while (cursor[parity] < count) {
         uint32_t pos = source[cursor[parity]++].pos;
         if (field_present(&dpb[pos], parity)) {
            out[start++] = (uint8_t)(pos | (parity << 5));
            emitted = true;
            break;
         }
      }
      (void)emitted;
      parity ^= 1;
   }
   return start;
}

static uint32_t collect_short_term(const nvdec_h264_pic_s* p, const nvdec_dpb_entry_s* dpb, h264_sort_entry* out)
{
   uint32_t count = 0;
   for (uint32_t i = 0; i < 16; ++i) {
      const nvdec_dpb_entry_s* e = &dpb[i];
      if (!e->state || e->not_existing || e->is_long_term) {
         continue;
      }
      bool seen = e->top_field_marking == 1 || e->bottom_field_marking == 1;
      if (!p->field_pic_flag && e->top_field_marking != 1 && e->bottom_field_marking != 1) {
         continue;
      }
      if (!seen) {
         continue;
      }
      out[count++] = (h264_sort_entry){i, field_poc_key(e)};
   }
   return count;
}

static uint32_t collect_long_term(const nvdec_h264_pic_s* p, const nvdec_dpb_entry_s* dpb, h264_sort_entry* out)
{
   uint32_t count = 0;
   for (uint32_t i = 0; i < 16; ++i) {
      const nvdec_dpb_entry_s* e = &dpb[i];
      if (!e->state || e->not_existing || !e->is_long_term) {
         continue;
      }
      bool seen = e->top_field_marking == 2 || e->bottom_field_marking == 2;
      if (!seen) {
         continue;
      }
      out[count++] = (h264_sort_entry){i, e->FrameIdx};
   }
   (void)p;
   return count;
}

static uint32_t collect_frame_num_order(const nvdec_h264_pic_s* p, const nvdec_dpb_entry_s* dpb, h264_sort_entry* out)
{
   uint32_t max_frame_num = 1u << (p->log2_max_frame_num_minus4 + 4);
   int32_t cur = (int32_t)(p->frame_num & 0xffff);
   uint32_t count = 0;
   for (uint32_t i = 0; i < 16; ++i) {
      const nvdec_dpb_entry_s* e = &dpb[i];
      if (!e->state || e->not_existing || e->is_long_term) {
         continue;
      }
      if (e->top_field_marking != 1 && e->bottom_field_marking != 1) {
         continue;
      }
      int32_t key = (int32_t)e->FrameIdx;
      if (key > cur) {
         key -= (int32_t)max_frame_num;
      }
      out[count++] = (h264_sort_entry){i, key};
   }
   return count;
}

static void build_ref_lists(const nvdec_h264_pic_s* p, uint8_t lists[3][32])
{
   const nvdec_dpb_entry_s* dpb = p->dpb;
   memset(lists, 0x1f, 3 * 32);
   h264_sort_entry short_st[16], long_st[16], work[16];
   uint32_t short_count = collect_short_term(p, dpb, short_st);
   uint32_t long_count = collect_long_term(p, dpb, long_st);

   if (!p->field_pic_flag) {
      /* setup+0x140: P/SP list0, sorted by frame_num descending. */
      uint32_t p_count = collect_frame_num_order(p, dpb, work);
      stable_sort(work, p_count, false);
      stable_sort(long_st, long_count, true);
      uint32_t n = 0;
      for (uint32_t i = 0; i < p_count && n < 32; ++i) {
         lists[0][n++] = (uint8_t)work[i].pos;
      }
      for (uint32_t i = 0; i < long_count && n < 32; ++i) {
         lists[0][n++] = (uint8_t)long_st[i].pos;
      }
      int32_t cur_poc = (int32_t)p->CurrFieldOrderCnt[0];
      if ((int32_t)p->CurrFieldOrderCnt[1] < cur_poc) {
         cur_poc = (int32_t)p->CurrFieldOrderCnt[1];
      }
      /* setup+0x160/0x180: B list0 and list1 by picture order count. */
      for (uint32_t list = 0; list < 2; ++list) {
         uint8_t* out = lists[1 + list];
         n = 0;
         for (uint32_t pass = 0; pass < 2; ++pass) {
            h264_sort_entry part[16];
            uint32_t count = 0;
            bool want_future = list == 0 ? pass == 1 : pass == 0;
            for (uint32_t i = 0; i < short_count; ++i) {
               int32_t key = short_st[i].key;
               if (want_future ? key > cur_poc : key <= cur_poc) {
                  part[count++] = short_st[i];
               }
            }
            stable_sort(part, count, want_future);
            for (uint32_t i = 0; i < count && n < 32; ++i) {
               out[n++] = (uint8_t)part[i].pos;
            }
         }
         for (uint32_t i = 0; i < long_count && n < 32; ++i) {
            out[n++] = (uint8_t)long_st[i].pos;
         }
      }
   } else {
      bool bottom = p->bottom_field_flag;
      /* setup+0x140: P/SP list0. Short-term by frame_num descending, then
       * long-term by FrameIdx ascending, each expanded for both fields. */
      uint32_t p_count = collect_frame_num_order(p, dpb, work);
      stable_sort(work, p_count, false);
      stable_sort(long_st, long_count, true);
      uint32_t n = emit_field_list(lists[0], 0, work, p_count, dpb, bottom);
      emit_field_list(lists[0], n, long_st, long_count, dpb, bottom);

      int32_t cur_poc = bottom ? (int32_t)p->CurrFieldOrderCnt[1] : (int32_t)p->CurrFieldOrderCnt[0];
      h264_sort_entry ordered[2][16];
      uint32_t ordered_count[2] = {0, 0};
      for (uint32_t list = 0; list < 2; ++list) {
         ordered_count[list] = 0;
         for (uint32_t pass = 0; pass < 2; ++pass) {
            bool want_future = list == 0 ? pass == 1 : pass == 0;
            h264_sort_entry part[16];
            uint32_t count = 0;
            for (uint32_t i = 0; i < short_count; ++i) {
               int32_t key = short_st[i].key;
               if (want_future ? key > cur_poc : key <= cur_poc) {
                  part[count++] = short_st[i];
               }
            }
            stable_sort(part, count, want_future);
            for (uint32_t i = 0; i < count; ++i) {
               ordered[list][ordered_count[list]++] = part[i];
            }
         }
      }
      uint8_t* out0 = lists[1];
      uint8_t* out1 = lists[2];
      n = emit_field_list(out0, 0, ordered[0], ordered_count[0], dpb, bottom);
      emit_field_list(out0, n, long_st, long_count, dpb, bottom);
      n = emit_field_list(out1, 0, ordered[1], ordered_count[1], dpb, bottom);
      emit_field_list(out1, n, long_st, long_count, dpb, bottom);
      bool same = true;
      for (uint32_t i = 0; i < 32; ++i) {
         if (out0[i] != out1[i]) {
            same = false;
            break;
         }
      }
      if (same && out1[1] != 0x1f) {
         uint8_t t = out1[0];
         out1[0] = out1[1];
         out1[1] = t;
      }
   }
   if (!p->field_pic_flag && lists[2][0] != 0x1f && lists[2][1] != 0x1f) {
      bool same = true;
      for (uint32_t i = 0; i < 32; ++i) {
         if (lists[1][i] != lists[2][i]) {
            same = false;
            break;
         }
      }
      if (same) {
         uint8_t t = lists[2][0];
         lists[2][0] = lists[2][1];
         lists[2][1] = t;
      }
   }
}

static uint32_t gptimer_value(uint32_t width_mbs, uint32_t height_mbs)
{
   uint64_t mbs = (uint64_t)width_mbs * height_mbs;
   if (mbs < 0x1fa4) {
      mbs = 0x1fa4;
   }
   uint64_t v = mbs * 10000;
   if (v > 0x4fffffff) {
      v = 0x4fffffff;
   }
   return (uint32_t)v;
}

static uint64_t h264_new_coloc_stride(uint32_t width_mbs, uint32_t height_mbs, uint32_t pitch16, bool frame_mbs_only)
{
   if (frame_mbs_only) {
      uint32_t h = (height_mbs + 1) & ~1u;
      uint32_t p = (pitch16 + 7) & ~7u;
      return 32ull * p * h;
   }
   uint32_t w = (width_mbs + 1) & ~1u;
   uint32_t h = (height_mbs + 1) & ~1u;
   return 128ull * w * h;
}

static uint32_t h264_new_fourcc(const nv_picture_h264* pic)
{
   if (pic->setup.chroma_format_idc == 2) {
      return nv_fourcc_for_422_depth(pic->bit_depth);
   }
   return pic->setup.chroma_format_idc == 1 ? nv_fourcc_for_420_depth(pic->bit_depth) : 0;
}

void nv_h264_new_build_setup(uint8_t setup[NV_H264_NEW_SETUP_BYTES], const nv_picture_h264* pic, const nvdec_h264_pic_s* p, const nv_layout* layout,
                             uint32_t stream_len)
{
   memset(setup, 0, SETUP_BYTES);
   uint32_t width_mbs = p->PicWidthInMbs, height_mbs = p->FrameHeightInMbs;
   uint32_t bit_depth = pic->bit_depth ? pic->bit_depth : 8;
   uint32_t bytes_per_sample = bit_depth > 8 ? 2 : 1;
   uint32_t pitch_pixels = layout->planes[0].pitch / bytes_per_sample;
   uint16_t pitch16 = (uint16_t)(((pitch_pixels + 15) / 16) & 0xfff);

   for (uint32_t i = 0; i < 16; ++i) {
      memcpy(setup + 0x40 + 16 * i, &p->dpb[i], 16);
   }
   uint8_t lists[3][32];
   build_ref_lists(p, lists);
   memcpy(setup + 0x140, lists, sizeof lists);
   memset(setup + 0x1a0, 0x1f, 16);
   memset(setup + 0x1b0, 0x1f, 16);

   put32(setup, 0x1c0, gptimer_value(width_mbs, height_mbs));
   put32(setup, 0x1c4, stream_len);
   setup[0x1c9] = (uint8_t)((bit_depth == 8 ? 1 : 2) << 6);
   setup[0x1ca] = (uint8_t)(bit_depth == 8 ? 2 : 0);

   uint32_t slot = p->CurrPicIdx & 0x1f;
   put16(setup, 0x1cc, (uint16_t)(slot | (slot << 5) | 0x400));

   uint32_t depth_code = (bit_depth == 8 ? 0 : 3) + (p->chroma_format_idc == 2 ? 1 : 0);
   uint64_t q = 4 | ((uint64_t)(depth_code & 0x3f) << 3) | ((uint64_t)pitch16 << 16) | (0xffffull << 32) | ((uint64_t)pitch16 << 48);
   put64(setup, 0x1ce, q);
   uint32_t qp_adjust = p->chroma_format_idc == 1 ? 6u * (bit_depth - 8) : 0;
   uint64_t syntax = (p->log2_max_frame_num_minus4 & 0xf) | ((p->log2_max_pic_order_cnt_lsb_minus4 & 0xf) << 4) |
                     ((p->pic_order_cnt_type & 3) << 8) | ((p->delta_pic_order_always_zero_flag & 1) << 10) |
                     ((uint64_t)(pic->max_refs & 0x1f) << 11) | ((uint64_t)(p->num_ref_idx_l0_active_minus1 & 0x1f) << 16) |
                     ((uint64_t)(p->num_ref_idx_l1_active_minus1 & 0x1f) << 21) | ((uint64_t)(p->chroma_qp_index_offset & 0x1f) << 26) |
                     ((uint64_t)(p->second_chroma_qp_index_offset & 0x1f) << 31) | ((uint64_t)((p->pic_init_qp_minus26 - (int32_t)qp_adjust) & 0x7f) << 36) |
                     ((uint64_t)(p->pic_order_present_flag & 1) << 43) | ((uint64_t)(p->deblocking_filter_control_present_flag & 1) << 44) |
                     ((uint64_t)(p->redundant_pic_cnt_present_flag & 1) << 45) | ((uint64_t)(p->transform_8x8_mode_flag & 1) << 46) |
                     ((uint64_t)(p->constrained_intra_pred_flag & 1) << 47) | ((uint64_t)(p->entropy_coding_mode_flag & 1) << 48) |
                     ((uint64_t)(p->weighted_pred_flag & 1) << 49) | ((uint64_t)(p->weighted_bipred_idc & 3) << 50) |
                     ((uint64_t)(p->direct_8x8_inference_flag & 1) << 62) | ((uint64_t)(p->frame_mbs_only_flag & 1) << 63);
   put64(setup, 0x1de, syntax);

   bool simple = p->direct_8x8_inference_flag && p->frame_mbs_only_flag;
   uint32_t units = simple ? 4 : 16;
   uint16_t width_field = (uint16_t)((((uint32_t)width_mbs * units * 8 + 255) >> 8) & 0x3ff);
   if (!simple) {
      width_field |= 1u << 10;
   }
   put16(setup, 0x1e6, width_field);
   put16(setup, 0x1e8, (uint16_t)(p->frame_num & 0xffff));
   uint8_t flags = (uint8_t)((p->field_pic_flag ? 1 : 0) | (p->bottom_field_flag ? 2 : 0) | (p->second_field ? 4 : 0) |
                             (p->ref_pic_flag ? 8 : 0) | (pic->intra_pic_flag ? 16 : 0));
   setup[0x1ea] = flags;
   uint32_t poc0 = (uint32_t)p->CurrFieldOrderCnt[0], poc1 = (uint32_t)p->CurrFieldOrderCnt[1];
   if (p->field_pic_flag) {
      uint32_t field_poc = p->bottom_field_flag ? poc1 : poc0;
      poc0 = poc1 = field_poc;
   }
   put32(setup, 0x1ec, poc0);
   put32(setup, 0x1f0, poc1);
   uint32_t pitch_bits = (uint32_t)pitch16 << 4;
   uint32_t width_code = (((2 * pitch_bits + 0x7e) & 0xff80) + 0x13f) >> 8;
   put32(setup, 0x1fc, width_code);

   uint64_t sizes = (uint64_t)pitch16 | ((uint64_t)(bit_depth & 0xf) << 32) | ((uint64_t)(bit_depth & 0xf) << 36) |
                    ((uint64_t)(width_mbs & 0x3ff) << 40) | ((uint64_t)(height_mbs & 0x3ff) << 50) |
                    ((uint64_t)(p->chroma_format_idc & 3) << 60);
   put64(setup, 0x1d4, sizes);

   memcpy(setup + SCALING_OFFSET, &p->WeightScale[0][0][0], SCALING_BYTES);
}

static int32_t h264_new_nvdec_open(nv_decoder* dec)
{
   (void)dec;
   return 0;
}

static int32_t h264_new_nvdec_plan(const nv_decoder* dec, const nv_picture* picture, const nv_surface_alloc* dst,
                               const nv_surface_alloc* display_dst, nv_decode_plan* out)
{
   const nv_picture_h264* pic = (const nv_picture_h264*)picture;
   /* The compact application-8 setup has not been observed to carry a
    * GOB-height field; use the copy path for other destination heights. */
   return nvdec_plan_semiplanar_max(dec, picture, dst, display_dst, h264_new_fourcc(pic), 1, out);
}

static int32_t h264_new_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* job)
{
   const nv_picture_h264* pic = (const nv_picture_h264*)picture;
   h264_state* state = dec->private_data;
   if (!state) {
      if (pic->mbaff_stream) {
         int32_t rc = nv_h264_nvdec_ops.open(dec);
         if (rc) {
            h264_close(dec);
            return rc;
         }
         ((h264_state*)dec->private_data)->legacy = true;
      } else {
         int32_t rc = h264_open(dec);
         if (rc) {
            return rc;
         }
         rc = nvdec_open_desc(dec, NVC9B0_SET_APPLICATION_ID_ID_NEW_H264, &(nv_channel_desc){.slot_bytes = 0x300});
         if (rc) {
            h264_close(dec);
            return rc;
         }
      }
      state = dec->private_data;
   }
   if (state->legacy) {
      return nv_h264_nvdec_ops.decode(dec, picture, bindings, job);
   }
   const nv_bitstream* stream = &picture->stream;
   const nv_layout* layout = bindings->target.layout;
   if (!layout || !stream->data || layout->plane_count != 2 || layout->object_count != 1 || !pic->bit_depth) {
      return -EINVAL;
   }
   uint32_t fourcc = h264_new_fourcc(pic);
   uint32_t bytes_per_sample = pic->bit_depth > 8 ? 2 : 1;
   if (!fourcc || layout->fourcc != fourcc || ((layout->planes[0].pitch / bytes_per_sample) & 15)) {
      return -EINVAL;
   }
   uint32_t width = pic->setup.PicWidthInMbs, height = pic->setup.FrameHeightInMbs;
   uint32_t slots = pic->max_refs + 1;
   if (!width || !height || !slots || slots > H264_SLOTS) {
      return -EINVAL;
   }
   uint32_t pitch16 = (layout->planes[0].pitch / bytes_per_sample + 15) / 16;
   if (!pitch16 || pitch16 > 0xfff) {
      return -EINVAL;
   }
   uint64_t coloc_stride = h264_new_coloc_stride(width, height, pitch16, pic->setup.frame_mbs_only_flag != 0);
   uint64_t coloc_bytes = coloc_stride * slots;
   uint64_t scratch_offset = (coloc_bytes + 0xffff) & ~(uint64_t)0xffff;
   uint32_t scratch_intra = width * 256 + 0x100;
   uint32_t scratch_extra = scratch_intra + (uint32_t)align_unit(64ull * width);
   uint64_t scratch_size = (uint64_t)scratch_extra * 2;
   if (scratch_size < SCRATCH_SIZE) scratch_size = SCRATCH_SIZE;
   scratch_size = (scratch_size + 0xffff) & ~(uint64_t)0xffff;
   uint64_t aux_bytes = scratch_offset + scratch_size;

   uint64_t status_offset = 0x700;
   uint64_t input_offset = 0x1000;
   uint64_t input = input_offset + stream->size;
   if (nv_decoder_aux_growth_blocked(dec, picture, aux_bytes)) {
      return -EINVAL;
   }
   int32_t rc = nv_decoder_reserve_aux(dec, aux_bytes);
   if (rc) {
      return rc;
   }
   nv_decoder_aux_pin(dec, job);
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, job, input);
   if (!workspace) {
      return -ENOMEM;
   }
   uint64_t base = workspace->gpu.va, aux = dec->aux->gpu.va;
   if (((base | aux) & (UNIT - 1)) || ((base + input - 1) | (aux + aux_bytes - 1)) >> 40) {
      return -EOVERFLOW;
   }

   nvdec_h264_pic_s p = pic->setup;
   uint64_t bases[H264_SLOTS];
   nv_job* tail = nv_decoder_state_tail(dec);
   const h264_state* base_state = tail && tail->next_state ? tail->next_state : dec->private_data;
   h264_state next = {0};
   rc = h264_bind_slots(base_state, pic, bindings, &p, bases, &next);
   if (rc) {
      return rc;
   }
   h264_finalize_state(&next, base_state, &p, dec->sequence + 1);
   for (uint32_t i = 0; i < H264_SLOTS; ++i) {
      if (!bases[i]) {
         bases[i] = bindings->target.va;
      }
   }

   uint8_t* mem = workspace->cpu.ptr;
   uint8_t* setup = mem;
   uint32_t stream_len = stream->size >= 16 ? (uint32_t)(stream->size - 16) : (uint32_t)stream->size;
   nv_h264_new_build_setup(setup, pic, &p, layout, stream_len);
   nvdec_status_s* status = (void*)(mem + status_offset);
   memset(status, 0, sizeof *status);
   memcpy(mem + input_offset, stream->data, stream->size);

   const nv_plane* uv = &layout->planes[1];
   uint32_t control = 0x52053;
   enum { count = 20 };
   uint32_t words[3 * (count + 2 * H264_SLOTS)];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, sizeof words / sizeof *words);
   rc = nvdec_method(&writer, NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_NEW_H264);
   if (!rc) rc = nvdec_method(&writer, NVC9B0_SET_CONTROL_PARAMS, control);
   if (!rc) rc = method_addr(&writer, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, (uint32_t)(base / UNIT));
   if (!rc) rc = method_addr(&writer, NVC9B0_SET_IN_BUF_BASE_OFFSET, (uint32_t)((base + input_offset) / UNIT));
   for (uint32_t i = 0; i < H264_SLOTS && !rc; ++i) {
      if ((bases[i] >> 40) || (bases[i] & (UNIT - 1)) || ((bases[i] + uv->offset) >> 40)) {
         return -EOVERFLOW;
      }
      rc = method_addr(&writer, NVC9B0_SET_PICTURE_LUMA_OFFSET0 + 4 * i, (uint32_t)(bases[i] / UNIT));
      if (!rc) rc = method_addr(&writer, NVC9B0_SET_PICTURE_CHROMA_OFFSET0 + 4 * i, (uint32_t)((bases[i] + uv->offset) / UNIT));
   }
   if (!rc) rc = method_addr(&writer, NVC9B0_SET_COLOC_DATA_OFFSET, (uint32_t)(aux / UNIT));
   if (!rc) rc = method_addr(&writer, NVC9B0_SET_NVDEC_STATUS_OFFSET, (uint32_t)((base + status_offset) / UNIT));
   if (!rc) rc = nvdec_method(&writer, NVC9B0_SET_PICTURE_INDEX, dec->sequence);
   if (!rc) rc = method_addr(&writer, NVC9B0_H264_SET_SCALING_LIST_OFFSET, (uint32_t)((base + SCALING_OFFSET) / UNIT));
   if (!rc) rc = method_addr(&writer, NVC9B0_SET_FILTER_BUFFER_OFFSET, (uint32_t)((aux + scratch_offset) / UNIT));
   if (!rc) rc = method_addr(&writer, NVC9B0_SET_INTRA_TOP_BUF_OFFSET, (uint32_t)((aux + scratch_offset + scratch_intra) / UNIT));
   if (!rc) rc = method_addr(&writer, NVDEC_SET_BLK_BUF_OFFSET, (uint32_t)((aux + scratch_offset + scratch_extra) / UNIT));
   if (!rc) rc = nvdec_method(&writer, NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE));
   h264_nvdec_job* state_job = calloc(1, sizeof *state_job);
   if (!state_job) {
      return -ENOMEM;
   }
   state_job->check = (nvdec_status_check){
       .status = status,
   };
   state_job->next = next;
   state_job->sequence = dec->sequence + 1;
   job->backend = state_job;
   job->next_state = &state_job->next;
   if (tail) {
      rc = nv_job_add_dependency(job, tail);
   }
   if (!rc) {
      rc = nvdec_submit(dec, &writer, bindings, job);
   }
   if (!rc) {
      nv_decoder_state_tail_set(dec, job);
   }
   return rc;
}

static bool h264_new_probe(const rm_profile* profile, bool cross_gpu)
{
   return profile && nvdec_features_for_class(profile->decoder)->new_h264 && nvdec_probe_nv12(profile, cross_gpu);
}

const nv_decoder_ops nv_h264_new_nvdec_ops = {
    .name = "h264_new_nvdec",
    .codec = NV_DECODE_CODEC_H264,
    .probe = h264_new_probe,
    .open = h264_new_nvdec_open,
    .plan = h264_new_nvdec_plan,
    .reference_compatible = nv_decode_matching_reference,
    .decode = h264_new_decode,
    .retire = nv_h264_nvdec_job_retire,
    .close = h264_close,
};
