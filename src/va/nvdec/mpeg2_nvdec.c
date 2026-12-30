#include "mpeg2_nvdec.h"
#include "nvdec.h"

#include "layout.h"
#include "video/mpeg2.h"
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <classes/video/clc9b0.h>

_Static_assert(sizeof(nvdec_mpeg2_pic_s) == 0x158, "MPEG-2 descriptor ABI");

static int32_t mpeg2_nvdec_open(nv_decoder* dec) {
   return nvdec_open(dec, NVC9B0_SET_APPLICATION_ID_ID_MPEG12);
}

static int32_t mpeg2_nvdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* job) {
   const nv_picture_mpeg2* pic = (const nv_picture_mpeg2*)picture;
   const nv_layout* layout = bindings->target.layout;
   const nv_bitstream* stream = &pic->base.stream;
   /* All three input addresses are expressed in 256-byte units. */
   const size_t table = 0x200;
   size_t table_bytes = (stream->count + 1) * sizeof *stream->offsets;
   uint64_t input = (table + table_bytes + 255ull) & ~255ull;
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, job, input + stream->size);
   if (!workspace) {
      return -ENOMEM;
   }
   nv_image_view fwd = bindings->refs[MPEG2_FORWARD];
   nv_image_view bwd = bindings->refs[MPEG2_BACKWARD];
   uint64_t dest = bindings->target.va;
   uint64_t forward = fwd.size ? fwd.va : dest;
   uint64_t backward = bwd.size ? bwd.va : forward;
   uint64_t setup = workspace->gpu.va;
   uint64_t addresses = dest | forward | backward | setup | (setup + input);
   if ((addresses >> 40) || (addresses & 255)) {
      return -EOVERFLOW;
   }

   const nv_plane *y = &layout->planes[0], *uv = &layout->planes[1];
   int32_t rc = 0;
   nvdec_mpeg2_pic_s* p = workspace->cpu.ptr;
   *p = pic->setup;
   p->tileFormat = 1; /* KBL */
   p->gob_height = (uint8_t)(layout->gob_height - 1);
   p->PicWidthInMbs = (picture->coded.width + 15) / 16;
   p->FrameHeightInMbs = picture->part == NV_FRAME ? (picture->coded.height + 15) / 16 : 2 * ((picture->coded.height + 31) / 32);
   p->pitch_luma = y->pitch;
   p->pitch_chroma = uv->pitch;
   p->luma_bot_offset = (y->pitch * y->padded_rows / 2) >> 8;
   p->chroma_top_offset = uv->offset >> 8;
   p->chroma_frame_offset = p->chroma_top_offset;
   p->chroma_bot_offset = (uv->offset + uv->pitch * uv->padded_rows / 2) >> 8;
   memcpy((uint8_t*)p + table, stream->offsets, table_bytes);
   memcpy((uint8_t*)p + input, stream->data, stream->size);

   const uint32_t control = DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _MPEG2) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
                            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) | DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERROR_FRM_IDX, 1) |
                            DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1);
   const struct {
      uint32_t method, value;
   } commands[] = {
       {NVC9B0_SET_CONTROL_PARAMS, control},
       {NVC9B0_SET_IN_BUF_BASE_OFFSET, (setup + input) >> 8},
       {NVC9B0_SET_DRV_PIC_SETUP_OFFSET, setup >> 8},
       {NVC9B0_SET_SLICE_OFFSETS_BUF_OFFSET, (setup + table) >> 8},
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
   return nvdec_submit(dec, &writer, bindings, job);
}

const nv_decoder_ops nv_mpeg2_nvdec_ops = {
    .name = "mpeg2_nvdec",
    .codec = NV_DECODE_CODEC_MPEG2,
    .probe = nvdec_probe_nv12,
    .open = mpeg2_nvdec_open,
    .plan = nvdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = mpeg2_nvdec_decode,
    .close = nv_decoder_release,
};
