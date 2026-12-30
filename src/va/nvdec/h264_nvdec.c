#include "h264_nvdec.h"
#include "drm/layout.h"
#include "layout.h"
#include "nvdec.h"
#include "h264.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <classes/video/clc9b0.h>

enum { UNIT = 256 };

static uint64_t align_unit(uint64_t bytes)
{
    return (bytes + UNIT - 1) & ~(uint64_t)(UNIT - 1);
}

static int32_t h264_nvdec_open(nv_decoder *dec)
{
    int32_t rc = h264_open(dec);
    return rc ? rc : nvdec_open(dec, NVC9B0_SET_APPLICATION_ID_ID_H264);
}

static int32_t h264_nvdec_plan(const nv_decoder *dec, const nv_picture *picture,
                           const nv_surface_alloc *dst, const nv_surface_alloc *display_dst,
                           nv_decode_plan *out)
{
    const nv_picture_h264 *pic = (const nv_picture_h264 *)picture;
    return nvdec_plan_semiplanar(dec, picture, dst, display_dst, nv_fourcc_for_420_depth(pic->bit_depth), out);
}

int32_t nv_h264_nvdec_job_retire(nv_decoder *dec, nv_job *job)
{
    h264_nvdec_job *state = job->backend;
    if (!state) {
        return -EINVAL;
    }
    int32_t rc = nvdec_check_status(&state->check);
    if (rc) {
        return rc;
    }
    h264_commit_state(dec, &state->next);
    return 0;
}

static int32_t h264_decode(nv_decoder *dec, const nv_picture *picture,
                        const nv_bindings *bindings, nv_job *job)
{
    const nv_picture_h264 *pic = (const nv_picture_h264 *)picture;
    const nv_bitstream *stream = &picture->stream;
    uint32_t width = pic->setup.PicWidthInMbs, height = pic->setup.FrameHeightInMbs;
    uint32_t slots = pic->max_refs + 1;
    if (!slots || slots > H264_SLOTS) {
        return -EINVAL;
    }
    uint64_t table = align_unit(sizeof pic->setup);
    size_t table_bytes = stream->count * sizeof *stream->offsets;
    uint64_t status_offset = table + align_unit(table_bytes);
    uint64_t input = status_offset + align_unit(sizeof(nvdec_status_s));
    nv_decoder_input *workspace = nv_decoder_acquire_input(dec, job, input + stream->size);
    if (!workspace) {
        return -ENOMEM;
    }
    int32_t rc = 0;
    nvdec_h264_pic_s *p = workspace->cpu.ptr;
    *p = pic->setup;
    uint64_t bases[H264_SLOTS];
    nv_job *tail = nv_decoder_state_tail(dec);
    const h264_state *base_state = tail && tail->next_state ? tail->next_state : dec->private_data;
    h264_state next = {0};
    rc = h264_bind_slots(base_state, pic, bindings, p, bases, &next);
    if (rc) {
        return rc;
    }
    h264_finalize_state(&next, base_state, p, dec->sequence + 1);

    h264_workspace w = h264_get_workspace(width, height, slots);
    /* Growing the contiguous motion array discards its old contents.
     * A new sequence can change the required capacity at an IDR. */
    if (nv_decoder_aux_growth_blocked(dec, picture, w.bytes)) {
        return -EINVAL;
    }
    rc = nv_decoder_reserve_aux(dec, w.bytes);
    if (rc) {
        return rc;
    }
    nv_decoder_aux_pin(dec, job);
    uint64_t base = workspace->gpu.va, aux = dec->aux->gpu.va;
    if (((base | aux) & (UNIT - 1)) ||
        ((base + input + stream->size - 1) | (aux + w.bytes - 1)) >> 40) {
        return -EOVERFLOW;
    }
    const nv_layout *layout = bindings->target.layout;
    const nv_plane *y = &layout->planes[0];
    const nv_plane *uv = &layout->planes[1];
    p->tileFormat = 1;
    p->gob_height = (uint8_t)(layout->gob_height - 1);
    p->pitch_luma = y->pitch;
    p->pitch_chroma = uv->pitch;
    p->luma_bot_offset = y->pitch * y->padded_rows / (2 * UNIT);
    p->chroma_top_offset = uv->offset / UNIT;
    p->chroma_frame_offset = p->chroma_top_offset;
    p->chroma_bot_offset = (uv->offset + uv->pitch * uv->padded_rows / 2) / UNIT;
    p->HistBufferSize = w.history_units;
    p->mbhist_buffer_size = w.mbhist_bytes;
    uint8_t *mem = workspace->cpu.ptr;
    nvdec_status_s *status = (void *)(mem + status_offset);
    memset(status, 0, sizeof *status);
    memcpy(mem + table, stream->offsets, table_bytes);
    memcpy(mem + input, stream->data, stream->size);

    const uint32_t control =
        DRF_DEF(C9B0, _SET_CONTROL_PARAMS, _CODEC_TYPE, _H264) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _GPTIMER_ON, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _ERR_CONCEAL_ON, 1) |
        DRF_NUM(C9B0, _SET_CONTROL_PARAMS, _MBTIMER_ON, 1);
    const struct { uint32_t method, value; } commands[] = {
        { NVC9B0_SET_CONTROL_PARAMS, control },
        { NVC9B0_SET_DRV_PIC_SETUP_OFFSET, base / UNIT },
        { NVC9B0_SET_IN_BUF_BASE_OFFSET, (base + input) / UNIT },
        { NVC9B0_SET_PICTURE_INDEX, dec->sequence + 1 },
        { NVC9B0_SET_SLICE_OFFSETS_BUF_OFFSET, (base + table) / UNIT },
        { NVC9B0_SET_COLOC_DATA_OFFSET, (aux + w.coloc_offset) / UNIT },
        { NVC9B0_SET_HISTORY_OFFSET, aux / UNIT },
        { NVC9B0_H264_SET_MBHIST_BUF_OFFSET, aux / UNIT + w.history_units },
        { NVC9B0_SET_NVDEC_STATUS_OFFSET, (base + status_offset) / UNIT },
    };
    enum { count = sizeof commands / sizeof *commands };
    uint32_t words[2 * (count + 2 * H264_SLOTS + 1)];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    for (uint32_t i = 0; i < count && !rc; ++i) {
        rc = nvdec_method(&writer, commands[i].method, commands[i].value);
    }
    for (uint32_t i = 0; i < slots && !rc; ++i) {
        if ((bases[i] >> 40) || (bases[i] & (UNIT - 1))) {
            return -EOVERFLOW;
        }
        rc = nvdec_method(&writer, NVC9B0_SET_PICTURE_LUMA_OFFSET0 + 4 * i, bases[i] / UNIT);
        if (!rc) {
            rc = nvdec_method(&writer, NVC9B0_SET_PICTURE_CHROMA_OFFSET0 + 4 * i, bases[i] / UNIT);
        }
    }
    if (!rc) {
        rc = nvdec_method(&writer, NVC9B0_EXECUTE, DRF_DEF(C9B0, _EXECUTE, _NOTIFY, _DISABLE));
    }
    h264_nvdec_job *state = calloc(1, sizeof *state);
    if (!state) {
        return -ENOMEM;
    }
    /* PAFF submits half the frame at a time. MBAFF submits all rows. */
    uint32_t expected = p->field_pic_flag ? width * height / 2 : width * height;
    state->check = (nvdec_status_check){
        .status = status,
        .expected = expected,
        .check_expected = true,
    };
    state->next = next;
    state->sequence = dec->sequence + 1;
    job->backend = state;
    job->next_state = &state->next;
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

const nv_decoder_ops nv_h264_nvdec_ops = {
    .name = "h264_nvdec",
    .codec = NV_DECODE_CODEC_H264,
    .probe = nvdec_probe_nv12,
    .open = h264_nvdec_open,
    .plan = h264_nvdec_plan,
    .reference_compatible = nv_decode_matching_reference,
    .decode = h264_decode,
    .retire = nv_h264_nvdec_job_retire,
    .close = h264_close,
};
