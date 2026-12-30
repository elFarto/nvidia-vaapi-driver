#include "h264_mspdec.h"
#include "h264.h"
#include "layout.h"
#include "mspdec.h"
#include "../../common/msvld_h264.h"
#include "../../common/msvld_stream.h"

#include <classes/video/clc9b0.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    MSVLD_H264_SETUP = 0x400,
    MSVLD_H264_INTER = 0x404,
    MSVLD_H264_INTER_BYTES = 0x408,
    MSVLD_H264_RING = 0x40c,
    MSVLD_H264_RING_BYTES = 0x410,
    MSVLD_H264_MBHIST = 0x414,
    MSVLD_H264_MBHIST_BYTES = 0x418,
    MSPDEC_H264_SLOT3 = 0x400,
    MSPDEC_H264_SLICES = 0x438,
};

enum { UNIT = 256, H264_CODEC = 3 };

struct h264_input {
    uint8_t comm[4096];
    _Alignas(UNIT) struct h264_vp vp;
    _Alignas(UNIT) uint8_t status[UNIT];
    _Alignas(UNIT) struct h264_bsp header;
    _Alignas(UNIT) msvld_stream params;
    _Alignas(128) uint32_t slices[];
};

static int32_t h264_mspdec_open(nv_decoder *dec)
{
    int32_t rc = h264_open(dec);
    return rc ? rc : mspdec_open(dec);
}

typedef struct h264_mspdec_job {
    nvdec_h264_pic_s p;
    h264_state next;
    uint32_t sequence;
} h264_mspdec_job;

static int32_t h264_mspdec_retire(nv_decoder *dec, nv_job *job)
{
    h264_mspdec_job *state = job->backend;
    if (!state) {
        return -EINVAL;
    }
    h264_commit_state(dec, &state->next);
    return 0;
}

static int32_t h264_mspdec_decode(nv_decoder *dec, const nv_picture *picture,
                              const nv_bindings *bindings, nv_job *result)
{
    static const uint8_t eos[] = { 0, 0, 1, 0x0b, 0, 0, 0, 0, 0, 0, 1, 0x0b, 0, 0, 0, 0 };
    const nv_picture_h264 *pic = (const nv_picture_h264 *)picture;
    const nv_bitstream *stream = &picture->stream;
    nvdec_h264_pic_s p = pic->setup;
    uint32_t width = p.PicWidthInMbs, height = p.FrameHeightInMbs;
    if (!width || !height || width > 255 || height > 255 || !stream->count ||
        stream->count > width * height || stream->size > UINT32_MAX) {
        return -EINVAL;
    }
    uint64_t bases[H264_SLOTS];
    nv_job *tail = nv_decoder_state_tail(dec);
    const h264_state *base_state = tail && tail->next_state ? tail->next_state : dec->private_data;
    h264_state next = {0};
    int32_t rc = h264_bind_slots(base_state, pic, bindings, &p, bases, &next);
    if (rc) {
        return rc;
    }
    h264_finalize_state(&next, base_state, &p, dec->sequence + 1);
    /* Keep motion slots in VRAM across input buffer growth. */
    uint32_t slots = pic->max_refs + 1;
    h264_workspace w = h264_get_workspace(width, height, slots);
    uint64_t motion = w.coloc_stride * slots;
    uint32_t ring_bytes = msvld_h264_ring_bytes(width, height);
    uint32_t table_bytes = (stream->count + 1) * sizeof *stream->offsets;
    uint32_t inter = (offsetof(struct h264_input, slices) + table_bytes + UNIT - 1) & ~(UNIT - 1);
    uint32_t inter_bytes = stream->count * H264_INTER_BYTES_PER_SLICE;
    uint32_t bucket = inter + inter_bytes;
    uint32_t ring = bucket + w.coloc_offset;
    uint32_t input = ring + ring_bytes;
    if (nv_decoder_aux_growth_blocked(dec, picture, motion)) {
        return -EINVAL;
    }
    rc = nv_decoder_reserve_aux(dec, motion);
    if (rc) {
        return rc;
    }
    nv_decoder_aux_pin(dec, result);
    nv_decoder_input *workspace = nv_decoder_acquire_input(dec, result, input + (uint64_t)stream->size);
    if (!workspace) {
        return -ENOMEM;
    }

    struct h264_input *data = workspace->cpu.ptr;
    memset(data, 0, bucket);
    data->header = msvld_h264_header(&p);
    /* Replace the VA adapter's zero padding with two padded EOS NALs. */
    data->params = msvld_contiguous_stream(stream->size);
    memcpy(data->slices, stream->offsets, table_bytes);
    uint8_t *packet = (uint8_t *)data + input;
    uint32_t bytes = stream->offsets[stream->count];
    if (bytes + sizeof eos != stream->size) {
        return -EINVAL;
    }
    memcpy(packet, stream->data, bytes);
    memcpy(packet + bytes, eos, sizeof eos);

    const nv_plane *y = &bindings->target.layout->planes[0];
    const nv_plane *uv = &bindings->target.layout->planes[1];
    data->vp = (struct h264_vp){
        .width_mb = width, .height_mb = height,
        .y_pitch = y->pitch, .uv_pitch = uv->pitch,
        .y_bottom = uv->offset / (2 * UNIT), .uv_top = uv->offset / UNIT,
        .uv_bottom = (uv->offset + uv->pitch * uv->padded_rows / 2) / UNIT,
        .uv_frame = uv->offset / UNIT,
        .coloc_stride = w.coloc_stride / UNIT,
        .bucket_size = w.history_units, .ring_size = ring_bytes / UNIT,
    };
    memcpy(data->vp.packed, (const uint8_t *)&p + VP_FLAGS, sizeof data->vp.packed);
    const mspdec_config config = {
        .presentation_app = MSPPP_APPLICATION,
        .application = NVC9B0_SET_APPLICATION_ID_ID_H264, .codec = H264_CODEC,
        .parse_control = mspdec_parse_control(H264_CODEC, stream->count),
        .params = offsetof(struct h264_input, params),
        .stream = input, .ring = ring,
        .comm = offsetof(struct h264_input, comm),
        .vp = offsetof(struct h264_input, vp),
        .inter = inter,
        .status = offsetof(struct h264_input, status),
        .bucket = bucket + w.mbhist_bytes,
        .temp = dec->aux->gpu.va,
    };
    mspdec_job job;
    rc = mspdec_begin(dec, bindings, &config, workspace, &job);
    if (rc) {
        return rc;
    }
    uint64_t base = workspace->gpu.va;
    mspdec_address(&job.parse, MSVLD_H264_SETUP, base + offsetof(struct h264_input, header));
    mspdec_address(&job.parse, MSVLD_H264_INTER, base + inter);
    mspdec_write(&job.parse, MSVLD_H264_INTER_BYTES, inter_bytes);
    mspdec_address(&job.parse, MSVLD_H264_RING, base + ring);
    mspdec_write(&job.parse, MSVLD_H264_RING_BYTES, ring_bytes);
    mspdec_address(&job.parse, MSVLD_H264_MBHIST, base + bucket);
    mspdec_write(&job.parse, MSVLD_H264_MBHIST_BYTES, w.mbhist_bytes);

    /* Slots 0..2 share the ordinary target and reference methods. */
    mspdec_write(&job.reconstruct, MSPDEC_H264_SLICES, stream->count);
    for (uint32_t i = 0; i < H264_SLOTS; ++i) {
        uint32_t method = i < 3 ? MSPDEC_TARGET + i * 4 : MSPDEC_H264_SLOT3 + (i - 3) * 4;
        mspdec_address(&job.reconstruct, method, bases[i]);
    }
    h264_mspdec_job *state_job = calloc(1, sizeof *state_job);
    if (!state_job) {
        return -ENOMEM;
    }
    state_job->next = next;
    state_job->sequence = dec->sequence + 1;
    result->backend = state_job;
    result->next_state = &state_job->next;
    if (tail) {
        rc = nv_job_add_dependency(result, tail);
    }
    if (!rc) {
        rc = mspdec_submit(dec, &job, result);
    }
    if (!rc) {
        nv_decoder_state_tail_set(dec, result);
    }
    return rc;
}

const nv_decoder_ops nv_h264_mspdec_ops = {
    .name = "h264_mspdec",
    .codec = NV_DECODE_CODEC_H264,
    .probe = mspdec_probe,
    .open = h264_mspdec_open,
    .plan = mspdec_plan_nv12,
    .reference_compatible = nv_decode_matching_reference,
    .decode = h264_mspdec_decode,
    .retire = h264_mspdec_retire,
    .close = h264_close,
};
