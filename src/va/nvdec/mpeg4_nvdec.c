#include "mpeg4_nvdec.h"
#include "nvdec.h"

#include "layout.h"
#include "video/mpeg4.h"
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <classes/video/clc9b0.h>

_Static_assert(sizeof(nvdec_mpeg4_pic_s) == 368, "MPEG-4 descriptor ABI");

static int32_t mpeg4_nvdec_open(nv_decoder* dec) {
   return nvdec_open(dec, NVC9B0_SET_APPLICATION_ID_ID_MPEG4);
}

typedef struct mpeg4_nvdec_job {
   nvdec_status_check check;
} mpeg4_nvdec_job;

static int32_t mpeg4_nvdec_retire(nv_decoder* dec, nv_job* job) {
   (void)dec;
   const mpeg4_nvdec_job* state = job->backend;
   return state ? nvdec_check_status(&state->check) : -EINVAL;
}

static int32_t mpeg4_nvdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* job) {
   const nv_picture_mpeg4* pic = (const nv_picture_mpeg4*)picture;
   const nv_layout* layout = bindings->target.layout;
   const nv_bitstream* stream = &pic->base.stream;
   uint32_t width = (picture->coded.width + 15) / 16;
   uint32_t height = (picture->coded.height + 15) / 16;
   /* Preserve the co-located motion data across input buffer growth.
    * Allow a full 256-byte unit per MB, including a padded final row. */
   enum { scratch = 1024, status_offset = 512, input = 1024 };
   uint32_t history_units = 3 * width;
   uint32_t coloc = scratch + history_units * 256;
   uint64_t aux_bytes = coloc + 256ull * width * ((height + 1) & ~1u);
   if (nv_decoder_aux_growth_blocked(dec, picture, aux_bytes)) {
      return -EINVAL;
   }
   int32_t rc = nv_decoder_reserve_aux(dec, aux_bytes);
   if (rc) {
      return rc;
   }
   nv_decoder_aux_pin(dec, job);
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, job, input + (uint64_t)stream->size);
   if (!workspace) {
      return -ENOMEM;
   }
   nv_image_view fwd = bindings->refs[MPEG4_FORWARD];
   nv_image_view bwd = bindings->refs[MPEG4_BACKWARD];
   uint64_t dest = bindings->target.va;
   uint64_t forward = fwd.size ? fwd.va : dest;
   uint64_t backward = bwd.size ? bwd.va : dest;
   uint64_t setup = workspace->gpu.va;
   uint64_t addresses = dec->aux->gpu.va | dest | forward | backward | setup | (setup + input);
   if (((dec->aux->gpu.va + dec->aux->size - 1) >> 40) || (addresses >> 40) || (addresses & 255)) {
      return -EOVERFLOW;
   }

   const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
   nvdec_mpeg4_pic_s* p = workspace->cpu.ptr;
   *p = pic->setup;
   p->tileFormat = 1; /* KBL */
   p->gob_height = (uint8_t)(layout->gob_height - 1);
   bool b_vop = pic->setup.ptype == MPEG4_B;
   p->scratch_pic_buffer_size = scratch;
   p->HistBufferSize = history_units;
   p->FrameStride[0] = y->pitch;
   p->FrameStride[1] = uv->pitch;
   p->luma_bot_offset = (y->pitch * y->padded_rows / 2) >> 8;
   p->chroma_top_offset = uv->offset >> 8;
   p->chroma_frame_offset = p->chroma_top_offset;
   p->chroma_bot_offset = (uv->offset + uv->pitch * uv->padded_rows / 2) >> 8;
   nvdec_status_s* status = (void*)((uint8_t*)p + status_offset);
   memset(status, 0, sizeof *status);
   memcpy((uint8_t*)p + input, stream->data, stream->size);

   const uint32_t control = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _MPEG4) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
                            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1);
   const struct {
      uint32_t method, value;
   } commands[] = {
       {NVC9B0_SET_CONTROL_PARAMS, control},
       {NVC9B0_SET_IN_BUF_BASE_OFFSET, (setup + input) >> 8},
       {NVC9B0_SET_DRV_PIC_SETUP_OFFSET, setup >> 8},
       {NVC9B0_SET_PIC_SCRATCH_BUF_OFFSET, dec->aux->gpu.va >> 8},
       {NVC9B0_SET_HISTORY_OFFSET, (dec->aux->gpu.va + scratch) >> 8},
       {NVC9B0_SET_COLOC_DATA_OFFSET, (dec->aux->gpu.va + coloc) >> 8},
       {NVC9B0_SET_NVDEC_STATUS_OFFSET, (setup + status_offset) >> 8},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET0, dest >> 8},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET0, dest >> 8},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET1, forward >> 8},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET1, forward >> 8},
       {NVC9B0_SET_PICTURE_LUMA_OFFSET2, backward >> 8},
       {NVC9B0_SET_PICTURE_CHROMA_OFFSET2, backward >> 8},
       {NVC9B0_SET_PICTURE_INDEX, dec->sequence + 1},
       {NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE)},
   };
   enum { count = sizeof commands / sizeof *commands };
   uint32_t words[2 * count];
   nv_cmd_writer writer;
   channel_writer_init(&writer, words, 2 * count);
   for (uint32_t i = 0; i < count; ++i) {
      rc = nvdec_method(&writer, commands[i].method, commands[i].value);
      if (rc) {
         return rc;
      }
   }
   mpeg4_nvdec_job* state = calloc(1, sizeof *state);
   if (!state) {
      return -ENOMEM;
   }
   state->check = (nvdec_status_check){
       .status = status,
       .expected = width * height,
       .check_expected = true,
       .allow_error8 = b_vop,
   };
   job->backend = state;
   return nvdec_submit(dec, &writer, bindings, job);
}

const nv_decoder_ops nv_mpeg4_nvdec_ops = {
    .name = "mpeg4_nvdec",
    .codec = NV_DECODE_CODEC_MPEG4,
    .probe = nvdec_probe_nv12,
    .open = mpeg4_nvdec_open,
    .plan = nvdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = mpeg4_nvdec_decode,
    .retire = mpeg4_nvdec_retire,
    .close = nv_decoder_release,
};
