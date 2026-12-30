#include "mpeg4_mspdec.h"
#include "layout.h"
#include "mspdec.h"
#include "video/mpeg4.h"
#include "../../common/msvld_stream.h"
#include "../../common/msvld_mpeg4.h"

#include <classes/video/clc9b0.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

enum {
    MSVLD_MPEG4_SETUP = 0xe00,
    MSVLD_MPEG4_INTER = 0xe04,
    MSVLD_MPEG4_RING = 0xe08,
    MSVLD_MPEG4_RING_BYTES = 0xe0c,
    MSVLD_MPEG4_BUCKET = 0xe10,
    MSVLD_MPEG4_BUCKET_BYTES = 0xe14,
};

enum { UNIT = 256, MPEG4_CODEC = 4 };

struct mpeg4_input {
    uint8_t comm[4096];
    _Alignas(UNIT) struct mpeg4_vp vp;
    _Alignas(UNIT) uint8_t inter[3 * UNIT];
    uint8_t status[UNIT];
    _Alignas(UNIT) struct mpeg4_bsp header;
    _Alignas(UNIT) msvld_stream params;
    _Alignas(UNIT) uint8_t bucket[];
};

static int32_t mpeg4_mspdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* result) {
   const nv_picture_mpeg4* pic = (const nv_picture_mpeg4*)picture;
   const nvdec_mpeg4_pic_s* p = &pic->setup;
   const nv_bitstream* stream = &picture->stream;
   uint32_t width = (picture->coded.width + 15) / 16;
   uint32_t height = (picture->coded.height + 15) / 16;
   if (!width || !height || width > 255 || height > 255 || stream->count != 1 || !stream->size || stream->size > UINT32_MAX) {
      return -EINVAL;
   }

   /* The 40x23 MB capture has 0x5a000 bytes and 0x2d0 units in
    * the two VP fields. Reserve both regions across input growth. */
   uint32_t blocks = width * ((height + 1) & ~1u);
   uint32_t coloc = (192 * blocks + UNIT - 1) / UNIT;
   uint32_t temp_bytes = 2 * coloc * UNIT;
   uint32_t ring_bytes = mspdec_ring_bytes(width, height);
   uint32_t bucket = offsetof(struct mpeg4_input, bucket);
   /* R470 libnvcuvid 0x1dc10 uses a fixed MSVLD bucket followed
    * by three units of MSPDEC history per macroblock column. */
   const uint32_t bucket_bytes = 1024;
   uint32_t ring = bucket + bucket_bytes + 3 * width * UNIT;
   uint32_t input = ring + ring_bytes;
   uint64_t aux_bytes = temp_bytes + (uint64_t)coloc * UNIT;
   if (nv_decoder_aux_growth_blocked(dec, picture, aux_bytes)) {
      return -EINVAL;
   }
   int32_t rc = nv_decoder_reserve_aux(dec, aux_bytes);
   if (rc) {
      return rc;
   }
   nv_decoder_aux_pin(dec, result);
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, result, input + (uint64_t)stream->size);
   if (!workspace) {
      return -ENOMEM;
   }

   struct mpeg4_input* data = workspace->cpu.ptr;
   memset(data, 0, bucket);
   data->header = (struct mpeg4_bsp){
       .width = width * 16,
       .height = height * 16,
       .vop_time_increment_bits = p->vop_time_increment_bitcount,
       .interlaced = p->interlaced,
       .resync_marker_disable = p->resync_marker_disable,
   };
   data->params = msvld_contiguous_stream(stream->size);
   memcpy((uint8_t*)data + input, stream->data, stream->size);

   const nv_plane* y = &bindings->target.layout->planes[0];
   const nv_plane* uv = &bindings->target.layout->planes[1];
   uint32_t uv_top = uv->offset / UNIT;
   data->vp = (struct mpeg4_vp){
       .bucket_size = 3 * width,
       .unknown1 = temp_bytes,
       .unknown2 = coloc,
       .ring_size = ring_bytes / UNIT,
       .stride1 = y->pitch,
       .stride2 = uv->pitch,
       .ofs = {0, uv_top / 2, 0, uv_top, uv_top + uv->pitch * uv->padded_rows / (2 * UNIT), uv_top},
       .width = data->header.width,
       .height = data->header.height,
       .trd = {p->trd[0], p->trd[1]},
       .trb = {p->trb[0], p->trb[1]},
       .fcode_forward = p->vop_fcode_forward,
       .fcode_backward = p->vop_fcode_backward,
       .interlaced = p->interlaced,
       .quant_type = p->quant_type,
       .quarter_sample = p->quarter_sample,
       .ptype = p->ptype,
       .rnd = p->rnd,
       .alternate_scan = p->alternate_vertical_scan_flag,
       .top_field = p->top_field_flag,
   };
   memcpy(data->vp.intra, p->intra_quant_mat, sizeof data->vp.intra);
   memcpy(data->vp.nonintra, p->nonintra_quant_mat, sizeof data->vp.nonintra);

   nv_image_view past = bindings->refs[MPEG4_FORWARD];
   nv_image_view future = bindings->refs[MPEG4_BACKWARD];
   uint64_t forward = past.size ? past.va : bindings->target.va;
   const mspdec_config config = {
       .presentation_app = MSPPP_APPLICATION,
       .application = NVC9B0_SET_APPLICATION_ID_ID_MPEG4,
       .codec = MPEG4_CODEC,
       .parse_control = mspdec_parse_control(MPEG4_CODEC, stream->count),
       .params = offsetof(struct mpeg4_input, params),
       .stream = input,
       .ring = ring,
       .comm = offsetof(struct mpeg4_input, comm),
       .vp = offsetof(struct mpeg4_input, vp),
       .inter = offsetof(struct mpeg4_input, inter),
       .status = offsetof(struct mpeg4_input, status),
       .bucket = bucket + bucket_bytes,
       .temp = dec->aux->gpu.va,
   };
   mspdec_job job;
   rc = mspdec_begin(dec, bindings, &config, workspace, &job);
   if (rc) {
      return rc;
   }
   uint64_t base = workspace->gpu.va;
   mspdec_address(&job.parse, MSVLD_MPEG4_SETUP, base + offsetof(struct mpeg4_input, header));
   mspdec_address(&job.parse, MSVLD_MPEG4_INTER, base + config.inter);
   mspdec_address(&job.parse, MSVLD_MPEG4_RING, base + ring);
   mspdec_write(&job.parse, MSVLD_MPEG4_RING_BYTES, ring_bytes);
   mspdec_address(&job.parse, MSVLD_MPEG4_BUCKET, base + bucket);
   mspdec_write(&job.parse, MSVLD_MPEG4_BUCKET_BYTES, bucket_bytes);
   mspdec_bind_pictures(&job.reconstruct, bindings->target.va, forward, future.size ? future.va : bindings->target.va);
   return mspdec_submit(dec, &job, result);
}

const nv_decoder_ops nv_mpeg4_mspdec_ops = {
    .name = "mpeg4_mspdec",
    .codec = NV_DECODE_CODEC_MPEG4,
    .probe = mspdec_probe,
    .open = mspdec_open,
    .plan = mspdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = mpeg4_mspdec_decode,
    .close = nv_decoder_release,
};
