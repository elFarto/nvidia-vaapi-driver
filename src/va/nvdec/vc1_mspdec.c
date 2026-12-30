#include "vc1_mspdec.h"
#include "layout.h"
#include "mspdec.h"
#include "video/vc1.h"
#include "../../common/msvld_stream.h"
#include "../../common/msvld_vc1.h"

#include <classes/video/clc9b0.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

enum {
    MSVLD_VC1_SETUP = 0x500,
    MSVLD_VC1_INTER = 0x504,
    MSVLD_VC1_RING = 0x508,
    MSVLD_VC1_RING_BYTES = 0x50c,
    MSVLD_VC1_BUCKET = 0x510,
    MSVLD_VC1_BUCKET_BYTES = 0x514,
    MSPPP_SETUP = 0x400,
    MSPPP_VC1_RANGE_MAP = 0x500,
    MSPPP_COMM = 0x73c,
};

enum { UNIT = 256, VC1_CODEC = 2 };

/* The slice table starts 128 bytes after MSVLD_STREAM_PARAMS. */
struct vc1_input {
    uint8_t comm[4096];
    _Alignas(UNIT) struct vc1_vp vp;
    _Alignas(UNIT) uint8_t inter[3 * UNIT];
    uint8_t status[UNIT];
    _Alignas(UNIT) struct vc1_bsp header;
    _Alignas(UNIT) msvld_stream params;
    _Alignas(128) uint32_t slices[];
};

static uint32_t align_unit(uint32_t n)
{
    return (n + UNIT - 1) & ~(UNIT - 1);
}

static int32_t vc1_mspdec_decode(nv_decoder *dec, const nv_picture *picture,
                             const nv_bindings *bindings, nv_job *result)
{
    const nv_picture_vc1 *pic = (const nv_picture_vc1 *)picture;
    const nvdec_vc1_pic_s *p = &pic->setup;
    const nv_bitstream *stream = &picture->stream;
    uint32_t width = (picture->coded.width + 15) / 16;
    uint32_t height = (picture->coded.height + 15) / 16;
    if (!width || !height || width > 255 || height > 255 ||
        !stream->count || stream->count > height || !stream->size ||
        stream->size > UINT32_MAX - sizeof p->prefixStartCode - sizeof p->eos) {
        return -EINVAL;
    }

    /* R470 libnvcuvid 0x1da3c and 0x1dc78. The MSVLD bucket and three
     * units of MSPDEC history per column are one decoder-lifetime
     * allocation; keep co-located vectors across input growth for B
     * pictures following the latest anchor. */
    uint32_t coloc = mspdec_vc1_coloc_units(width, height);
    uint32_t ring_bytes = mspdec_ring_bytes(width, height);
    uint32_t ring = align_unit(offsetof(struct vc1_input, slices) +
                               (stream->count + 1) * sizeof *stream->offsets);
    uint32_t input = ring + ring_bytes;
    /* WMV3 arrives without the Advanced Profile start and end markers. */
    uint32_t prefix = p->profile == 1 ? sizeof p->prefixStartCode : 0;
    uint32_t trailer = prefix ? sizeof p->eos : 0;
    uint32_t bytes = prefix + stream->size + trailer;
    /* Both parser buffers hold state that survives across pictures,
     * including the fields of an interlaced pair. Jobs own separate input
     * workspaces, so keep them in the decoder-owned allocation. */
    uint64_t bucket_aux = (uint64_t)coloc * UNIT;
    uint64_t history_aux = bucket_aux + UNIT;
    uint64_t aux_bytes = history_aux + (uint64_t)3 * width * UNIT;
    if (nv_decoder_aux_growth_blocked(dec, picture, aux_bytes)) {
        return -EINVAL;
    }
    int32_t rc = nv_decoder_reserve_aux(dec, aux_bytes);
    if (rc) {
        return rc;
    }
    nv_decoder_aux_pin(dec, result);
    nv_decoder_input *workspace = nv_decoder_acquire_input(dec, result, input + (uint64_t)bytes);
    if (!workspace) {
        return -ENOMEM;
    }

    struct vc1_input *data = workspace->cpu.ptr;
    memset(data, 0, ring);
    data->header = msvld_vc1_header(p);
    data->params = msvld_contiguous_stream(bytes);
    memcpy(data->slices, stream->offsets, (stream->count + 1) * sizeof *stream->offsets);
    uint8_t *packet = (uint8_t *)data + input;
    memcpy(packet, p->prefixStartCode, prefix);
    memcpy(packet + prefix, stream->data, stream->size);
    memcpy(packet + prefix + stream->size, p->eos, trailer);

    const nv_plane *y = &bindings->target.layout->planes[0];
    const nv_plane *uv = &bindings->target.layout->planes[1];
    uint32_t uv_top = uv->offset / UNIT;
    data->vp = (struct vc1_vp){
        .bucket_size = 3 * width, .coloc_size = coloc,
        .ring_size = ring_bytes / UNIT,
        .stride1 = y->pitch, .stride2 = uv->pitch,
        .ofs = { 0, uv_top / 2, 0, uv_top,
                 uv_top + uv->pitch * uv->padded_rows / (2 * UNIT), uv_top },
        .width = data->header.width, .height = data->header.height,
        .profile = p->profile, .loopfilter = p->loopfilter,
        .fastuvmc = p->fastuvmc, .dquant = p->dquant,
        .overlap = p->overlap, .quantizer = p->quantizer,
    };

    nv_image_view past = bindings->refs[VC1_FORWARD];
    nv_image_view future = bindings->refs[VC1_BACKWARD];
    uint64_t forward = past.size ? past.va : bindings->target.va;
    /* MSPPP 0x500 enables Y and UV independently. A zero strength
     * still transforms samples when the corresponding flag is set. */
    const nvdec_display_param_s *map = &p->displayPara;
    uint32_t range_map = (map->VC1MapYFlag << 2) | (map->VC1MapUVFlag << 1) |
                         (map->MapYValue << 8) | (map->MapUVValue << 4);
    const mspdec_config config = {
        .presentation_app = range_map ? NVC9B0_SET_APPLICATION_ID_ID_VC1 : MSPPP_APPLICATION,
        .presentation_flags = range_map ? VC1_CODEC : 0,
        .application = NVC9B0_SET_APPLICATION_ID_ID_VC1, .codec = VC1_CODEC,
        .parse_control = mspdec_parse_control(VC1_CODEC, stream->count),
        .params = offsetof(struct vc1_input, params),
        .stream = input, .ring = ring,
        .comm = offsetof(struct vc1_input, comm),
        .vp = offsetof(struct vc1_input, vp),
        .inter = offsetof(struct vc1_input, inter),
        .status = offsetof(struct vc1_input, status),
        .temp = dec->aux->gpu.va,
        .bucket_address = dec->aux->gpu.va + history_aux,
    };
    mspdec_job job;
    rc = mspdec_begin(dec, bindings, &config, workspace, &job);
    if (rc) {
        return rc;
    }
    uint64_t base = workspace->gpu.va;
    mspdec_address(&job.parse, MSVLD_VC1_SETUP, base + offsetof(struct vc1_input, header));
    mspdec_address(&job.parse, MSVLD_VC1_INTER, base + config.inter);
    mspdec_address(&job.parse, MSVLD_VC1_RING, base + ring);
    mspdec_write(&job.parse, MSVLD_VC1_RING_BYTES, ring_bytes);
    mspdec_address(&job.parse, MSVLD_VC1_BUCKET, dec->aux->gpu.va + bucket_aux);
    mspdec_write(&job.parse, MSVLD_VC1_BUCKET_BYTES, UNIT);
    mspdec_bind_pictures(&job.reconstruct, bindings->target.va, forward,
                          future.size ? future.va : forward);
    if (range_map) {
        mspdec_address(&job.present, MSPPP_SETUP, base + config.vp);
        mspdec_write(&job.present, MSPPP_VC1_RANGE_MAP, range_map);
        mspdec_address(&job.present, MSPPP_COMM, base + config.comm);
    }
    return mspdec_submit(dec, &job, result);
}

const nv_decoder_ops nv_vc1_mspdec_ops = {
    .name = "vc1_mspdec",
    .codec = NV_DECODE_CODEC_VC1,
    .probe = mspdec_probe,
    .open = mspdec_open,
    .plan = mspdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = vc1_mspdec_decode,
    .close = nv_decoder_release,
};
