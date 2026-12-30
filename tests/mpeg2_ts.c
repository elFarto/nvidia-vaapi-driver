#include "mpeg2_ts.h"

#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gstmpegvideoparser.h>
#include <stdint.h>

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { TS_PACKET_BYTES = 188, UNBOUNDED_PES = 0, MAX_PES_HEADER = 264 };

struct pes {
    uint8_t header[MAX_PES_HEADER];
    size_t header_bytes;
    size_t header_size;
    size_t remaining;
    int32_t unbounded;
};

/* Collect a PES header even when an adaptation field splits it over packets. */
static int32_t pes_payload(struct pes *pes, const uint8_t **data, size_t *bytes)
{
    while (*bytes && pes->header_bytes < pes->header_size) {
        pes->header[pes->header_bytes++] = *(*data)++;
        --*bytes;
        if (pes->header_bytes == 9) {
            const uint8_t *h = pes->header;
            if (h[0] || h[1] || h[2] != 1 || (h[3] & 0xf0) != 0xe0 ||
                (h[6] & 0xc0) != 0x80)
                return -EINVAL;
            pes->header_size = 9 + h[8];
            size_t length = (h[4] << 8) | h[5];
            pes->unbounded = length == UNBOUNDED_PES;
            if (!pes->unbounded) {
                if (length < 3u + h[8])
                    return -EINVAL;
                pes->remaining = length - 3 - h[8];
            }
        }
    }
    if (!pes->unbounded && *bytes > pes->remaining)
        *bytes = pes->remaining;
    if (!pes->unbounded)
        pes->remaining -= *bytes;
    return 0;
}

/* This single-program sample carries one video PES stream. Select its PID from
 * a video PES start and then check continuity on that PID.
 */
int32_t mpeg2_read_ts(const char *path, struct mpeg2_reader *reader)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return -errno;

    uint8_t packet[TS_PACKET_BYTES];
    struct pes pes = {0};
    int32_t video_pid = -1, continuity = -1, rc = -EINVAL;
    size_t capacity = 0, got;
    while ((got = fread(packet, 1, sizeof packet, file)) == sizeof packet) {
        if (packet[0] != 0x47)
            goto done;
        int32_t pid = ((packet[1] & 0x1f) << 8) | packet[2];
        int32_t start = packet[1] & 0x40;
        uint32_t control = (packet[3] >> 4) & 3;
        if (!(control & 1))
            continue;
        size_t offset = 4;
        if (control & 2)
            offset += 1 + packet[4];
        if (offset >= sizeof packet)
            goto done;
        const uint8_t *data = packet + offset;
        size_t bytes = sizeof packet - offset;
        if (video_pid < 0 && start && bytes >= 4 &&
            !data[0] && !data[1] && data[2] == 1 && (data[3] & 0xf0) == 0xe0)
            video_pid = pid;
        if (pid != video_pid)
            continue;
        if ((packet[1] & 0x80) || (packet[3] & 0xc0))
            goto done;
        int32_t counter = packet[3] & 15;
        if (continuity == counter)
            continue;
        if (continuity >= 0 && counter != ((continuity + 1) & 15))
            goto done;
        continuity = counter;
        if (start) {
            if (pes.remaining || pes.header_bytes < pes.header_size)
                goto done;
            pes = (struct pes){ .header_size = 9 };
        }
        if (pes_payload(&pes, &data, &bytes))
            goto done;

        if (bytes > capacity - reader->size) {
            if (capacity > SIZE_MAX / 2) {
                rc = -EOVERFLOW;
                goto done;
            }
            capacity = capacity ? 2 * capacity : 4096;
            void *data_buffer = realloc(reader->data, capacity);
            if (!data_buffer) {
                rc = -ENOMEM;
                goto done;
            }
            reader->data = data_buffer;
        }
        if (bytes) {
            memcpy(reader->data + reader->size, data, bytes);
            reader->size += bytes;
        }
    }
    if (ferror(file))
        rc = -EIO;
    else if (!got && reader->size && !pes.remaining && pes.header_bytes == pes.header_size)
        rc = 0;
done:
    fclose(file);
    if (rc) {
        free(reader->data);
        *reader = (struct mpeg2_reader){0};
    }
    return rc;
}

static void quant_matrix_raster(uint8_t out[64], const guint8 zigzag[64])
{
    gst_mpeg_video_quant_matrix_get_raster_from_zigzag(out, zigzag);
}

static int32_t read_sequence(struct mpeg2_reader *reader, const GstMpegVideoPacket *packet)
{
    GstMpegVideoSequenceHdr header = {0};
    if (!gst_mpeg_video_packet_parse_sequence_header(packet, &header))
        return -EINVAL;
    nvdec_mpeg2_pic_s *sequence = &reader->sequence;
    reader->progressive_420 = reader->mpeg1;
    sequence->FrameWidth = header.width;
    sequence->FrameHeight = header.height;
    quant_matrix_raster(sequence->quant_mat_8x8intra, header.intra_quantizer_matrix);
    quant_matrix_raster(sequence->quant_mat_8x8nonintra, header.non_intra_quantizer_matrix);
    return 0;
}

static int32_t read_extension(struct mpeg2_reader *reader, struct mpeg2_picture *picture,
                          int32_t have_picture, int32_t *have_coding,
                          const GstMpegVideoPacket *packet, uint32_t extension)
{
    nvdec_mpeg2_pic_s *setup = &picture->setup;
    switch (extension) {
    case 1: {
        if (have_picture)
            return -EINVAL;
        GstMpegVideoSequenceExt ext = {0};
        if (!gst_mpeg_video_packet_parse_sequence_extension(packet, &ext))
            return -EINVAL;
        reader->progressive_420 = ext.progressive && ext.chroma_format == 1 &&
                                  !ext.horiz_size_ext && !ext.vert_size_ext;
        break;
    }
    case 3: {
        GstMpegVideoQuantMatrixExt ext = {0};
        if (!gst_mpeg_video_packet_parse_quant_matrix_extension(packet, &ext))
            return -EINVAL;
        nvdec_mpeg2_pic_s *sequence = &reader->sequence;
        if (ext.load_intra_quantiser_matrix)
            quant_matrix_raster(sequence->quant_mat_8x8intra, ext.intra_quantiser_matrix);
        if (ext.load_non_intra_quantiser_matrix)
            quant_matrix_raster(sequence->quant_mat_8x8nonintra, ext.non_intra_quantiser_matrix);
        /* The firmware's 4:2:0 descriptor has only one matrix of each kind. */
        uint8_t chroma[64];
        if (ext.load_chroma_intra_quantiser_matrix) {
            quant_matrix_raster(chroma, ext.chroma_intra_quantiser_matrix);
            if (memcmp(chroma, sequence->quant_mat_8x8intra, sizeof chroma))
                return -ENOTSUP;
        }
        if (ext.load_chroma_non_intra_quantiser_matrix) {
            quant_matrix_raster(chroma, ext.chroma_non_intra_quantiser_matrix);
            if (memcmp(chroma, sequence->quant_mat_8x8nonintra, sizeof chroma))
                return -ENOTSUP;
        }
        if (have_picture) {
            memcpy(setup->quant_mat_8x8intra, sequence->quant_mat_8x8intra, 64);
            memcpy(setup->quant_mat_8x8nonintra, sequence->quant_mat_8x8nonintra, 64);
        }
        break;
    }
    case 8: {
        if (!have_picture || *have_coding)
            return -EINVAL;
        GstMpegVideoPictureExt ext = {0};
        if (!gst_mpeg_video_packet_parse_picture_extension(packet, &ext))
            return -EINVAL;
        setup->f_code[0] = ext.f_code[0][0];
        setup->f_code[1] = ext.f_code[0][1];
        setup->f_code[2] = ext.f_code[1][0];
        setup->f_code[3] = ext.f_code[1][1];
        setup->intra_dc_precision = ext.intra_dc_precision;
        setup->picture_structure = ext.picture_structure;
        setup->top_field_first = ext.top_field_first;
        setup->frame_pred_frame_dct = ext.frame_pred_frame_dct;
        setup->concealment_motion_vectors = ext.concealment_motion_vectors;
        setup->q_scale_type = ext.q_scale_type;
        setup->intra_vlc_format = ext.intra_vlc_format;
        setup->alternate_scan = ext.alternate_scan;
        if (setup->picture_structure != 3 || ext.repeat_first_field || !ext.progressive_frame)
            return -ENOTSUP;
        *have_coding = 1;
        break;
    }
    }
    return 0;
}

static size_t start_code(const uint8_t *data, size_t size, size_t offset)
{
    for (size_t i = offset; i + 3 < size; ++i)
        if (!data[i] && !data[i + 1] && data[i + 2] == 1)
            return i;
    return size;
}

int32_t mpeg2_next_picture(struct mpeg2_reader *reader, struct mpeg2_picture *picture)
{
    int32_t have_picture = 0, have_coding = 0;
    *picture = (struct mpeg2_picture){0};
    size_t pos = reader->cursor;
    while (pos < reader->size) {
        if (pos > G_MAXUINT)
            return -EOVERFLOW;
        GstMpegVideoPacket packet = {0};
        if (!gst_mpeg_video_parse(&packet, reader->data, reader->size, (guint)pos)) {
            pos = reader->size;
            break;
        }
        uint32_t code = packet.type;
        int32_t is_slice = code >= 1 && code <= 0xaf;
        size_t packet_start = packet.offset - 4;
        if (have_picture && ((picture->slices && !is_slice) ||
                             code == 0 || code == 0xb3 || code == 0xb8 || code == 0xb7)) {
            pos = packet_start;
            break;
        }
        size_t payload = packet.size < 0 ? reader->size - packet.offset : (size_t)packet.size;
        int32_t rc = 0;
        if (code == 0xb3) {
            rc = read_sequence(reader, &packet);
        } else if (code == 0xb5) {
            if (reader->mpeg1)
                return -ENOTSUP;
            if (!payload)
                return -EINVAL;
            rc = read_extension(reader, picture, have_picture, &have_coding, &packet,
                                reader->data[packet.offset] >> 4);
        } else if (code == 0) {
            if (!reader->progressive_420)
                return -ENOTSUP;
            GstMpegVideoPictureHdr header = {0};
            if (!gst_mpeg_video_packet_parse_picture_header(&packet, &header))
                return -EINVAL;
            picture->setup = reader->sequence;
            picture->setup.picture_coding_type = header.pic_type;
            if (picture->setup.picture_coding_type < MPEG2_PICTURE_I ||
                picture->setup.picture_coding_type > MPEG2_PICTURE_B)
                return -ENOTSUP;
            if (reader->mpeg1) {
                nvdec_mpeg2_pic_s *setup = &picture->setup;
                setup->picture_structure = 3;
                setup->frame_pred_frame_dct = 1;
                memset(setup->f_code, 15, sizeof setup->f_code);
                if (setup->picture_coding_type != MPEG2_PICTURE_I) {
                    setup->full_pel_fwd_vector = header.full_pel_forward_vector;
                    setup->f_code[0] = setup->f_code[1] = header.f_code[0][0];
                    if (!setup->f_code[0])
                        return -EINVAL;
                }
                if (setup->picture_coding_type == MPEG2_PICTURE_B) {
                    setup->full_pel_bwd_vector = header.full_pel_backward_vector;
                    setup->f_code[2] = setup->f_code[3] = header.f_code[1][0];
                    if (!setup->f_code[2])
                        return -EINVAL;
                }
                have_coding = 1;
            }
            have_picture = 1;
        } else if (is_slice) {
            if (!have_coding || !payload)
                return -EINVAL;
            if (!picture->slices)
                picture->slices = reader->data + packet_start;
            ++picture->setup.slice_count;
            picture->slice_bytes = (reader->data + packet.offset + payload) - picture->slices;
        }
        if (rc)
            return rc;
        if (packet.size < 0) {
            pos = reader->size;
            break;
        }
        pos = packet.offset + packet.size;
    }
    reader->cursor = pos;
    if (!have_picture)
        return 0;
    return picture->slices ? 1 : -EINVAL;
}

int32_t mpeg2_fill_slices(const struct mpeg2_picture *picture, uint32_t *offsets,
                      size_t offset_capacity, uint8_t *stream, size_t stream_capacity)
{
    static const uint8_t eos[16] = { 0,0,1,0xb7,0,0,0,0, 0,0,1,0xb7,0,0,0,0 };
    size_t size = picture->slice_bytes;
    uint32_t count = picture->setup.slice_count;
    if (size > INT32_MAX - sizeof eos || size + sizeof eos > stream_capacity ||
        count >= offset_capacity)
        return -EOVERFLOW;
    size_t pos = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (pos == size)
            return -EINVAL;
        offsets[i] = pos;
        pos = start_code(picture->slices, size, pos + 4);
    }
    if (pos != size)
        return -EINVAL;
    offsets[count] = size;
    memcpy(stream, picture->slices, size);
    memcpy(stream + size, eos, sizeof eos);
    return size + sizeof eos;
}
