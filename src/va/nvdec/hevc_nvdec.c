#include "hevc_nvdec.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <classes/video/clc9b0.h>

#include "drm/layout.h"
#include "layout.h"
#include "nvdec.h"
#include "video/hevc.h"

enum {
   UNIT = 256,
   HEVC_SLOTS = NV_MAX_REFERENCES + 1,
   SETUP_OFFSET = 0,
   /* Driver 620 writes these fields beyond the public nvdec_hevc_pic_s. */
   SETUP_STRIDE_OFFSET = 0x11c,
   SETUP_EXTRA_OFFSET = 0x120,
   SCALING_OFFSET = 0x200,
   TILE_OFFSET = 0x600,
   STATUS_OFFSET = 0xd00,
   STREAM_OFFSET = 0x1000,
   /* Unnamed 0x4dc buffer from CFB0 traces. Pascal C2B0 omits it. */
   NVDEC_SET_AUX_OFFSET = 0x4dc,
};

_Static_assert(sizeof(nvdec_hevc_pic_s) <= SCALING_OFFSET, "HEVC setup overlaps scaling storage");
_Static_assert(NV_HEVC_SCALING_BYTES <= TILE_OFFSET - SCALING_OFFSET, "HEVC scaling storage overlaps tile table");
_Static_assert(NV_HEVC_MAX_TILES * 2 * sizeof(uint16_t) <= STATUS_OFFSET - TILE_OFFSET, "HEVC tile table overlaps status");
_Static_assert(sizeof(nvdec_status_s) <= STREAM_OFFSET - STATUS_OFFSET, "HEVC status overlaps bitstream");

typedef struct hevc_state {
   uint32_t sequence[HEVC_SLOTS];
   bool valid[HEVC_SLOTS];
} hevc_state;

static uint64_t align_up(uint64_t value, uint64_t alignment) {
   return (value + alignment - 1) & ~(alignment - 1);
}

static int32_t hevc_nvdec_open(nv_decoder* dec) {
   hevc_state* state = calloc(1, sizeof *state);
   if (!state) {
      return -ENOMEM;
   }
   dec->private_data = state;
   int32_t rc = nvdec_open(dec, NVC9B0_SET_APPLICATION_ID_ID_HEVC);
   if (rc) {
      dec->private_data = nullptr;
      free(state);
   }
   return rc;
}

static void hevc_nvdec_close(nv_decoder* dec) {
   free(dec->private_data);
   dec->private_data = nullptr;
   nv_decoder_release(dec);
}

static uint32_t hevc_decode_fourcc(const nv_picture_hevc* pic) {
   if (pic->chroma_format_idc == 3) {
      return nv_fourcc_for_444_decode_depth(pic->bit_depth);
   }
   return pic->chroma_format_idc == 2 ? nv_fourcc_for_422_depth(pic->bit_depth) : nv_fourcc_for_420_depth(pic->bit_depth);
}

static int32_t hevc_nvdec_plan(const nv_decoder* dec, const nv_picture* picture, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                               nv_decode_plan* out) {
   const nv_picture_hevc* pic = (const nv_picture_hevc*)picture;
   uint32_t decode_fourcc = hevc_decode_fourcc(pic);
   if (pic->chroma_format_idc == 3) {
      if (dst->layout.fourcc == decode_fourcc) {
         return nvdec_plan_semiplanar(dec, picture, dst, display_dst, decode_fourcc, out);
      }
      return nvdec_plan_444(dec, picture, dst, display_dst, pic->bit_depth, out);
   }
   return nvdec_plan_semiplanar(dec, picture, dst, display_dst, decode_fourcc, out);
}

static void fill_ref_list(uint8_t out[16], const uint8_t* list, uint32_t active, const uint32_t* slots, uint32_t ref_count) {
   for (uint32_t i = 0; i < 16; ++i) {
      if (!active) {
         out[i] = 0;
         continue;
      }
      uint32_t ref = list[i % active];
      out[i] = ref < ref_count ? (uint8_t)slots[ref] : 0;
   }
}

static int32_t hevc_bind_slots(const hevc_state* state, const nv_picture_hevc* pic, const nv_bindings* bindings, nvdec_hevc_pic_s* p, uint64_t* bases,
                               hevc_state* next) {
   if (pic->ref_count > NV_HEVC_MAX_VA_REFS || pic->ref_count > NV_MAX_REFERENCES) {
      return -EINVAL;
   }
   memset(p->initreflistidxl0, 0, sizeof p->initreflistidxl0);
   memset(p->initreflistidxl1, 0, sizeof p->initreflistidxl1);
   memset(p->RefDiffPicOrderCnts, 0, sizeof p->RefDiffPicOrderCnts);
   p->longtermflag = 0;
   uint64_t fallback = pic->ref_count ? bindings->refs[0].va : bindings->target.va;
   for (uint32_t i = 0; i < HEVC_SLOTS; ++i) {
      bases[i] = i == HEVC_SLOTS - 1 ? bindings->target.va : fallback;
   }
   uint32_t slots[NV_MAX_REFERENCES];
   for (uint32_t i = 0; i < pic->ref_count; ++i) {
      if (!pic->base.refs[i] || !bindings->refs[i].size || !bindings->refs[i].va) {
         return -EINVAL;
      }
      uint32_t sequence = pic->base.refs[i]->writer_sequence;
      uint32_t slot = 0;
      while (slot < HEVC_SLOTS && (!state->valid[slot] || state->sequence[slot] != sequence)) {
         ++slot;
      }
      if (slot == HEVC_SLOTS || next->valid[slot]) {
         return -EINVAL;
      }
      int64_t diff = (int64_t)pic->curr_poc - pic->ref_poc[i];
      if (diff < INT16_MIN || diff > INT16_MAX) {
         return -EINVAL;
      }
      next->valid[slot] = true;
      next->sequence[slot] = sequence;
      bases[slot] = bindings->refs[i].va;
      slots[i] = slot;
      p->RefDiffPicOrderCnts[slot] = (int16_t)diff;
      if ((pic->long_term_refs & (1u << i)) && slot < 16) {
         p->longtermflag |= (uint16_t)(1u << (15 - slot));
      }
   }
   uint32_t current = 0;
   while (current < HEVC_SLOTS && next->valid[current]) {
      ++current;
   }
   if (current == HEVC_SLOTS) {
      return -EINVAL;
   }
   p->num_ref_frames = pic->active_ref_count;
   p->curr_pic_idx = (uint8_t)current;
   bases[current] = bindings->target.va;
   fill_ref_list(p->initreflistidxl0, pic->ref_list0, pic->active_l0, slots, pic->ref_count);
   fill_ref_list(p->initreflistidxl1, pic->ref_list1, pic->active_l1, slots, pic->ref_count);
   return 0;
}

typedef struct hevc_nvdec_job {
   nvdec_status_check check;
   hevc_state next;
   uint8_t curr_pic_idx;
   bool is_reference;
   uint32_t sequence;
} hevc_nvdec_job;

static int32_t hevc_nvdec_retire(nv_decoder* dec, nv_job* job) {
   hevc_nvdec_job* state = job->backend;
   if (!state) {
      return -EINVAL;
   }
   int32_t rc = nvdec_check_status(&state->check);
   if (rc) {
      return rc;
   }
   hevc_state* current = dec->private_data;
   *current = state->next;
   return 0;
}

static int32_t hevc_nvdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* job) {
   hevc_state* state = dec->private_data;
   const nv_picture_hevc* pic = (const nv_picture_hevc*)picture;
   const nv_bitstream* stream = &picture->stream;
   const nv_layout* layout = bindings->target.layout;
   const nvdec_features* features = dec->nvdec;
   if (!state || !layout || !stream->data || !stream->size || stream->size > UINT32_MAX || layout->plane_count != 2 || layout->object_count != 1) {
      return -EINVAL;
   }
   uint32_t width = pic->setup.pic_width_in_luma_samples, height = pic->setup.pic_height_in_luma_samples;
   bool is_444 = pic->chroma_format_idc == 3;
   uint32_t fourcc = hevc_decode_fourcc(pic);
   if (!width || !height || !fourcc || layout->fourcc != fourcc || !pic->tile_width_ctbs || !pic->tile_height_ctbs ||
       !pic->tile_columns || !pic->tile_rows || pic->tile_columns > NV_HEVC_MAX_TILE_COLUMNS || pic->tile_rows > NV_HEVC_MAX_TILE_ROWS) {
      return -EINVAL;
   }
   uint64_t tile_cols = 0, tile_rows = 0;
   for (uint32_t i = 0; i < pic->tile_columns; ++i) {
      if (!pic->tile_col_width[i]) {
         return -EINVAL;
      }
      tile_cols += pic->tile_col_width[i];
   }
   for (uint32_t i = 0; i < pic->tile_rows; ++i) {
      if (!pic->tile_row_height[i]) {
         return -EINVAL;
      }
      tile_rows += pic->tile_row_height[i];
   }
   if (tile_cols != pic->tile_width_ctbs || tile_rows != pic->tile_height_ctbs) {
      return -EINVAL;
   }
   uint32_t bytes_per_sample = pic->bit_depth > 8 ? 2 : 1;
   const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
   if (y->offset || (!is_444 && uv->pitch != y->pitch) || !y->pitch || (y->pitch % bytes_per_sample) || (y->pitch & 63) ||
       !uv->pitch || (uv->pitch % bytes_per_sample) || (uv->pitch & 63) || uv->pitch < y->pitch || (uv->offset & (UNIT - 1)) ||
       uv->offset > layout->image_size || (uint64_t)uv->pitch * uv->padded_rows > layout->image_size - uv->offset ||
       layout->image_size > layout->allocation_size) {
      return -EINVAL;
   }
   uint64_t stride_bytes = y->pitch;
   uint64_t stride_samples = stride_bytes / bytes_per_sample;
   uint64_t chroma_stride_samples = uv->pitch / bytes_per_sample;
   if (stride_samples > UINT32_MAX || chroma_stride_samples > UINT32_MAX) {
      return -EINVAL;
   }

   uint64_t ctb_cols = (width + 63ull) / 64, ctb_rows = (height + 63ull) / 64;
   uint64_t col_units = ctb_cols * ctb_rows;
   uint64_t rows32 = (height + 31ull) / 32;
   uint64_t sao_units = 76ull * rows32;
   uint64_t bsd_units = 684ull * rows32;
   uint64_t flt_units = 703ull * rows32;
   /* CUVID traces for high-bit-depth 4:4:4 size the scratch stride as
    * 1.5 * luma pitch + 8 bytes. */
   uint64_t scratch_stride = is_444 && bytes_per_sample > 1 ? stride_bytes * 3 / 2 + 8 : stride_bytes;
   uint64_t sao_above_units = rows32 * (705ull + scratch_stride / 8);
   uint64_t intra_units = sao_above_units + rows32 * (scratch_stride / 16);
   uint64_t aux4dc_units = intra_units + UNIT;
   if (!col_units || !rows32 || !stride_bytes || col_units > UINT32_MAX || sao_units > UINT32_MAX || bsd_units > UINT32_MAX ||
       flt_units > UINT32_MAX || sao_above_units > UINT32_MAX || intra_units > UINT32_MAX || aux4dc_units > UINT32_MAX) {
      return -EOVERFLOW;
   }
   uint64_t filter_bytes = align_up(aux4dc_units * UNIT + 0x10000 + 0x100000, 0x10000);
   uint64_t coloc_bytes = align_up(HEVC_SLOTS * col_units * UNIT, 0x10000);
   if (filter_bytes > UINT64_MAX - coloc_bytes) {
      return -EOVERFLOW;
   }
   uint64_t aux_bytes = filter_bytes + coloc_bytes;
   uint64_t input_bytes = STREAM_OFFSET + stream->size + 64;
   if (input_bytes < stream->size) {
      return -EOVERFLOW;
   }
   int32_t rc;
   if (nv_decoder_aux_growth_blocked(dec, picture, aux_bytes)) {
      return -EINVAL;
   }
   rc = nv_decoder_reserve_aux(dec, aux_bytes);
   if (rc) {
      return rc;
   }
   nv_decoder_aux_pin(dec, job);
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, job, input_bytes);
   if (!workspace) {
      return -ENOMEM;
   }
   uint64_t base = workspace->gpu.va, aux_va = dec->aux->gpu.va;
   uint64_t filter_va = aux_va;
   uint64_t coloc_va = aux_va + filter_bytes;
   if (((base | aux_va) & (UNIT - 1)) || ((base + input_bytes - 1) | (aux_va + aux_bytes - 1)) >> 40) {
      return -EOVERFLOW;
   }

   nvdec_hevc_pic_s p = pic->setup;
   uint64_t bases[HEVC_SLOTS];
   nv_job* tail = nv_decoder_state_tail(dec);
   const hevc_state* base_state = tail && tail->next_state ? tail->next_state : state;
   hevc_state next = {0};
   rc = hevc_bind_slots(base_state, pic, bindings, &p, bases, &next);
   if (rc) {
      return rc;
   }
   if (pic->is_reference) {
      next.valid[p.curr_pic_idx] = true;
      next.sequence[p.curr_pic_idx] = dec->sequence + 1;
   } else {
      next.valid[p.curr_pic_idx] = false;
      next.sequence[p.curr_pic_idx] = 0;
   }

   p.stream_len = (uint32_t)stream->size;
   p.tileformat = 1;
   p.gob_height = (uint8_t)(layout->gob_height - 1);
   p.sw_start_code_e = 1;
   p.disp_output_mode = 0;
   p.framestride[0] = (uint32_t)stride_samples;
   p.framestride[1] = (uint32_t)chroma_stride_samples;
   p.colMvBuffersize = (uint32_t)col_units;
   p.HevcSaoBufferOffset = (uint32_t)sao_units;
   p.HevcBsdCtrlOffset = (uint32_t)bsd_units;
   p.v1.hevc_main10_444_ext.HevcFltAboveOffset = (uint32_t)flt_units;
   p.v1.hevc_main10_444_ext.HevcSaoAboveOffset = (uint32_t)sao_above_units;
   p.reserved6 = nvdec_output_layout(features, pic->bit_depth);
   /* Values from CUVID traces: base depth code for 4:2:0, plus one for
    * 4:2:2 and two for 4:4:4. */
   p.reserved7 = (uint16_t)(3 * (pic->bit_depth - 8) / 2 + (pic->chroma_format_idc > 0 ? pic->chroma_format_idc - 1 : 0));
   p.pattern_id = 0;
   p.v3.slice_ec_mv_type = 1;
   p.v3.slice_ec_slice_type = p.IDR_picture_flag ? 1 : 0;
   p.v3.HevcSliceEdgeOffset = (uint32_t)sao_above_units;
   p.gptimer_timeout_value = 0x04d3f640;

   uint8_t* mem = workspace->cpu.ptr;
   memset(mem, 0, STREAM_OFFSET);
   memcpy(mem + SETUP_OFFSET, &p, sizeof p);
   uint32_t stride_units = p.framestride[0] / 128 + 1;
   memcpy(mem + SETUP_STRIDE_OFFSET, &stride_units, sizeof stride_units);
   uint16_t extra = 0xffff;
   memcpy(mem + SETUP_EXTRA_OFFSET, &extra, sizeof extra);
   if (pic->have_scaling) {
      memcpy(mem + SCALING_OFFSET, pic->scaling, NV_HEVC_SCALING_BYTES);
   }
   uint16_t* tiles = (uint16_t*)(mem + TILE_OFFSET);
   for (uint32_t r = 0; r < pic->tile_rows; ++r) {
      for (uint32_t c = 0; c < pic->tile_columns; ++c) {
         *tiles++ = pic->tile_col_width[c];
         *tiles++ = pic->tile_row_height[r];
      }
   }
   nvdec_status_s* status = (void*)(mem + STATUS_OFFSET);
   memcpy(mem + STREAM_OFFSET, stream->data, stream->size);
   memset(mem + STREAM_OFFSET + stream->size, 0, 64);
   __asm__ volatile("sfence" ::: "memory");

   const uint32_t control = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _HEVC) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1) |
                            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _TESTRUN_ENV, 1);
   uint32_t words[160];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, sizeof words / sizeof *words);
   rc = nvdec_method(&writer, NVC9B0_SET_APPLICATION_ID, NVC9B0_SET_APPLICATION_ID_ID_HEVC);
   if (!rc) rc = nvdec_method(&writer, NVC9B0_SET_CONTROL_PARAMS, control);
   if (!rc) rc = nvdec_method(&writer, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, (uint32_t)(base / UNIT));
   if (!rc) rc = nvdec_method(&writer, NVC9B0_SET_IN_BUF_BASE_OFFSET, (uint32_t)((base + STREAM_OFFSET) / UNIT));
   for (uint32_t i = 0; i < HEVC_SLOTS && !rc; ++i) {
      if ((bases[i] >> 40) || (bases[i] & (UNIT - 1)) || ((bases[i] + uv->offset) >> 40)) {
         return -EOVERFLOW;
      }
      rc = nvdec_method(&writer, NVC9B0_SET_PICTURE_LUMA_OFFSET0 + 4 * i, (uint32_t)(bases[i] / UNIT));
      if (!rc) {
         rc = nvdec_method(&writer, NVC9B0_SET_PICTURE_CHROMA_OFFSET0 + 4 * i, (uint32_t)((bases[i] + uv->offset) / UNIT));
      }
   }
   if (!rc) rc = nvdec_method(&writer, NVC9B0_SET_COLOC_DATA_OFFSET, (uint32_t)(coloc_va / UNIT));
   if (!rc) rc = nvdec_method(&writer, NVC9B0_SET_NVDEC_STATUS_OFFSET, (uint32_t)((base + STATUS_OFFSET) / UNIT));
   if (!rc) rc = nvdec_method(&writer, NVC9B0_SET_PICTURE_INDEX, dec->sequence);
   if (!rc) rc = nvdec_method(&writer, NVC9B0_HEVC_SET_SCALING_LIST_OFFSET, (uint32_t)((base + SCALING_OFFSET) / UNIT));
   if (!rc) rc = nvdec_method(&writer, NVC9B0_HEVC_SET_TILE_SIZES_OFFSET, (uint32_t)((base + TILE_OFFSET) / UNIT));
   if (!rc) rc = nvdec_method(&writer, NVC9B0_HEVC_SET_FILTER_BUFFER_OFFSET, (uint32_t)(filter_va / UNIT));
   if (!rc && features->intra_top) {
      rc = nvdec_method(&writer, NVC9B0_SET_INTRA_TOP_BUF_OFFSET, (uint32_t)((filter_va + intra_units * UNIT) / UNIT));
   }
   if (!rc && features->scratch_4dc) {
      rc = nvdec_method(&writer, NVDEC_SET_AUX_OFFSET, (uint32_t)((filter_va + aux4dc_units * UNIT) / UNIT));
   }
   if (!rc) {
      rc = nvdec_method(&writer, NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE));
   }
   hevc_nvdec_job* state_job = calloc(1, sizeof *state_job);
   if (!state_job) {
      return -ENOMEM;
   }
   uint32_t expected = ((width + 15) / 16) * ((height + 15) / 16);
   state_job->check = (nvdec_status_check){
       .status = status,
       .expected = expected,
       .check_expected = true,
   };
   state_job->next = next;
   state_job->curr_pic_idx = p.curr_pic_idx;
   state_job->is_reference = pic->is_reference;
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

const nv_decoder_ops nv_hevc_nvdec_ops = {
    .name = "hevc_nvdec",
    .codec = NV_DECODE_CODEC_HEVC,
    .probe = nvdec_probe_nv12,
    .open = hevc_nvdec_open,
    .plan = hevc_nvdec_plan,
    .reference_compatible = nv_decode_matching_reference,
    .decode = hevc_nvdec_decode,
    .retire = hevc_nvdec_retire,
    .close = hevc_nvdec_close,
};
