#include "vp8_nvdec.h"
#include "vp8_probs.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <classes/video/clc9b0.h>

#include "layout.h"
#include "nvdec.h"
#include "video/vp8.h"

_Static_assert(sizeof(nvdec_vp8_pic_s) == 0xc0, "VP8 descriptor ABI");

enum {
   UNIT = 256,
   HISTORY = 0x4b00,
   MAX_WIDTH = 4096,
   MAX_HISTORY_UNITS = MAX_WIDTH / 8,
   CONTEXT_BYTES = HISTORY + MAX_HISTORY_UNITS * UNIT,
   GPTIMER_CYCLES = 0x04d3f640,
};

/* CFB0 places coefficient, mode and motion-vector probabilities in padded records. */
struct vp8_probabilities {
   uint8_t coefficients[4][8][3][12];
   uint8_t y_mode[4], uv_mode[4];
   uint8_t motion[2][20];
};

_Static_assert(sizeof(struct vp8_probabilities) == 0x4b0, "VP8 probability table size");
_Static_assert(HISTORY + MAX_HISTORY_UNITS * UNIT == CONTEXT_BYTES, "VP8 context size");

static uint64_t align_unit(uint64_t bytes) {
   return (bytes + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

static int32_t initialize_context(nv_decoder* dec) {
   rm_cpu_mapping map = {0};
   int32_t rc = rm_memory_cpu_map(dec->aux->memory, 0, CONTEXT_BYTES, &map);
   if (rc) {
      return rc;
   }
   memset(map.ptr, 0, CONTEXT_BYTES);
   struct vp8_probabilities* table = map.ptr;
   for (uint32_t type = 0; type < 4; ++type) {
      for (uint32_t band = 0; band < 8; ++band) {
         for (uint32_t ctx = 0; ctx < 3; ++ctx) {
            memcpy(table->coefficients[type][band][ctx], vp8_default_token_probs[type][band][ctx], sizeof table->coefficients[type][band][ctx] - 1);
         }
      }
   }
   memcpy(table->y_mode, vp8_default_y_mode_probs, sizeof table->y_mode);
   memcpy(table->uv_mode, vp8_default_uv_mode_probs, sizeof vp8_default_uv_mode_probs);
   for (uint32_t axis = 0; axis < 2; ++axis) {
      memcpy(table->motion[axis], vp8_default_mv_probs[axis], sizeof vp8_default_mv_probs[axis]);
   }
   __asm__ volatile("sfence" ::: "memory");
   rm_memory_cpu_unmap(dec->aux->memory, &map);
   return 0;
}

static int32_t vp8_nvdec_open(nv_decoder* dec) {
   int32_t rc = nvdec_open(dec, NVC9B0_SET_APPLICATION_ID_ID_VP8);
   if (rc) {
      return rc;
   }
   rc = nv_decoder_reserve_aux(dec, CONTEXT_BYTES);
   if (rc) {
      return rc;
   }
   return initialize_context(dec);
}

typedef struct vp8_nvdec_job {
   nvdec_status_check check;
} vp8_nvdec_job;

static int32_t vp8_nvdec_retire(nv_decoder* dec, nv_job* job) {
   (void)dec;
   const vp8_nvdec_job* state = job->backend;
   if (!state || !state->check.status) {
      return -EINVAL;
   }
   const nvdec_status_s* s = state->check.status;
   uint32_t expected = state->check.expected;
   if (s->slice_header_error_code || !s->mbs_correctly_decoded || s->mbs_correctly_decoded > expected ||
       s->mbs_in_error != expected - s->mbs_correctly_decoded) {
      return -EIO;
   }
   if (!s->error_status) {
      return s->mbs_in_error ? -EIO : 0;
   }
   /* Token partition loss stops the firmware at the damaged macroblock row.
    * Status 40 counts the concealed macroblocks in mbs_in_error; status 42
    * reports every macroblock as decoded with no error count. libnvcuvid
    * returns these pictures to the client and resumes at the next keyframe. */
   return s->error_status == 40 || s->error_status == 42 ? 0 : -EIO;
}

static int32_t vp8_nvdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* job) {
   const nv_picture_vp8* pic = (const nv_picture_vp8*)picture;
   const nv_bitstream* stream = &picture->stream;
   if (dec->aux->size < CONTEXT_BYTES || !stream->size) {
      return -EINVAL;
   }
   uint64_t status_offset = align_unit(sizeof pic->setup);
   uint64_t input = status_offset + align_unit(sizeof(nvdec_status_s));
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, job, input + stream->size);
   if (!workspace) {
      return -ENOMEM;
   }
   nv_decoder_aux_pin(dec, job);

   bool key = pic->setup.keyFrame != 0;
   uint64_t dest = bindings->target.va;
   nv_image_view golden = bindings->refs[VP8_REF_GOLDEN];
   nv_image_view alt = bindings->refs[VP8_REF_ALTREF];
   nv_image_view last = bindings->refs[VP8_REF_LAST];
   if (!key && (!golden.size || !alt.size || !last.size)) {
      return -EINVAL;
   }
   uint64_t golden_va = key ? dest : golden.va;
   uint64_t alt_va = key ? dest : alt.va;
   uint64_t last_va = key ? dest : last.va;
   const nv_plane* y = &bindings->target.layout->planes[0];
   const nv_plane* uv = &bindings->target.layout->planes[1];
   uint64_t base = workspace->gpu.va, aux = dec->aux->gpu.va;
   uint64_t surfaces = dest | golden_va | alt_va | last_va;
   uint64_t chroma_surfaces = (dest + uv->offset) | (golden_va + uv->offset) | (alt_va + uv->offset) | (last_va + uv->offset);
   if (((base | aux | surfaces | uv->offset) & (UNIT - 1)) || (y->pitch & 15) || (uv->pitch != y->pitch) ||
       ((base + input + stream->size - 1) | (aux + CONTEXT_BYTES - 1) | surfaces | chroma_surfaces) >> 40) {
      return -EOVERFLOW;
   }

   nvdec_vp8_pic_s* p = workspace->cpu.ptr;
   *p = pic->setup;
   p->gptimer_timeout_value = GPTIMER_CYCLES;
   p->tileFormat = 1; /* KBL */
   p->gob_height = (uint8_t)(bindings->target.layout->gob_height - 1);
   uint32_t hist_units = p->FrameWidth / 8;
   if (!hist_units || hist_units > MAX_HISTORY_UNITS) {
      return -EINVAL;
   }
   p->HistBufferSize = hist_units;
   p->VLDBufferSize = (uint32_t)stream->size;
   p->FrameStride[0] = y->pitch / 16;
   p->FrameStride[1] = uv->pitch / 16;
   p->luma_bot_offset = y->pitch * y->padded_rows / (2 * UNIT);
   p->chroma_bot_offset = uv->pitch * uv->padded_rows / (2 * UNIT);
   /* VP8 binds the chroma plane by address, so its descriptor offsets stay zero. */
   p->luma_top_offset = 0;
   p->luma_frame_offset = 0;
   p->chroma_top_offset = 0;
   p->chroma_frame_offset = 0;
   p->current_output_memory_layout = 0;
   memset(p->output_memory_layout, 0, sizeof p->output_memory_layout);

   uint8_t* mem = workspace->cpu.ptr;
   nvdec_status_s* status = (void*)(mem + status_offset);
   memset(status, 0, sizeof *status);
   memcpy(mem + input, stream->data, stream->size);

   uint32_t control = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _VP8) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _EVENT_TRACE_LOGGING_ON, 1) | DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _TESTRUN_ENV, _PROD_RUN) |
                      DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERROR_FRM_IDX, key ? VP8_CURR_FRAME_SFC : VP8_GOLDEN_FRAME_SFC);
   const struct {
      uint32_t method, value;
   } commands[] = {
       {NVC9B0_SET_CONTROL_PARAMS, control},
       {NVC9B0_SET_DRV_PIC_SETUP_OFFSET, base / UNIT},
       {NVC9B0_SET_IN_BUF_BASE_OFFSET, (base + input) / UNIT},
       {NVC9B0_SET_HISTORY_OFFSET, (aux + HISTORY) / UNIT},
       {NVC9B0_VP8_SET_PROB_DATA_OFFSET, aux / UNIT},
       {NVC9B0_SET_NVDEC_STATUS_OFFSET, (base + status_offset) / UNIT},
       {NVC9B0_SET_PICTURE_INDEX, dec->sequence + 1},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET0, golden_va / UNIT},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET0, (golden_va + uv->offset) / UNIT},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET1, alt_va / UNIT},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET1, (alt_va + uv->offset) / UNIT},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET2, last_va / UNIT},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET2, (last_va + uv->offset) / UNIT},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET3, dest / UNIT},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET3, (dest + uv->offset) / UNIT},
       {NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE)},
   };
   enum { count = sizeof commands / sizeof *commands };
   uint32_t words[2 * count];
   int32_t rc = 0;
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, 2 * count);
   for (uint32_t i = 0; i < count; ++i) {
      rc = nvdec_method(&writer, commands[i].method, commands[i].value);
      if (rc) {
         return rc;
      }
   }
   vp8_nvdec_job* state = calloc(1, sizeof *state);
   if (!state) {
      return -ENOMEM;
   }
   uint32_t width = (picture->coded.width + 15) / 16;
   uint32_t height = (picture->coded.height + 15) / 16;
   state->check = (nvdec_status_check){
       .status = status,
       .expected = width * height,
       .check_expected = true,
   };
   job->backend = state;
   return nvdec_submit(dec, &writer, bindings, job);
}

const nv_decoder_ops nv_vp8_nvdec_ops = {
    .name = "vp8_nvdec",
    .codec = NV_DECODE_CODEC_VP8,
    .probe = nvdec_probe_nv12,
    .open = vp8_nvdec_open,
    .plan = nvdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = vp8_nvdec_decode,
    .retire = vp8_nvdec_retire,
    .close = nv_decoder_release,
};
