#include "mpeg2_mspdec.h"
#include "mspdec.h"

#include "../../common/msvld_stream.h"
#include "layout.h"
#include "video/mpeg2.h"
#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <classes/video/clc9b0.h>

enum {
   MSVLD_MPEG2_SETUP = 0x600,
   MSVLD_MPEG2_INTER = 0x604,
   MSVLD_MPEG2_RING = 0x608,
   MSVLD_MPEG2_RING_BYTES = 0x60c,
};

enum {
   MB_SIZE = 16,
   ADDRESS_UNIT = 256,
   MSVLD_MAX_SLICES = (1u << 13) - 1,
   MPEG2_CODEC = 1,
   MPEG2_INTRA = 1,
};

/* Split firmware ABI, matching the R470 setup at method 0x710. */
struct mpeg2_vp {
   uint16_t width_mb, height_mb;
   uint32_t pitch_y, pitch_uv;
   uint32_t y_top, y_bottom, y_frame, uv_top, uv_bottom, uv_frame;
   uint32_t bucket_size, ring_size;
   uint16_t layout, alternate_scan, second_field, structure, reserved[3], intra;
   uint32_t f_code[4], type, precision, q_scale, top_first, full_fwd, full_bwd;
   uint8_t intra_matrix[64], nonintra_matrix[64];
};
_Static_assert(sizeof(struct mpeg2_vp) == 0xe4, "MSPDEC MPEG-2 picture");

/* MSVLD reads the slice table relative to its stream parameters. Only
 * this relative offset is fixed. All method addresses use 256-byte units. */
struct mpeg2_input {
   _Alignas(ADDRESS_UNIT) uint8_t header[16];
   _Alignas(ADDRESS_UNIT) msvld_stream params;
   _Alignas(128) uint32_t slices[];
};
_Static_assert(offsetof(struct mpeg2_input, slices) == 0x180, "MSVLD slice table");

/* Keep the communication area and intermediate data at stable offsets
 * when only the compressed size or slice count changes. Each of the three
 * MSPDEC setup slots is one address unit in the R470 MPEG-2 path. */
struct mpeg2_shared {
   uint8_t comm[4096];
   _Alignas(ADDRESS_UNIT) struct mpeg2_vp vp;
   _Alignas(ADDRESS_UNIT) uint8_t inter[ADDRESS_UNIT];
   uint8_t status[ADDRESS_UNIT];
   uint8_t temp[ADDRESS_UNIT];
   uint8_t bucket[];
};

static uint64_t align_address(uint64_t bytes) {
   return (bytes + ADDRESS_UNIT - 1) & ~(uint64_t)(ADDRESS_UNIT - 1);
}

int32_t mpeg2_mspdec_layout(nv_dimensions coded, const nv_bitstream* stream, mpeg2_mspdec_workspace* out) {
   if (!coded.width || !coded.height || !stream->count || !stream->size) {
      return -EINVAL;
   }
   /* MSPPP packs both dimensions into bytes. Bound the products below
    * before rounding and narrowing them to firmware fields. */
   if (coded.width > UINT8_MAX * MB_SIZE || coded.height > UINT8_MAX * MB_SIZE || stream->count > MSVLD_MAX_SLICES || stream->size > UINT32_MAX) {
      return -E2BIG;
   }

   uint32_t width = (coded.width + MB_SIZE - 1) / MB_SIZE;
   uint32_t height = (coded.height + MB_SIZE - 1) / MB_SIZE;
   uint32_t table_bytes = (stream->count + 1) * sizeof *stream->offsets;
   mpeg2_mspdec_workspace w = {
       .width_mb = width,
       .height_mb = height,
       .parse_control = mspdec_parse_control(MPEG2_CODEC, stream->count),
       .bucket_bytes = 3 * width * ADDRESS_UNIT,
       .ring_bytes = mspdec_ring_bytes(width, height),
   };
   w.ring = offsetof(struct mpeg2_shared, bucket) + w.bucket_bytes;
   w.setup = w.ring + w.ring_bytes;
   w.stream = w.setup + align_address(offsetof(struct mpeg2_input, slices) + table_bytes);
   w.bytes = w.stream + align_address(stream->size);
   *out = w;
   return 0;
}

static int32_t mpeg2_mspdec_decode(nv_decoder* dec, const nv_picture* picture, const nv_bindings* bindings, nv_job* result) {
   const nv_picture_mpeg2* pic = (const nv_picture_mpeg2*)picture;
   const nv_layout* layout = bindings->target.layout;
   const nv_bitstream* stream = &pic->base.stream;
   nv_image_view fwd = bindings->refs[MPEG2_FORWARD];
   nv_image_view bwd = bindings->refs[MPEG2_BACKWARD];
   uint64_t dest = bindings->target.va;
   uint64_t forward = fwd.size ? fwd.va : dest;
   uint64_t backward = bwd.size ? bwd.va : forward;
   mpeg2_mspdec_workspace w;
   nv_dimensions coded = picture->coded;
   if (picture->part != NV_FRAME) {
      coded.height = (coded.height + 31u) & ~31u;
   }
   int32_t rc = mpeg2_mspdec_layout(coded, stream, &w);
   if (rc) {
      return rc;
   }
   nv_decoder_input* workspace = nv_decoder_acquire_input(dec, result, w.bytes);
   if (!workspace) {
      return -ENOMEM;
   }
   if ((workspace->gpu.va & (ADDRESS_UNIT - 1)) || (workspace->gpu.va + w.bytes - 1) >> 40) {
      return -EOVERFLOW;
   }
   uint8_t* mem = workspace->cpu.ptr;
   struct mpeg2_shared* shared = workspace->cpu.ptr;
   /* Recycled MSVLD/MSPDEC communication data caused stale predicted
    * fields on GK104 even with MSVLD_RESET_COMM set. */
   memset(shared->comm, 0, sizeof shared->comm);
   memset(shared->status, 0, sizeof shared->status);
   struct mpeg2_input* input = (void*)(mem + w.setup);
   memset(input, 0, w.stream - w.setup);
   input->params = msvld_contiguous_stream(stream->size);
   memcpy(input->slices, stream->offsets, (stream->count + 1) * sizeof *stream->offsets);
   memcpy(mem + w.stream, stream->data, stream->size);

   nvdec_mpeg2_pic_s header = pic->setup;
   const nv_plane *luma = &layout->planes[0], *chroma = &layout->planes[1];
   /* One field tile covers 16 bytes by 16 lines, in 256-byte address units. */
   uint32_t y_field = luma->pitch * luma->padded_rows / (2 * ADDRESS_UNIT);
   uint32_t uv_field = chroma->pitch * chroma->padded_rows / (2 * ADDRESS_UNIT);
   header.FrameWidth = w.width_mb * MB_SIZE;
   header.FrameHeight = w.height_mb * MB_SIZE;
   header.tileFormat = 0;
   enum { start = offsetof(nvdec_mpeg2_pic_s, FrameWidth) };
   _Static_assert(offsetof(nvdec_mpeg2_pic_s, f_code) == start + 12, "MSVLD header");
   memcpy(input->header, (const uint8_t*)&header + start, sizeof input->header);
   const nvdec_mpeg2_pic_s* p = &pic->setup;
   struct mpeg2_vp vp = {
       .width_mb = w.width_mb,
       .height_mb = w.height_mb,
       .pitch_y = luma->pitch,
       .pitch_uv = chroma->pitch,
       .y_bottom = y_field,
       .uv_top = 2 * y_field,
       .uv_bottom = 2 * y_field + uv_field,
       .uv_frame = 2 * y_field,
       .bucket_size = w.bucket_bytes / ADDRESS_UNIT,
       .ring_size = w.ring_bytes / ADDRESS_UNIT,
       .alternate_scan = p->alternate_scan,
       .second_field = p->secondfield,
       .structure = p->picture_structure,
       .intra = p->picture_coding_type == MPEG2_INTRA,
       .type = p->picture_coding_type,
       .precision = p->intra_dc_precision,
       .q_scale = p->q_scale_type,
       .top_first = p->top_field_first,
   };
   for (uint32_t i = 0; i < 4; ++i) {
      vp.f_code[i] = p->f_code[i];
   }
   memcpy(vp.intra_matrix, p->quant_mat_8x8intra, sizeof vp.intra_matrix);
   memcpy(vp.nonintra_matrix, p->quant_mat_8x8nonintra, sizeof vp.nonintra_matrix);
   shared->vp = vp;

   const mspdec_config config = {
       .presentation_app = MSPPP_APPLICATION,
       .application = NVC9B0_SET_APPLICATION_ID_ID_MPEG12,
       .codec = MPEG2_CODEC,
       .parse_control = w.parse_control,
       .params = w.setup + offsetof(struct mpeg2_input, params),
       .stream = w.stream,
       .ring = w.ring,
       .comm = offsetof(struct mpeg2_shared, comm),
       .vp = offsetof(struct mpeg2_shared, vp),
       .inter = offsetof(struct mpeg2_shared, inter),
       .status = offsetof(struct mpeg2_shared, status),
       .bucket = offsetof(struct mpeg2_shared, bucket),
       .temp = workspace->gpu.va + offsetof(struct mpeg2_shared, temp),
   };
   mspdec_job job;
   rc = mspdec_begin(dec, bindings, &config, workspace, &job);
   if (rc) {
      return rc;
   }
   uint64_t base = workspace->gpu.va;
   mspdec_address(&job.parse, MSVLD_MPEG2_SETUP, base + w.setup);
   mspdec_address(&job.parse, MSVLD_MPEG2_INTER, base + config.inter);
   mspdec_address(&job.parse, MSVLD_MPEG2_RING, base + w.ring);
   mspdec_write(&job.parse, MSVLD_MPEG2_RING_BYTES, w.ring_bytes);
   mspdec_bind_pictures(&job.reconstruct, dest, forward, backward);
   return mspdec_submit(dec, &job, result);
}

const nv_decoder_ops nv_mpeg2_mspdec_ops = {
    .name = "mpeg2_mspdec",
    .codec = NV_DECODE_CODEC_MPEG2,
    .probe = mspdec_probe,
    .open = mspdec_open,
    .plan = mspdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = mpeg2_mspdec_decode,
    .close = nv_decoder_release,
};
