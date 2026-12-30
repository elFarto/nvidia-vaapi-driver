#include "av1_nvdec.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <classes/video/clc9b0.h>

#include "av1_cdf.h"
#include "drm/layout.h"
#include "layout.h"
#include "nvdec.h"
#include "video/av1.h"
#include "video/job_worker.h"

enum {
   UNIT = 256,
   AV1_APPLICATION = 0x12,
   SETUP_BYTES = 0x5000,
   TILE_OFFSET = 0x300,
   GLOBAL_MODEL_OFFSET = 0x1300,
   FILM_GRAIN_OFFSET = 0x1400,
   STATUS_OFFSET = 0x4700,
   FILTER_WIDTH_STRIDE = 0x500,
   MAX_FRAME_DISTANCE = 31,
   STATE_SLOTS = 32,
   GPTIMER_CYCLES = 0x04d3f640,
};

_Static_assert(FILM_GRAIN_OFFSET + sizeof(AV1FilmGrainMemory) == STATUS_OFFSET, "AV1 film grain scratch");

typedef struct av1_aux_layout {
   uint32_t width, height;
   uint64_t mv_size, seg_size;
   uint64_t states_cdf, states_mv, states_seg;
   uint64_t total;
} av1_aux_layout;

typedef struct av1_scratch_layout {
   uint64_t filter, filter_size;
   uint64_t filter_vert, cdef_vert, hus_vert, lr_vert, fgs_vert;
   uint64_t filter_unknown;
   uint64_t intra_top, stream, stream_size;
   uint64_t cdf_read, cdf_write, dummy;
   uint64_t total;
} av1_scratch_layout;

typedef struct av1_state_entry {
   bool valid;
   bool intra;
   bool has_segment_map;
   uint32_t sequence;
   uint32_t last_used;
   uint16_t order_hint;
   uint16_t ref_hints[NV_AV1_REFS_PER_FRAME];
   uint32_t coded_mi_cols, coded_mi_rows;
   uint64_t mv_size, seg_size;
} av1_state_entry;

typedef struct av1_det_state {
   av1_state_entry entries[STATE_SLOTS];
   bool cap_valid;
   av1_aux_layout cap;
   uint32_t use_counter;
} av1_det_state;

typedef struct av1_nvdec_job av1_nvdec_job;

typedef struct av1_state {
   av1_det_state det;
   nv_job_worker worker;
} av1_state;

static int32_t av1_worker_prepare(void* context, nv_job* job);
static const nv_job_worker_ops av1_worker_ops = {
    .prepare = av1_worker_prepare,
};

static uint64_t align_unit(uint64_t bytes) {
   return (bytes + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

static uint32_t width_units(uint32_t width) {
   return (width + 127) / 128 + 1;
}

static int32_t av1_nvdec_open(nv_decoder* dec) {
   av1_state* state = calloc(1, sizeof *state);
   if (!state) {
      return -ENOMEM;
   }
   int32_t rc = nvdec_open(dec, AV1_APPLICATION);
   if (rc) {
      free(state);
      return rc;
   }
   dec->private_data = state;
   return nv_job_worker_init(&state->worker, &av1_worker_ops, state, dec->done, NVDEC_HOST_GATE);
}

static void av1_nvdec_close(nv_decoder* dec) {
   av1_state* state = dec->private_data;
   if (state) {
      nv_job_worker_destroy(&state->worker);
      free(state);
      dec->private_data = nullptr;
   }
   nv_decoder_release(dec);
}

static int32_t av1_nvdec_plan(const nv_decoder* dec, const nv_picture* picture, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                              nv_decode_plan* out) {
   const nv_picture_av1* pic = (const nv_picture_av1*)picture;
   uint32_t fourcc = nv_fourcc_for_420_depth(pic->bit_depth);
   if (pic->grain.apply_grain) {
      if (display_dst && !nv_layout_same_geometry(&dst->layout, &display_dst->layout)) {
         return -ENOTSUP;
      }
      return nvdec_plan_display(dec, picture, dst, display_dst, fourcc, out);
   }
   return nvdec_plan_semiplanar(dec, picture, dst, display_dst, fourcc, out);
}

static void aux_layout_build(av1_aux_layout* l, uint32_t width, uint32_t height) {
   memset(l, 0, sizeof *l);
   l->width = width;
   l->height = height;
   l->mv_size = AV1_TEMPORAL_MV_BUF_SIZE(width, height);
   l->seg_size = AV1_SEGMENT_ID_BUF_SIZE(width, height);
   l->states_cdf = 0;
   l->states_mv = align_unit((uint64_t)STATE_SLOTS * NV_AV1_CDF_BYTES);
   l->states_seg = align_unit(l->states_mv + (uint64_t)STATE_SLOTS * l->mv_size);
   l->total = align_unit(l->states_seg + (uint64_t)STATE_SLOTS * l->seg_size);
}

static uint64_t aux_cdf_offset(uint32_t index) {
   return (uint64_t)index * NV_AV1_CDF_BYTES;
}

static uint64_t aux_mv_offset(const av1_aux_layout* l, uint32_t index) {
   return l->states_mv + (uint64_t)index * l->mv_size;
}

static uint64_t aux_seg_offset(const av1_aux_layout* l, uint32_t index) {
   return l->states_seg + (uint64_t)index * l->seg_size;
}

static int32_t av1_view_layout(const nv_image_view* view, uint32_t fourcc, uint32_t bytes_per_sample, uint16_t* stride_units, uint64_t* uv_offset) {
   const nv_layout* layout = view ? view->layout : nullptr;
   if (!layout || !view->va || !view->size || layout->fourcc != fourcc || layout->plane_count != 2 || layout->object_count != 1 ||
       layout->image_size > layout->allocation_size || view->size < layout->allocation_size) {
      return -EINVAL;
   }
   const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
   if (y->offset || uv->pitch != y->pitch || !y->pitch || (y->pitch % bytes_per_sample) || (y->pitch & 63) ||
       (uv->offset & (UNIT - 1)) || uv->offset > layout->image_size || y->pitch / 16 > UINT16_MAX) {
      return -EINVAL;
   }
   *stride_units = (uint16_t)(y->pitch / 16);
   *uv_offset = uv->offset;
   return 0;
}

static void scratch_layout_build(av1_scratch_layout* l, const av1_aux_layout* aux, uint32_t stream_len) {
   memset(l, 0, sizeof *l);
   l->filter = SETUP_BYTES;
   l->filter_vert = AV1_DBLK_TOP_BUF_SIZE(aux->width);
   l->cdef_vert = l->filter_vert + AV1_DBLK_LEFT_BUF_SIZE(aux->height);
   l->hus_vert = l->cdef_vert + AV1_CDEF_LEFT_BUF_SIZE(aux->height);
   l->lr_vert = l->hus_vert + AV1_HUS_LEFT_BUF_SIZE(aux->height);
   l->fgs_vert = l->lr_vert + AV1_LR_LEFT_BUF_SIZE(aux->height);
   l->filter_size = l->fgs_vert + AV1_FGS_LEFT_BUF_SIZE(aux->height);
   l->filter_unknown = l->filter + l->filter_size;
   /* CUVID's width-scaled tail before the intra-top buffer. The same count
    * fills extended setup byte 0x244. */
   uint64_t tail = (uint64_t)FILTER_WIDTH_STRIDE * width_units(aux->width);
   uint64_t off = l->filter + l->filter_size + tail;
   l->intra_top = align_unit(off);
   off = l->intra_top + AV1_INTRA_TOP_BUF_SIZE;
   l->stream = align_unit(off);
   l->stream_size = align_unit(stream_len);
   off = l->stream + l->stream_size;
   l->cdf_read = align_unit(off);
   off = l->cdf_read + NV_AV1_CDF_BYTES;
   l->cdf_write = align_unit(off);
   off = l->cdf_write + NV_AV1_CDF_BYTES;
   l->dummy = align_unit(off);
   off = l->dummy + (aux->mv_size > aux->seg_size ? aux->mv_size : aux->seg_size);
   l->total = align_unit(off);
}

static av1_state_entry* state_find(av1_det_state* state, uint32_t sequence) {
   for (uint32_t i = 0; i < STATE_SLOTS; ++i) {
      if (state->entries[i].valid && state->entries[i].sequence == sequence) {
         state->entries[i].last_used = ++state->use_counter;
         return &state->entries[i];
      }
   }
   return nullptr;
}

static uint32_t state_index(const av1_det_state* state, const av1_state_entry* entry) {
   return (uint32_t)(entry - state->entries);
}

static const av1_det_state* av1_visible_det(const nv_decoder* dec) {
   if (!dec || !dec->private_data) {
      return nullptr;
   }
   nv_job* tail = nv_decoder_state_tail(dec);
   const av1_state* state = dec->private_data;
   return tail && tail->next_state ? (const av1_det_state*)tail->next_state : &state->det;
}

static int32_t relative_distance(uint32_t a, uint32_t b, uint32_t bits) {
   if (!bits) {
      return 0;
   }
   uint32_t modulus = 1u << bits;
   uint32_t delta = (a - b) & (modulus - 1);
   return delta >= modulus / 2 ? (int32_t)delta - (int32_t)modulus : (int32_t)delta;
}

static void skip_mode_frames(const nv_picture_av1* pic, const uint16_t hints[NV_AV1_REFS_PER_FRAME], nvdec_av1_pic_s* desc) {
   if (pic->frame_is_intra || !pic->setup.skip_mode_flag || !pic->setup.frame_reference_mode || !pic->enable_order_hint) {
      return;
   }
   uint32_t bits = pic->order_hint_bits;
   int32_t forward_idx = -1, backward_idx = -1, second_forward_idx = -1;
   uint32_t forward_hint = 0, backward_hint = 0, second_forward_hint = 0;
   for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      uint32_t ref_hint = hints[i];
      int32_t dist = relative_distance(ref_hint, pic->order_hint, bits);
      if (dist < 0) {
         if (forward_idx < 0 || relative_distance(ref_hint, forward_hint, bits) > 0) {
            forward_idx = (int32_t)i;
            forward_hint = ref_hint;
         }
      } else if (dist > 0) {
         if (backward_idx < 0 || relative_distance(ref_hint, backward_hint, bits) < 0) {
            backward_idx = (int32_t)i;
            backward_hint = ref_hint;
         }
      }
   }
   if (forward_idx < 0) {
      return;
   }
   int32_t first, second;
   if (backward_idx >= 0) {
      first = forward_idx < backward_idx ? forward_idx : backward_idx;
      second = forward_idx < backward_idx ? backward_idx : forward_idx;
   } else {
      for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         uint32_t ref_hint = hints[i];
         if (relative_distance(ref_hint, forward_hint, bits) < 0) {
            if (second_forward_idx < 0 || relative_distance(ref_hint, second_forward_hint, bits) > 0) {
               second_forward_idx = (int32_t)i;
               second_forward_hint = ref_hint;
            }
         }
      }
      if (second_forward_idx < 0) {
         return;
      }
      first = forward_idx < second_forward_idx ? forward_idx : second_forward_idx;
      second = forward_idx < second_forward_idx ? second_forward_idx : forward_idx;
   }
   desc->skip_ref0 = (uint8_t)(first + 1);
   desc->skip_ref1 = (uint8_t)(second + 1);
}

struct av1_nvdec_job {
   nv_job_worker_item item;
   nvdec_status_check check;
   av1_det_state det;
   av1_aux_layout old_cap;
   nv_decoder_aux* migrate_from;
   uint64_t cdf_read_offset;
   uint64_t own_cdf_offset;
   uint64_t primary_cdf_offset;
   uint64_t own_seg_offset;
   uint64_t primary_seg_offset;
   uint64_t seg_size;
   uint64_t primary_seg_size;
   uint8_t default_cdf_category;
   bool reset_aux;
   bool migrate_entries;
   bool has_primary_cdf;
   bool prev_map;
   bool segment_update_map;
};

static uint8_t* av1_job_input(nv_job* job) {
   return job && job->input && job->input->cpu.ptr ? (uint8_t*)job->input->cpu.ptr : nullptr;
}

static void av1_nvdec_job_release(nv_job* job) {
   av1_nvdec_job* state_job = job ? job->backend : nullptr;
   if (state_job) {
      nv_fence_clear(&state_job->item.wait_fence);
      if (state_job->migrate_from) {
         nv_decoder_aux_unref(state_job->migrate_from);
      }
      free(state_job);
   }
   if (job) {
      job->backend = nullptr;
   }
}

static int32_t av1_worker_prepare(void* context, nv_job* job) {
   (void)context;
   av1_nvdec_job* item = job ? job->backend : nullptr;
   uint8_t* mem = av1_job_input(job);
   nv_decoder_aux* aux = job ? job->aux : nullptr;
   if (!item || !mem || !aux || !aux->cpu.ptr) {
      return -EIO;
   }
   uint8_t* base = aux->cpu.ptr;
   if (item->reset_aux) {
      memset(base, 0, (size_t)aux->size);
   } else if (item->migrate_entries) {
      const uint8_t* old = item->migrate_from && item->migrate_from->cpu.ptr ? item->migrate_from->cpu.ptr : nullptr;
      if (!old || !item->old_cap.width || !item->det.cap.width || item->det.cap.mv_size < item->old_cap.mv_size ||
          item->det.cap.seg_size < item->old_cap.seg_size || item->det.cap.total > aux->size) {
         return -EIO;
      }
      memset(base, 0, (size_t)aux->size);
      for (uint32_t i = 0; i < STATE_SLOTS; ++i) {
         memcpy(base + aux_cdf_offset(i), old + aux_cdf_offset(i), NV_AV1_CDF_BYTES);
         memcpy(base + aux_mv_offset(&item->det.cap, i), old + aux_mv_offset(&item->old_cap, i), (size_t)item->old_cap.mv_size);
         memcpy(base + aux_seg_offset(&item->det.cap, i), old + aux_seg_offset(&item->old_cap, i), (size_t)item->old_cap.seg_size);
      }
   }
   const uint8_t* cdf = item->has_primary_cdf ? base + item->primary_cdf_offset : nv_av1_default_cdf(item->default_cdf_category);
   if (!cdf) {
      return -ENOTSUP;
   }
   memcpy(mem + item->cdf_read_offset, cdf, NV_AV1_CDF_BYTES);
   memcpy(base + item->own_cdf_offset, cdf, NV_AV1_CDF_BYTES);
   if (!item->segment_update_map) {
      memset(base + item->own_seg_offset, 0, (size_t)item->seg_size);
      if (item->prev_map) {
         uint64_t copy = item->seg_size < item->primary_seg_size ? item->seg_size : item->primary_seg_size;
         memcpy(base + item->own_seg_offset, base + item->primary_seg_offset, (size_t)copy);
      }
   }
   __asm__ volatile("sfence" ::: "memory");
   return 0;
}

static void av1_nvdec_job_queued(nv_decoder* dec, nv_job* job) {
   av1_state* state = dec ? dec->private_data : nullptr;
   av1_nvdec_job* state_job = job ? job->backend : nullptr;
   if (!state || !state_job) {
      return;
   }
   nv_job_worker_queued(&state->worker, &state_job->item, job);
}

static void av1_nvdec_drain_worker(nv_decoder* dec) {
   av1_state* state = dec ? dec->private_data : nullptr;
   if (state) {
      nv_job_worker_stop(&state->worker);
   }
}

static int32_t av1_nvdec_retire(nv_decoder* dec, nv_job* job) {
   av1_nvdec_job* state_job = job->backend;
   if (!state_job) {
      return -EINVAL;
   }
   int32_t rc = nv_job_worker_item_error(&state_job->item);
   if (rc) {
      return rc;
   }
   rc = nvdec_check_status(&state_job->check);
   if (rc) {
      return rc;
   }
   av1_state* current = dec->private_data;
   if (!current) {
      return -EINVAL;
   }
   current->det = state_job->det;
   return 0;
}

static int32_t av1_nvdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* job) {
   av1_state* state = dec->private_data;
   const nv_picture_av1* pic = (const nv_picture_av1*)picture;
   const nv_bitstream* stream = &picture->stream;
   const nv_layout* layout = bindings->target.layout;
   const nvdec_features* features = dec->nvdec;
   bool grain = pic->grain.apply_grain;
   int32_t rc = 0;
   if (!state || !layout || !stream->data || !stream->size || stream->size > UINT32_MAX || pic->tile_count > AV1_MAX_TILES ||
       !pic->tile_count || !pic->setup.stream_len || pic->setup.stream_len < stream->size || layout->plane_count != 2 ||
       layout->object_count != 1 || (pic->setup.enable_fgs != 0) != grain) {
      return -EINVAL;
   }
   /* Stored surfaces and reference scaling use the upscaled width; tile and
    * block geometry use the super-resolution coded width. */
   uint32_t upscaled_width = picture->coded.width, height = picture->coded.height;
   uint32_t coded_width = pic->coded_width;
   uint32_t fourcc = nv_fourcc_for_420_depth(pic->bit_depth);
   if (!upscaled_width || !height || !coded_width || coded_width > upscaled_width || !fourcc || layout->fourcc != fourcc ||
       pic->setup.superres_upscaled_width != upscaled_width) {
      return -EINVAL;
   }
   if (!pic->setup.superres_is_scaled && pic->setup.scale_denom_minus9) {
      return -EINVAL;
   }
   uint32_t bytes_per_sample = pic->bit_depth > 8 ? 2 : 1;
   const nv_plane* y = &layout->planes[0];
   const nv_plane* uv = &layout->planes[1];
   if (y->offset || uv->pitch != y->pitch || !y->pitch || (y->pitch % bytes_per_sample) || (y->pitch & 63) ||
       (uv->offset & (UNIT - 1)) || uv->offset > layout->image_size || layout->image_size > layout->allocation_size ||
       y->pitch / 16 > UINT16_MAX) {
      return -EINVAL;
   }
   if (grain && (!bindings->display.size || !bindings->display.layout || !nv_layout_same_geometry(layout, bindings->display.layout) ||
                 bindings->display.size < bindings->display.layout->allocation_size)) {
      return -EINVAL;
   }
   uint32_t stride_units = y->pitch / 16;
   const av1_det_state* visible = av1_visible_det(dec);
   if (!visible) {
      return -EINVAL;
   }
   av1_det_state next = *visible;

   av1_state_entry* active[NV_AV1_REFS_PER_FRAME] = {0};
   int32_t active_index[NV_AV1_REFS_PER_FRAME];
   uint16_t active_hints[NV_AV1_REFS_PER_FRAME] = {0};
   uint16_t ref_strides[NV_AV1_REFS_PER_FRAME] = {0};
   uint64_t ref_uv_offsets[NV_AV1_REFS_PER_FRAME] = {0};
   for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      active_index[i] = -1;
   }
   bool protected_slot[STATE_SLOTS] = {0};
   if (!pic->frame_is_intra) {
      for (uint32_t slot = 0; slot < NV_AV1_REF_FRAMES; ++slot) {
         const nv_surface* surface = picture->refs[slot];
         if (!surface) {
            continue;
         }
         av1_state_entry* entry = state_find(&next, surface->writer_sequence);
         if (entry) {
            protected_slot[state_index(&next, entry)] = true;
         }
      }
      for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         uint32_t slot = pic->ref_frame_idx[i];
         if (slot >= NV_AV1_REF_FRAMES) {
            return -EINVAL;
         }
         const nv_surface* surface = picture->refs[slot];
         const nv_image_view* view = &bindings->refs[slot];
         if (!surface || !view->size || !view->va || !view->coded.width || !view->coded.height ||
             view->coded.width > UINT16_MAX || view->coded.height > UINT16_MAX ||
             av1_view_layout(view, fourcc, bytes_per_sample, &ref_strides[i], &ref_uv_offsets[i])) {
            return -EINVAL;
         }
         av1_state_entry* entry = state_find(&next, surface->writer_sequence);
         if (!entry) {
            return -EINVAL;
         }
         active[i] = entry;
         active_index[i] = (int32_t)state_index(&next, entry);
         active_hints[i] = entry->order_hint;
         protected_slot[state_index(&next, entry)] = true;
      }
   }
   av1_state_entry* primary = nullptr;
   int32_t primary_index = -1;
   if (!pic->frame_is_intra && pic->primary_ref_frame >= 0) {
      if (pic->primary_ref_frame >= NV_AV1_REFS_PER_FRAME || !active[pic->primary_ref_frame]) {
         return -EINVAL;
      }
      primary = active[pic->primary_ref_frame];
      primary_index = active_index[pic->primary_ref_frame];
   }

   av1_aux_layout al;
   aux_layout_build(&al, upscaled_width, height);
   av1_aux_layout cap = next.cap_valid ? next.cap : (av1_aux_layout){0};
   av1_aux_layout old_cap = cap;
   bool reset_aux = !next.cap_valid || !dec->aux;
   bool grow_cap = reset_aux || cap.width < upscaled_width || cap.height < height;
   nv_decoder_aux* migrate_from = nullptr;
   if (grow_cap) {
      if (reset_aux) {
         cap = al;
      } else {
         uint32_t cap_width = cap.width > upscaled_width ? cap.width : upscaled_width;
         uint32_t cap_height = cap.height > height ? cap.height : height;
         aux_layout_build(&cap, cap_width, cap_height);
         if (dec->aux) {
            migrate_from = dec->aux;
            nv_decoder_aux_ref(migrate_from);
         }
      }
      int32_t alloc_rc = nv_decoder_replace_aux_cpu(dec, cap.total);
      if (alloc_rc) {
         if (migrate_from) {
            nv_decoder_aux_unref(migrate_from);
         }
         return alloc_rc;
      }
      next.cap = cap;
      next.cap_valid = true;
      if (reset_aux) {
         memset(next.entries, 0, sizeof next.entries);
      }
   }
   if (!dec->aux || !dec->aux->cpu.base || dec->aux->size < cap.total) {
      if (migrate_from) {
         nv_decoder_aux_unref(migrate_from);
      }
      return -EINVAL;
   }
   av1_nvdec_job* state_job = calloc(1, sizeof *state_job);
   if (!state_job) {
      if (migrate_from) {
         nv_decoder_aux_unref(migrate_from);
      }
      return -ENOMEM;
   }
   state_job->migrate_from = migrate_from;
   state_job->old_cap = old_cap;
   state_job->migrate_entries = !reset_aux && migrate_from != nullptr;
   state_job->reset_aux = reset_aux;
   job->backend = state_job;
   job->release_backend = av1_nvdec_job_release;
   nv_decoder_aux_pin(dec, job);

   av1_scratch_layout sl;
   scratch_layout_build(&sl, &al, pic->setup.stream_len);
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, job, sl.total);
   if (!workspace) {
      return -ENOMEM;
   }
   uint8_t* mem = workspace->cpu.ptr;
   memset(mem, 0, (size_t)sl.total);

   uint32_t own = STATE_SLOTS;
   for (uint32_t i = 0; i < STATE_SLOTS; ++i) {
      if (!next.entries[i].valid) {
         own = i;
         break;
      }
   }
   if (own == STATE_SLOTS) {
      uint32_t oldest = UINT32_MAX;
      for (uint32_t i = 0; i < STATE_SLOTS; ++i) {
         if (protected_slot[i]) {
            continue;
         }
         if (own == STATE_SLOTS || next.entries[i].last_used < oldest) {
            own = i;
            oldest = next.entries[i].last_used;
         }
      }
   }
   if (own == STATE_SLOTS) {
      return -EINVAL;
   }

   uint32_t bits = pic->enable_order_hint ? pic->order_hint_bits : 0;
   bool has_primary_cdf = primary != nullptr;
   uint8_t default_cdf_category = 0;
   if (!has_primary_cdf) {
      uint32_t q = pic->setup.base_qindex;
      default_cdf_category = (uint8_t)((q > 20) + (q > 60) + (q > 120));
      if (!nv_av1_default_cdf(default_cdf_category)) {
         return -ENOTSUP;
      }
   }
   uint64_t own_cdf = aux_cdf_offset(own);
   bool save_cdf = !pic->disable_cdf_update && !pic->disable_frame_end_update_cdf;
   uint64_t cdf_write_off = save_cdf ? own_cdf : sl.cdf_write;

   bool prev_map = primary && primary->has_segment_map;
   uint64_t own_seg = aux_seg_offset(&cap, own);
   uint64_t prev_seg_off = sl.dummy;
   if (prev_map) {
      prev_seg_off = aux_seg_offset(&cap, (uint32_t)primary_index);
   }
   uint64_t own_mv = aux_mv_offset(&cap, own);

   nvdec_av1_pic_s desc = pic->setup;
   desc.stream_len = pic->setup.stream_len;
   desc.gptimer_timeout_value = GPTIMER_CYCLES;
   desc.tileformat = 1;
   desc.gob_height = (uint8_t)(layout->gob_height - 1);
   desc.Av1FltTopOffset = 0;
   desc.Av1FltVertOffset = (uint32_t)(sl.filter_vert / UNIT);
   desc.Av1CdefVertOffset = (uint32_t)(sl.cdef_vert / UNIT);
   desc.Av1HusVertOffset = (uint32_t)(sl.hus_vert / UNIT);
   desc.Av1LrVertOffset = (uint32_t)(sl.lr_vert / UNIT);
   desc.Av1FgsVertOffset = (uint32_t)(sl.fgs_vert / UNIT);
   desc.current_frame.width = (uint16_t)coded_width;
   desc.current_frame.height = (uint16_t)height;
   desc.current_frame.stride[0] = desc.current_frame.stride[1] = (uint16_t)stride_units;
   desc.current_frame.frame_buffer_idx = 0;
   if (features->extended_setup) {
      desc.reserved12 = UINT16_MAX;
      desc.reserved_stat = pic->bit_depth == 8 ? 9 : 50;
   } else {
      desc.reserved12 = 0;
      desc.reserved_stat = 0;
   }

   if (!pic->frame_is_intra) {
      enum { REF_SCALE_ONE = 1 << 14 };
      for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         const av1_state_entry* ref = active[i];
         /* At a 7-bit order-hint wrap, relative distance can be -64 in both
          * directions; do not negate it, since +64 is not representable. */
         int32_t distance = relative_distance(pic->order_hint, ref->order_hint, bits);
         int32_t ref_to_cur = relative_distance(ref->order_hint, pic->order_hint, bits);
         /* Reference surfaces store their upscaled size. Predict from that
          * size into the current coded size before upscaling this frame. */
         const nv_dimensions size = bindings->refs[pic->ref_frame_idx[i]].coded;
         uint64_t x_fp = ((uint64_t)size.width * REF_SCALE_ONE + coded_width / 2) / coded_width;
         uint64_t y_fp = ((uint64_t)size.height * REF_SCALE_ONE + height / 2) / height;
         if (!x_fp || !y_fp || x_fp > INT16_MAX || y_fp > INT16_MAX) {
            return -EINVAL;
         }
         desc.ref_frame[i].info = desc.current_frame;
         desc.ref_frame[i].info.width = (uint16_t)size.width;
         desc.ref_frame[i].info.height = (uint16_t)size.height;
         desc.ref_frame[i].info.stride[0] = desc.ref_frame[i].info.stride[1] = ref_strides[i];
         desc.ref_frame[i].sf = (scale_factors_reference_s){(int16_t)x_fp, (int16_t)y_fp};
         desc.ref_scaling_enable |= x_fp != REF_SCALE_ONE || y_fp != REF_SCALE_ONE;
         desc.ref_frame[i].frame_off = (int16_t)distance;
         desc.ref_frame[i].roffset = (int16_t)ref_to_cur;
         desc.ref_frame[i].sign_bias = ref_to_cur > 0;
      }
   } else if (desc.allow_intrabc) {
      for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
         desc.ref_frame[i].info = desc.current_frame;
         desc.ref_frame[i].sf = (scale_factors_reference_s){1 << 14, 1 << 14};
      }
   }
   skip_mode_frames(pic, active_hints, &desc);

   uint64_t mv_read[3] = {sl.dummy, sl.dummy, sl.dummy};
   bool mv_read_aux[3] = {false, false, false};
   uint32_t temporal_types[3] = {0}, temporal_count = 0, backward = 0;
   uint32_t current_mi_cols = 2 * ((coded_width + 7) / 8);
   uint32_t current_mi_rows = 2 * ((height + 7) / 8);
   if (!pic->frame_is_intra && desc.use_ref_frame_mvs) {
      enum { LAST, LAST2, GOLDEN = 3, BWDREF, ALTREF2, ALTREF };
      static const uint32_t candidates[] = {LAST, BWDREF, ALTREF2, ALTREF, LAST2};
      for (uint32_t k = 0; k < sizeof candidates / sizeof *candidates && temporal_count < 3; ++k) {
         uint32_t r = candidates[k];
         const av1_state_entry* ref = active[r];
         if (!ref) {
            continue;
         }
         int32_t distance = relative_distance(pic->order_hint, ref->order_hint, bits);
         if (distance > MAX_FRAME_DISTANCE || distance < -MAX_FRAME_DISTANCE ||
             (r == LAST && ref->ref_hints[ALTREF] == active_hints[GOLDEN]) ||
             (r >= BWDREF && (distance >= 0 || backward == 2)) || (r == LAST2 && backward == 2) || ref->intra ||
             ref->coded_mi_cols != current_mi_cols || ref->coded_mi_rows != current_mi_rows) {
            continue;
         }
         mv_read[temporal_count] = aux_mv_offset(&cap, (uint32_t)active_index[r]);
         mv_read_aux[temporal_count] = true;
         temporal_types[temporal_count] = r + 1;
         for (uint32_t j = 0; j < NV_AV1_REFS_PER_FRAME; ++j) {
            int32_t ref_distance = relative_distance(ref->order_hint, ref->ref_hints[j], bits);
            desc.mfmv_offset[temporal_count][j] = (int16_t)ref_distance;
            desc.mfmv_side[temporal_count][j] = ref_distance < 0;
         }
         backward += r >= BWDREF;
         ++temporal_count;
      }
   }
   desc.use_temporal0_mvs = temporal_count > 0;
   desc.use_temporal1_mvs = temporal_count > 1;
   desc.use_temporal2_mvs = temporal_count > 2;
   desc.mf1_type = temporal_types[0];
   desc.mf2_type = temporal_types[1];
   desc.mf3_type = temporal_types[2];
   desc.prevsegid_flag = !pic->frame_is_intra && desc.segment_enabled && prev_map;

   memset(mem, 0, SETUP_BYTES);
   memcpy(mem, &desc, sizeof desc);
   if (features->extended_setup) {
      mem[0x244] = (uint8_t)width_units(upscaled_width);
   }
   AV1TileInfo_OLD* tiles = (void*)(mem + TILE_OFFSET);
   uint32_t start = 0;
   for (uint32_t i = 0; i < pic->tile_count; ++i) {
      uint32_t end = pic->tile_end[i];
      if (end < start) {
         return -EINVAL;
      }
      tiles[i] = (AV1TileInfo_OLD){
          .width_in_sb = (uint8_t)pic->tile_width_sb[i],
          .height_in_sb = (uint8_t)pic->tile_height_sb[i],
          .tile_start_b0 = (uint8_t)start,
          .tile_start_b1 = (uint8_t)(start >> 8),
          .tile_start_b2 = (uint8_t)(start >> 16),
          .tile_start_b3 = (uint8_t)(start >> 24),
          .tile_end_b0 = (uint8_t)end,
          .tile_end_b1 = (uint8_t)(end >> 8),
          .tile_end_b2 = (uint8_t)(end >> 16),
          .tile_end_b3 = (uint8_t)(end >> 24),
      };
      start = end;
   }
   if (start != stream->size) {
      return -EINVAL;
   }
   for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      memcpy(mem + GLOBAL_MODEL_OFFSET + i * 32, pic->global_model[i], 32);
   }
   memset(mem + FILM_GRAIN_OFFSET, 0, STATUS_OFFSET - FILM_GRAIN_OFFSET);
   if (grain) {
      memcpy(mem + FILM_GRAIN_OFFSET, &pic->grain_memory, sizeof pic->grain_memory);
   }
   memset(mem + sl.stream, 0, sl.stream_size);
   memcpy(mem + sl.stream, stream->data, stream->size);
   __asm__ volatile("sfence" ::: "memory");

   uint64_t mem_va = workspace->gpu.va, aux_va = dec->aux->gpu.va;
   uint64_t target = bindings->target.va;
   uint64_t display = grain ? bindings->display.va : target;
   const nv_plane* display_uv = grain ? &bindings->display.layout->planes[1] : uv;
   uint64_t refs[NV_AV1_REFS_PER_FRAME];
   uint64_t ref_sizes[NV_AV1_REFS_PER_FRAME];
   uint64_t ref_uv[NV_AV1_REFS_PER_FRAME];
   for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      if (pic->frame_is_intra) {
         refs[i] = target;
         ref_sizes[i] = layout->allocation_size;
         ref_uv[i] = uv->offset;
      } else {
         uint32_t slot = pic->ref_frame_idx[i];
         const nv_image_view* view = &bindings->refs[slot];
         refs[i] = view->va;
         ref_sizes[i] = view->size;
         ref_uv[i] = ref_uv_offsets[i];
      }
   }
   uint64_t addresses = mem_va | aux_va | target | (target + uv->offset) | uv->offset;
   if (grain) {
      addresses |= display | (display + display_uv->offset) | display_uv->offset;
   }
   for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      addresses |= refs[i] | (refs[i] + ref_uv[i]) | ref_uv[i];
   }
   if ((addresses & (UNIT - 1)) || (addresses >> 40) || ((mem_va + sl.total - 1) >> 40) ||
       ((aux_va + cap.total - 1) >> 40) || ((target + layout->allocation_size - 1) >> 40) ||
       (grain && ((display + bindings->display.layout->allocation_size - 1) >> 40))) {
      return -EOVERFLOW;
   }
   for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME; ++i) {
      if (!ref_sizes[i] || ((refs[i] + ref_sizes[i] - 1) >> 40)) {
         return -EOVERFLOW;
      }
   }

   uint32_t control = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _AV1) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1) |
                      DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _TESTRUN_ENV, _PROD_RUN);
   uint32_t words[512];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, sizeof words / sizeof *words);
#define METHOD(method, value) rc = nvdec_method(&writer, (method), (value))
#define ADDRESS(method, va) rc = nvdec_address(&writer, (method), (va), features->wide_addresses)
#define PLANE_PAIR(n, va, off)                                                                   \
   do {                                                                                          \
      ADDRESS(NVC9B0_SET_PICTURE_LUMA_OFFSET##n, (va));                                         \
      if (!rc) {                                                                                 \
         ADDRESS(NVC9B0_SET_PICTURE_CHROMA_OFFSET##n, (va) + (off));                            \
      }                                                                                          \
   } while (0)
   rc = 0;
   METHOD(NVC9B0_SET_APPLICATION_ID, AV1_APPLICATION);
   if (!rc) METHOD(NVC9B0_SET_CONTROL_PARAMS, control);
   if (!rc) ADDRESS(NVC9B0_SET_DRV_PIC_SETUP_OFFSET, mem_va);
   if (!rc) ADDRESS(NVC9B0_SET_IN_BUF_BASE_OFFSET, mem_va + sl.stream);
   for (uint32_t i = 0; i < NV_AV1_REFS_PER_FRAME && !rc; ++i) {
      uint64_t va = refs[i];
      switch (i) {
         case 0: PLANE_PAIR(0, va, ref_uv[i]); break;
         case 1: PLANE_PAIR(1, va, ref_uv[i]); break;
         case 2: PLANE_PAIR(2, va, ref_uv[i]); break;
         case 3: PLANE_PAIR(3, va, ref_uv[i]); break;
         case 4: PLANE_PAIR(4, va, ref_uv[i]); break;
         case 5: PLANE_PAIR(5, va, ref_uv[i]); break;
         case 6: PLANE_PAIR(6, va, ref_uv[i]); break;
      }
   }
   if (!rc) ADDRESS(NVC9B0_SET_COLOC_DATA_OFFSET, mem_va + sl.dummy);
   if (!rc) ADDRESS(NVC9B0_SET_NVDEC_STATUS_OFFSET, mem_va + STATUS_OFFSET);
   if (!rc) METHOD(NVC9B0_SET_PICTURE_INDEX, 0);
   if (!rc) ADDRESS(NVC9B0_SET_TILE_SIZE_BUF_OFFSET, mem_va + TILE_OFFSET);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_GLOBAL_MODEL_BUF_OFFSET, mem_va + GLOBAL_MODEL_OFFSET);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_FILM_GRAIN_BUF_OFFSET, mem_va + FILM_GRAIN_OFFSET);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_SEGMENT_READ_BUF_OFFSET, prev_map ? aux_va + prev_seg_off : mem_va + sl.dummy);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_SEGMENT_WRITE_BUF_OFFSET, aux_va + own_seg);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_COL_MV0_READ_BUF_OFFSET, (mv_read_aux[0] ? aux_va : mem_va) + mv_read[0]);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_COL_MV1_READ_BUF_OFFSET, (mv_read_aux[1] ? aux_va : mem_va) + mv_read[1]);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_COL_MV2_READ_BUF_OFFSET, (mv_read_aux[2] ? aux_va : mem_va) + mv_read[2]);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_COL_MVWRITE_BUF_OFFSET, aux_va + own_mv);
   if (!rc) ADDRESS(NVC9B0_SET_FILTER_BUFFER_OFFSET, mem_va + sl.filter);
   if (!rc) ADDRESS(NVC9B0_SET_INTRA_TOP_BUF_OFFSET, mem_va + sl.intra_top);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_PROB_TAB_READ_BUF_OFFSET, mem_va + sl.cdf_read);
   if (!rc) ADDRESS(NVC9B0_AV1_SET_PROB_TAB_WRITE_BUF_OFFSET, (save_cdf ? aux_va : mem_va) + cdf_write_off);
   if (!rc && features->scratch_4dc) {
      ADDRESS(0x4dc, mem_va + sl.filter_unknown);
   }
   if (!rc) PLANE_PAIR(8, target, uv->offset);
   if (!rc && (features->always_set_display || grain)) {
      ADDRESS(NVC9B0_SET_DISPLAY_BUF_LUMA_OFFSET, display);
      if (!rc) ADDRESS(NVC9B0_SET_DISPLAY_BUF_CHROMA_OFFSET, display + display_uv->offset);
   }
   if (!rc) METHOD(NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE));
#undef PLANE_PAIR
#undef ADDRESS
#undef METHOD
   if (rc) {
      return rc;
   }
   uint32_t target_sequence = dec->sequence + 1;
   next.entries[own] = (av1_state_entry){
       .valid = true,
       .intra = pic->frame_is_intra,
       .has_segment_map = pic->setup.segment_enabled && (pic->setup.segment_update_map || prev_map),
       .sequence = target_sequence,
       .last_used = ++next.use_counter,
       .order_hint = pic->order_hint,
       .coded_mi_cols = current_mi_cols,
       .coded_mi_rows = current_mi_rows,
       .mv_size = al.mv_size,
       .seg_size = al.seg_size,
   };
   if (!pic->frame_is_intra) {
      memcpy(next.entries[own].ref_hints, active_hints, sizeof next.entries[own].ref_hints);
   }
   const nvdec_status_s* status = (const void*)(mem + STATUS_OFFSET);
   state_job->check = (nvdec_status_check){
       .status = status,
   };
   state_job->det = next;
   state_job->cdf_read_offset = sl.cdf_read;
   state_job->own_cdf_offset = own_cdf;
   state_job->primary_cdf_offset = primary ? aux_cdf_offset((uint32_t)primary_index) : 0;
   state_job->own_seg_offset = own_seg;
   state_job->primary_seg_offset = prev_map ? prev_seg_off : 0;
   state_job->seg_size = al.seg_size;
   state_job->primary_seg_size = primary ? primary->seg_size : 0;
   state_job->item.gate_value = target_sequence;
   state_job->default_cdf_category = default_cdf_category;
   state_job->has_primary_cdf = has_primary_cdf;
   state_job->prev_map = prev_map;
   state_job->segment_update_map = pic->setup.segment_update_map;
   nv_job* tail = nv_decoder_state_tail(dec);
   if (tail) {
      rc = nv_job_add_dependency(job, tail);
      if (rc) {
         return rc;
      }
      rc = nv_fence_copy(&state_job->item.wait_fence, &tail->decode_fence);
      if (rc) {
         return rc;
      }
   }
   job->next_state = &state_job->det;
   rc = nvdec_submit_with_host_gate(dec, &writer, bindings, job);
   if (!rc) {
      nv_decoder_state_tail_set(dec, job);
   }
   return rc;
}

const nv_decoder_ops nv_av1_nvdec_ops = {
   .name = "av1_nvdec",
   .codec = NV_DECODE_CODEC_AV1,
   .probe = nvdec_probe_nv12,
   .open = av1_nvdec_open,
   .plan = av1_nvdec_plan,
   .variable_reference_size = true,
   .reference_compatible = nv_decode_scaled_reference,
   .decode = av1_nvdec_decode,
   .retire = av1_nvdec_retire,
   .close = av1_nvdec_close,
   .job_queued = av1_nvdec_job_queued,
   .drain_worker = av1_nvdec_drain_worker,
};
