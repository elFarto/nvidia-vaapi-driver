#include "mpeg4.h"
#include "mpeg4_packet.h"
#include "bitstream.h"
#include "driver.h"
#include "video/mpeg4.h"

#include <drm_fourcc.h>
#include <stdint.h>
#include <string.h>

typedef struct mpeg4_matrices {
    uint8_t intra[64], nonintra[64];
} mpeg4_matrices;

typedef struct mpeg4_picture {
    nv_picture_mpeg4 hw;
    VASliceParameterBufferMPEG4 slice;
    mpeg4_matrices matrices;
    uint32_t threshold, header_bits, quant;
    bool h263, partitioned, reversible;
    bool have_params, have_slice;
} mpeg4_picture;

static VAStatus begin(nv_va_context *ctx)
{
    mpeg4_picture *pic = (mpeg4_picture *)ctx->picture;
    const mpeg4_matrices *saved = ctx->state;
    if (saved->intra[0]) {
        pic->matrices = *saved;
    } else {
        /* MPEG-4 Visual default matrices in raster order. */
        pic->matrices = (mpeg4_matrices){
            .intra = {
                 8, 17, 18, 19, 21, 23, 25, 27,
                17, 18, 19, 21, 23, 25, 27, 28,
                20, 21, 22, 23, 24, 26, 28, 30,
                21, 22, 23, 24, 26, 28, 30, 32,
                22, 23, 24, 26, 28, 30, 32, 35,
                23, 24, 26, 28, 30, 32, 35, 38,
                25, 26, 28, 30, 32, 35, 38, 41,
                27, 28, 30, 32, 35, 38, 41, 45,
            },
            .nonintra = {
                16, 17, 18, 19, 20, 21, 22, 23,
                17, 18, 19, 20, 21, 22, 23, 24,
                18, 19, 20, 21, 22, 23, 24, 25,
                19, 20, 21, 22, 23, 24, 26, 27,
                20, 21, 22, 23, 25, 26, 27, 28,
                21, 22, 23, 24, 26, 27, 28, 30,
                22, 23, 24, 26, 27, 28, 30, 31,
                23, 24, 25, 27, 28, 30, 31, 33,
            },
        };
    }
    return ctx->picture->target->fourcc == DRM_FORMAT_NV12 ?
           VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_SURFACE;
}

static VAStatus parameters(nv_va_context *ctx, const VAPictureParameterBufferMPEG4 *params)
{
    mpeg4_picture *pic = (mpeg4_picture *)ctx->picture;
    const typeof(params->vol_fields.bits) vol = params->vol_fields.bits;
    const typeof(params->vop_fields.bits) vop = params->vop_fields.bits;
    uint32_t type = vop.vop_coding_type;
    uint32_t resolution = params->vop_time_increment_resolution;
    if (pic->have_params || !params->vop_width || !params->vop_height ||
        params->vop_width > ctx->width || params->vop_height > ctx->height) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    bool h263 = vol.short_video_header;
    if (h263) {
        /* Baseline short headers carry no VOL. Ignore the client's
         * MPEG-4-only timing, quantizer precision and fcode fields. */
        static const nv_dimensions formats[] = {
            {128, 96}, {176, 144}, {352, 288}, {704, 576}, {1408, 1152},
        };
        bool supported = false;
        for (uint32_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
            if (params->vop_width == formats[i].width && params->vop_height == formats[i].height) {
                supported = true;
            }
        }
        /* Baseline H.263 has no advanced prediction or PB frames. Other
         * MPEG-4-only fields are ignored: clients may leave VOL fields
         * unset or stale because short headers carry no VOL. */
        if (!supported || type > MPEG4_P || vol.chroma_format != 1 ||
            vol.interlaced || vol.quarter_sample || !vol.obmc_disable) {
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        }
        resolution = 256;
    } else {
        /* GMC-capable VOLs can still carry ordinary I/P/B pictures. */
        if (vol.chroma_format != 1 || !vol.obmc_disable || type > MPEG4_B ||
            (vol.sprite_enable && vol.sprite_enable != 2) || params->quant_precision != 5 ||
            (vol.reversible_vlc && !vol.data_partitioned) ||
            (vol.data_partitioned && (vol.interlaced || vop.intra_dc_vlc_thr))) {
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        }
        if (!resolution || (type != MPEG4_I && (!params->vop_fcode_forward ||
                                               params->vop_fcode_forward > 7)) ||
            (type == MPEG4_B && (!params->vop_fcode_backward || params->vop_fcode_backward > 7 ||
                                 params->TRB <= 0 || params->TRB >= params->TRD))) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
    }
    pic->h263 = h263;
    nv_picture *base = ctx->picture;
    base->coded = (nv_dimensions){ params->vop_width, params->vop_height };
    if (base->coded.width > base->target->width || base->coded.height > base->target->height) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (type != MPEG4_I) {
        base->refs[MPEG4_FORWARD] = nv_va_nv12_reference(ctx, params->forward_reference_picture);
        if (!base->refs[MPEG4_FORWARD]) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }
    if (type == MPEG4_B) {
        base->refs[MPEG4_BACKWARD] = nv_va_nv12_reference(ctx, params->backward_reference_picture);
        if (!base->refs[MPEG4_BACKWARD]) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }
    uint32_t bits = 1;
    while ((1u << bits) < resolution) {
        ++bits;
    }
    pic->hw.setup = (nvdec_mpeg4_pic_s){
        .FrameWidth = base->coded.width, .FrameHeight = base->coded.height,
        .width = base->coded.width, .height = base->coded.height,
        .vop_time_increment_bitcount = bits,
        .quant_type = !h263 && vol.quant_type,
        .quarter_sample = vol.quarter_sample,
        .interlaced = vol.interlaced,
        .top_field_flag = vol.interlaced && vop.top_field_first,
        .alternate_vertical_scan_flag = vol.interlaced && vop.alternate_vertical_scan_flag,
        .resync_marker_disable = !h263 && vol.resync_marker_disable,
        .trd = { params->TRD, type == MPEG4_B ? params->TRD : 0 },
        .trb = { type == MPEG4_B ? params->TRB : 0, type == MPEG4_B ? params->TRB : 0 },
        .vop_fcode_forward = type == MPEG4_I || h263 ? 1 : params->vop_fcode_forward,
        .vop_fcode_backward = type == MPEG4_B ? params->vop_fcode_backward : 1,
        .ptype = type,
        .rnd = !h263 && type == MPEG4_P && vop.vop_rounding_type,
    };
    pic->threshold = h263 ? 0 : vop.intra_dc_vlc_thr;
    pic->partitioned = !h263 && vol.data_partitioned && type != MPEG4_B;
    pic->reversible = !h263 && vol.reversible_vlc;
    pic->have_params = true;
    return VA_STATUS_SUCCESS;
}

/* FFmpeg starts at the byte containing the first macroblock. NVDEC needs
 * a start-coded VOP. Prediction timing comes from TRB/TRD, so choose the
 * unary modulo_time_base length to preserve packet and stuffing alignment. */
static VAStatus slice_data(mpeg4_picture *pic, const uint8_t *data, size_t size)
{
    const VASliceParameterBufferMPEG4 *s = &pic->slice;
    nv_bitstream *stream = &pic->hw.base.stream;
    if (!pic->have_params || !pic->have_slice || s->slice_data_offset > size ||
        s->slice_data_size > size - s->slice_data_offset || !s->slice_data_size) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    pic->have_slice = false;
    data += s->slice_data_offset;
    size = s->slice_data_size;
    if (stream->fragment_open) {
        return nv_va_bitstream_slice(stream, data, size, s->slice_data_flag);
    }
    if (stream->size || s->macroblock_number) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    bool fragmented = s->slice_data_flag == VA_SLICE_DATA_FLAG_BEGIN;
    if (!fragmented && s->slice_data_flag != VA_SLICE_DATA_FLAG_ALL) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (s->quant_scale < 1 || s->quant_scale > 31 || s->macroblock_offset >= 8ull * size) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    data += s->macroblock_offset / 8;
    size -= s->macroblock_offset / 8;
    uint32_t skip = s->macroblock_offset % 8;
    const nvdec_mpeg4_pic_s *p = &pic->hw.setup;
    uint32_t time_bits = p->vop_time_increment_bitcount;
    uint32_t type = p->ptype;
    uint32_t length = 2 + 1 + 1 + time_bits + 1 + 1 + (type == MPEG4_P) +
                      3 + 2 * p->interlaced + 5 + 3 * (type != MPEG4_I) + 3 * (type == MPEG4_B);
    uint32_t modulo = (skip + 8 - length % 8) % 8;
    uint64_t bits = ((uint64_t)type << modulo) | ((1u << modulo) - 1);
    bits = (bits << 2) | 1; /* end of unary code and marker */
    bits = (bits << (time_bits + 2)) | 3; /* zero increment, marker, coded */
    if (type == MPEG4_P) {
        bits = (bits << 1) | p->rnd;
    }
    bits = (bits << 3) | pic->threshold;
    if (p->interlaced) {
        bits = (bits << 2) | (p->top_field_flag << 1) | p->alternate_vertical_scan_flag;
    }
    bits = (bits << 5) | s->quant_scale;
    if (type != MPEG4_I) {
        bits = (bits << 3) | p->vop_fcode_forward;
    }
    if (type == MPEG4_B) {
        bits = (bits << 3) | p->vop_fcode_backward;
    }
    uint8_t header[12] = { 0, 0, 1, 0xb6 };
    pic->header_bits = 32 + length + modulo;
    pic->quant = s->quant_scale;
    uint32_t bytes = (length + modulo) / 8;
    for (uint32_t i = 0; i < bytes; ++i) {
        header[4 + i] = bits >> (skip + 8 * (bytes - i - 1));
    }
    VAStatus status = nv_va_bitstream_slice(stream, header, 4 + bytes, VA_SLICE_DATA_FLAG_BEGIN);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    status = nv_va_bitstream_slice(stream, data, size, fragmented ?
                                   VA_SLICE_DATA_FLAG_MIDDLE : VA_SLICE_DATA_FLAG_END);
    if (status == VA_STATUS_SUCCESS && skip) {
        stream->data[4 + bytes] = (bits << (8 - skip)) | (*data & (0xffu >> skip));
    }
    return status;
}

static VAStatus process_buffer(nv_va_context *ctx, const nv_va_buffer *buffer)
{
    mpeg4_picture *pic = (mpeg4_picture *)ctx->picture;
    switch (buffer->type) {
    case VAPictureParameterBufferType:
        if (buffer->count != 1 || buffer->size != sizeof(VAPictureParameterBufferMPEG4)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        return parameters(ctx, buffer->data);
    case VAIQMatrixBufferType: {
        if (buffer->count != 1 || buffer->size != sizeof(VAIQMatrixBufferMPEG4)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        const VAIQMatrixBufferMPEG4 *iq = buffer->data;
        if (iq->load_intra_quant_mat) {
            nv_va_raster_order(pic->matrices.intra, iq->intra_quant_mat);
        }
        if (iq->load_non_intra_quant_mat) {
            nv_va_raster_order(pic->matrices.nonintra, iq->non_intra_quant_mat);
        }
        return VA_STATUS_SUCCESS;
    }
    case VASliceParameterBufferType:
        if (pic->have_slice || buffer->count != 1 || buffer->size != sizeof pic->slice) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        pic->slice = *(const VASliceParameterBufferMPEG4 *)buffer->data;
        pic->have_slice = true;
        return VA_STATUS_SUCCESS;
    case VASliceDataBufferType:
        return slice_data(pic, buffer->data, (size_t)buffer->size * buffer->count);
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

static VAStatus finish(nv_va_context *ctx)
{
    static const uint8_t padding[16] = {0};
    mpeg4_picture *pic = (mpeg4_picture *)ctx->picture;
    if (!pic->have_params || pic->have_slice) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (pic->h263 || pic->partitioned) {
        if (ctx->picture->stream.fragment_open) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        VAStatus rc = nv_va_mpeg4_repack(&pic->hw, pic->header_bits, pic->quant,
                                         pic->reversible, pic->h263);
        if (rc != VA_STATUS_SUCCESS) {
            return rc;
        }
    }
    VAStatus status = nv_va_bitstream_finish(&ctx->picture->stream, padding, sizeof padding);
    if (pic->hw.setup.quant_type) {
        memcpy(pic->hw.setup.intra_quant_mat, pic->matrices.intra, 64);
        memcpy(pic->hw.setup.nonintra_quant_mat, pic->matrices.nonintra, 64);
    }
    pic->hw.setup.stream_len = ctx->picture->stream.size;
    pic->hw.setup.slice_count = 1;
    return status;
}

static void release(nv_va_context *ctx, bool submitted)
{
    if (submitted) {
        const mpeg4_picture *pic = (mpeg4_picture *)ctx->picture;
        *(mpeg4_matrices *)ctx->state = pic->matrices;
    }
}

const nv_va_codec_ops nv_va_mpeg4_ops = {
    .state_size = sizeof(mpeg4_matrices),
    .picture_size = sizeof(mpeg4_picture),
    .surface_attributes = nv_va_nv12_attributes,
    .begin = begin,
    .process_buffer = process_buffer,
    .finish = finish,
    .release = release,
};
