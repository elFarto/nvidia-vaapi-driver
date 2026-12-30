#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>

#include "decode/mpeg4.h"
#include "decode/mpeg4_packet.h"
#include "nvdec/mpeg4_mspdec.h"
#include "nvdec/mpeg4_nvdec.h"
#include "video/mpeg4.h"

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "line %d: %s failed\n", __LINE__, #cond); \
    exit(EXIT_FAILURE); \
} } while (0)

static uint32_t read_bits(const uint8_t *data, uint32_t *pos, uint32_t count)
{
    uint32_t value = 0;
    while (count--) {
        uint32_t bit = (*pos)++;
        value = (value << 1) | ((data[bit / 8] >> (7 - bit % 8)) & 1);
    }
    return value;
}

typedef struct bit_writer {
    uint8_t data[128];
    uint32_t pos;
} bit_writer;

static void write_bits(bit_writer *w, uint32_t count, uint32_t value)
{
    for (uint32_t i = count; i-- > 0;) {
        uint32_t bit = w->pos++;
        if (value >> i & 1) {
            w->data[bit / 8] |= 1u << (7 - bit % 8);
        }
    }
}

/* One macroblock with one H.263 AC escape. Levels outside the signed byte
 * range replace the level byte with -128 followed by 5+6 extension bits. */
static uint32_t make_h263_escape(int32_t level, uint8_t out[32])
{
    bit_writer w = {0};
    write_bits(&w, 1, 1);      /* MCBPC: intra, cbpc = 0 */
    write_bits(&w, 5, 0x2);    /* CBPY: luma block 0 coded */
    write_bits(&w, 8, 136);    /* DC, block 0 */
    write_bits(&w, 7, 0x3);    /* escape 0000011 */
    write_bits(&w, 1, 1);      /* last */
    write_bits(&w, 6, 0);      /* run */
    write_bits(&w, 8, 0x80);   /* signed level marker -128 */
    int32_t high = level / 32;
    int32_t low = level - high * 32;
    if (low < 0) {
        low += 32;
        --high;
    }
    write_bits(&w, 5, low);
    write_bits(&w, 6, high & 63);
    for (uint32_t i = 1; i < 6; ++i) {
        write_bits(&w, 8, 136);
    }
    write_bits(&w, 1, 0);
    while (w.pos % 8) {
        write_bits(&w, 1, 1);
    }
    memcpy(out, w.data, w.pos / 8);
    return w.pos / 8;
}

static bool contains_bits(const uint8_t *data, uint32_t bits, const uint8_t *needle,
                          uint32_t needle_bits)
{
    if (needle_bits > bits) {
        return false;
    }
    for (uint32_t start = 0; start + needle_bits <= bits; ++start) {
        bool match = true;
        for (uint32_t i = 0; i < needle_bits; ++i) {
            uint32_t a = (data[(start + i) / 8] >> (7 - (start + i) % 8)) & 1;
            uint32_t b = (needle[i / 8] >> (7 - i % 8)) & 1;
            if (a != b) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

static void check_alignment(uint32_t offset, uint32_t resolution, uint32_t time_bits)
{
    const nv_va_codec_ops *ops = &nv_va_mpeg4_ops;
    nv_surface target = { .width = 320, .height = 240, .fourcc = DRM_FORMAT_NV12 };
    nv_va_context ctx = { .width = 320, .height = 240, .picture = calloc(1, ops->picture_size) };
    ctx.state = calloc(1, ops->state_size);
    CHECK(ctx.picture && ctx.state);
    ctx.picture->target = &target;
    CHECK(ops->begin(&ctx) == VA_STATUS_SUCCESS);

    VAPictureParameterBufferMPEG4 params = {
        .vop_width = 320, .vop_height = 240, .quant_precision = 5,
        .vol_fields.bits = { .chroma_format = 1, .obmc_disable = 1 },
        .vop_fields.bits = { .intra_dc_vlc_thr = 6 },
        .vop_time_increment_resolution = resolution,
    };
    nv_va_buffer param = { .type = VAPictureParameterBufferType, .count = 1,
                           .size = sizeof params, .data = &params };
    params.vol_fields.bits.data_partitioned = 1;
    CHECK(ops->process_buffer(&ctx, &param) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.vol_fields.bits.data_partitioned = 0;
    params.vol_fields.bits.sprite_enable = 2;
    params.vop_fields.bits.vop_coding_type = 3;
    params.vop_fcode_forward = 1;
    CHECK(ops->process_buffer(&ctx, &param) == VA_STATUS_ERROR_UNIMPLEMENTED);
    params.vop_fields.bits.vop_coding_type = MPEG4_I;
    params.vol_fields.bits.quant_type = 1;
    params.vol_fields.bits.quarter_sample = 1;
    params.vol_fields.bits.interlaced = offset & 1;
    params.vop_fields.bits.top_field_first = 1;
    params.vop_fields.bits.alternate_vertical_scan_flag = 1;
    VAIQMatrixBufferMPEG4 iq = { .load_intra_quant_mat = 1 };
    for (uint32_t i = 0; i < 64; ++i) {
        iq.intra_quant_mat[i] = i + 1;
    }
    nv_va_buffer matrix = { .type = VAIQMatrixBufferType, .count = 1,
                            .size = sizeof iq, .data = &iq };
    CHECK(ops->process_buffer(&ctx, &matrix) == VA_STATUS_SUCCESS);
    CHECK(ops->process_buffer(&ctx, &param) == VA_STATUS_SUCCESS);
    uint8_t bytes[] = { 0, 0xff, 0xa5, 0x76, 0x89, 0 };
    VASliceParameterBufferMPEG4 slice = {
        .slice_data_size = 4, .slice_data_offset = 1, .macroblock_offset = 8 + offset,
        .quant_scale = 17, .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
    };
    nv_va_buffer sp = { .type = VASliceParameterBufferType, .count = 1,
                        .size = sizeof slice, .data = &slice };
    nv_va_buffer data = { .type = VASliceDataBufferType, .count = 1,
                          .size = sizeof bytes, .data = bytes };
    if (offset & 2) {
        slice.slice_data_size = 2;
        slice.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
        CHECK(ops->process_buffer(&ctx, &sp) == VA_STATUS_SUCCESS);
        CHECK(ops->process_buffer(&ctx, &data) == VA_STATUS_SUCCESS);
        slice.slice_data_offset = 3;
        slice.slice_data_flag = VA_SLICE_DATA_FLAG_END;
    }
    CHECK(ops->process_buffer(&ctx, &sp) == VA_STATUS_SUCCESS);
    CHECK(ops->process_buffer(&ctx, &data) == VA_STATUS_SUCCESS);
    CHECK(ops->finish(&ctx) == VA_STATUS_SUCCESS);

    const nvdec_mpeg4_pic_s *setup = &((nv_picture_mpeg4 *)ctx.picture)->setup;
    CHECK(setup->quarter_sample && setup->quant_type);
    CHECK(setup->intra_quant_mat[8] == 3 && setup->nonintra_quant_mat[63] == 33);
    CHECK(setup->interlaced == (offset & 1));
    const nv_bitstream *stream = &ctx.picture->stream;
    CHECK(stream->count == 1 && stream->size >= 24);
    const uint8_t *vop = stream->data;
    uint32_t pos = 0;
    CHECK(read_bits(vop, &pos, 32) == 0x1b6);
    CHECK(read_bits(vop, &pos, 2) == MPEG4_I);
    while (read_bits(vop, &pos, 1)) {
        CHECK(pos <= 41);
    }
    CHECK(read_bits(vop, &pos, 1) == 1);
    CHECK(read_bits(vop, &pos, time_bits) == 0);
    CHECK(read_bits(vop, &pos, 2) == 3);
    CHECK(read_bits(vop, &pos, 3) == 6);
    if (setup->interlaced) {
        CHECK(read_bits(vop, &pos, 2) == 3);
    }
    CHECK(read_bits(vop, &pos, 5) == 17);
    CHECK(pos % 8 == offset);
    CHECK(read_bits(vop, &pos, 24 - offset) == (0xa57689u & (0xffffffu >> offset)));
    CHECK(pos / 8 + 16 == stream->size);
    CHECK(!memcmp(vop + pos / 8, (uint8_t[16]){0}, 16));
    ops->release(&ctx, false);
    free(stream->data);
    free(stream->offsets);
    free(ctx.picture);
    free(ctx.state);
}

/* Independent one-macroblock packets. The first two encode a neutral
 * intra MB. The last adds one positive AC coefficient per luma block. */
static void check_packet(const uint8_t *input, size_t size, bool reversible, bool h263,
                         const uint8_t *expected, size_t bytes)
{
    nv_picture_mpeg4 pic = { .base.coded = {16, 16}, .setup.vop_fcode_forward = 1 };
    nv_bitstream *stream = &pic.base.stream;
    stream->data = malloc(size);
    CHECK(stream->data);
    memcpy(stream->data, input, size);
    for (size_t i = 0; i < size; ++i) {
        stream->size = i;
        CHECK(nv_va_mpeg4_repack(&pic, 0, 4, reversible, h263) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(!memcmp(stream->data, input, size));
    }
    stream->size = size;
    CHECK(nv_va_mpeg4_repack(&pic, 0, 4, reversible, h263) == VA_STATUS_SUCCESS);
    CHECK(stream->size == bytes && !memcmp(stream->data, expected, bytes));
    free(stream->data);
}

static void check_packets(void)
{
    const uint8_t partitioned[] = { 0xb6, 0xdf, 0xeb, 0x00, 0x11, 0xbf };
    const uint8_t short_header[] = { 0x9f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfb };
    const uint8_t neutral[] = { 0x8d, 0xb6, 0xfd };
    const uint8_t reversible[] = { 0xb6, 0xdf, 0xeb, 0x00, 0x17, 0x6b, 0x5a, 0xcf };
    const uint8_t escaped[] = {
        0xb6, 0x0f, 0x81, 0x00, 0x1b, 0x07, 0xc0, 0x80, 0x0d,
        0x83, 0xe0, 0x40, 0x06, 0xc1, 0xf0, 0x20, 0x03, 0xf7,
    };
    check_packet(partitioned, sizeof partitioned, false, false, neutral, sizeof neutral);
    check_packet(short_header, sizeof short_header, false, true, neutral, sizeof neutral);
    check_packet(reversible, sizeof reversible, true, false, escaped, sizeof escaped);
}

static void check_h263_escape(void)
{
    static const int32_t levels[] = {128, -129, 300, -1024, 1023};
    for (uint32_t n = 0; n < sizeof levels / sizeof *levels; ++n) {
        int32_t level = levels[n];
        /* The marker byte is replaced by the extension high/low bits, so the
         * output is slightly shorter. Build expected escaped level output. */
        uint8_t input[32];
        uint32_t input_bytes = make_h263_escape(level, input);
        nv_picture_mpeg4 pic = { .base.coded = {16, 16}, .setup.ptype = MPEG4_I,
                                 .setup.vop_fcode_forward = 1 };
        nv_bitstream *stream = &pic.base.stream;
        stream->data = malloc(input_bytes);
        CHECK(stream->data);
        memcpy(stream->data, input, input_bytes);
        for (uint32_t size = 0; size < input_bytes; ++size) {
            stream->size = size;
            CHECK(nv_va_mpeg4_repack(&pic, 0, 4, false, true) ==
                  VA_STATUS_ERROR_INVALID_PARAMETER);
            CHECK(!memcmp(stream->data, input, input_bytes));
        }
        stream->size = input_bytes;
        CHECK(nv_va_mpeg4_repack(&pic, 0, 4, false, true) == VA_STATUS_SUCCESS);
        bit_writer expected = {0};
        write_bits(&expected, 9, 15); /* escape mode 3 prefix */
        write_bits(&expected, 1, 1);  /* last */
        write_bits(&expected, 6, 0);  /* run */
        write_bits(&expected, 1, 1);  /* level marker */
        write_bits(&expected, 12, (uint32_t)level);
        write_bits(&expected, 1, 1);  /* sign/marker */
        CHECK(contains_bits(stream->data, stream->size * 8, expected.data, expected.pos));
        free(stream->data);
    }
}

static void check_h263_parameters(void)
{
    const nv_va_codec_ops *ops = &nv_va_mpeg4_ops;
    nv_surface target = { .width = 352, .height = 288, .fourcc = DRM_FORMAT_NV12 };
    for (uint32_t variant = 0; variant < 7; ++variant) {
        nv_va_context ctx = { .width = 352, .height = 288, .picture = calloc(1, ops->picture_size) };
        ctx.state = calloc(1, ops->state_size);
        CHECK(ctx.picture && ctx.state);
        ctx.picture->target = &target;
        CHECK(ops->begin(&ctx) == VA_STATUS_SUCCESS);
        VAPictureParameterBufferMPEG4 params = {
            .vop_width = variant == 0 ? 176 : 352,
            .vop_height = variant == 0 ? 144 : 288,
            .quant_precision = 5,
            .vol_fields.bits = {
                .short_video_header = 1, .chroma_format = 1, .obmc_disable = 1,
            },
            .vop_fields.bits.vop_coding_type = MPEG4_I,
        };
        switch (variant) {
        case 1: params.vol_fields.bits.obmc_disable = 0; break;
        case 2: params.vol_fields.bits.chroma_format = 0; break;
        case 3: params.vol_fields.bits.interlaced = 1; break;
        case 4: params.vol_fields.bits.quarter_sample = 1; break;
        case 5:
            params.vop_width = 320;
            params.vop_height = 240;
            break;
        case 6:
            params.vol_fields.bits.quant_type = 1;
            params.vol_fields.bits.data_partitioned = 1;
            params.vol_fields.bits.reversible_vlc = 1;
            params.vol_fields.bits.sprite_enable = 1;
            break;
        }
        nv_va_buffer param = { .type = VAPictureParameterBufferType, .count = 1,
                               .size = sizeof params, .data = &params };
        VAStatus status = ops->process_buffer(&ctx, &param);
        if (!variant || variant == 6) {
            CHECK(status == VA_STATUS_SUCCESS);
            const nvdec_mpeg4_pic_s *setup = &((nv_picture_mpeg4 *)ctx.picture)->setup;
            CHECK(setup->FrameWidth == (variant ? 352 : 176));
            CHECK(setup->FrameHeight == (variant ? 288 : 144));
            CHECK(setup->vop_time_increment_bitcount == 8);
            CHECK(!setup->quant_type && !setup->resync_marker_disable);
        } else {
            CHECK(status == VA_STATUS_ERROR_UNIMPLEMENTED);
        }
        ops->release(&ctx, false);
        free(ctx.picture);
        free(ctx.state);
    }
    nv_va_context ctx = { .width = 352, .height = 288, .picture = calloc(1, ops->picture_size) };
    ctx.state = calloc(1, ops->state_size);
    CHECK(ctx.picture && ctx.state);
    ctx.picture->target = &target;
    CHECK(ops->begin(&ctx) == VA_STATUS_SUCCESS);
    VAPictureParameterBufferMPEG4 params = {
        .vop_width = 352, .vop_height = 288, .quant_precision = 5,
        .vol_fields.bits = { .short_video_header = 1, .chroma_format = 1, .obmc_disable = 1 },
        .vop_fields.bits.vop_coding_type = MPEG4_B,
        .vop_fcode_forward = 1, .vop_fcode_backward = 1, .TRB = 1, .TRD = 2,
    };
    nv_va_buffer param = { .type = VAPictureParameterBufferType, .count = 1,
                           .size = sizeof params, .data = &params };
    CHECK(ops->process_buffer(&ctx, &param) == VA_STATUS_ERROR_UNIMPLEMENTED);
    ops->release(&ctx, false);
    free(ctx.picture);
    free(ctx.state);
}

int32_t main(void)
{
    check_packets();
    check_h263_escape();
    check_h263_parameters();
    for (uint32_t i = 0; i < 8; ++i) {
        check_alignment(i, 1, 1);
        check_alignment(i, 30, 5);
        check_alignment(i, 65535, 16);
    }
    return 0;
}
