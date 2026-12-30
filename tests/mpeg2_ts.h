#ifndef MPEG2_TS_H
#define MPEG2_TS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <classes/video/nvdec_drv.h>

enum mpeg2_picture_type { MPEG2_PICTURE_I = 1, MPEG2_PICTURE_P, MPEG2_PICTURE_B };

struct mpeg2_reader {
    uint8_t *data;
    size_t size;
    size_t cursor;
    nvdec_mpeg2_pic_s sequence;
    int32_t progressive_420;
    bool mpeg1;
};

struct mpeg2_picture {
    nvdec_mpeg2_pic_s setup;
    const uint8_t *slices;
    size_t slice_bytes;
};

int32_t mpeg2_read_ts(const char *path, struct mpeg2_reader *reader);
/* Returns one picture, zero at EOF, or a negative errno. */
int32_t mpeg2_next_picture(struct mpeg2_reader *reader, struct mpeg2_picture *picture);
int32_t mpeg2_fill_slices(const struct mpeg2_picture *picture, uint32_t *offsets,
                      size_t offset_capacity, uint8_t *stream, size_t stream_capacity);

#endif
