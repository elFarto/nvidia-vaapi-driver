/* Observe the displayed frames after filtering, including DRM PRIME hwmap.
 * Compare field order and repeats independently of packet timestamps. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <libavutil/avutil.h>
#include <libavutil/frame.h>

typedef struct AVCodecContext AVCodecContext;

int32_t avcodec_send_frame(AVCodecContext *ctx, const AVFrame *frame)
{
    int32_t (*send)(AVCodecContext *, const AVFrame *) = dlsym(RTLD_NEXT, "avcodec_send_frame");
    if (!send || (avutil_version() >> 16) != LIBAVUTIL_VERSION_MAJOR) {
        fprintf(stderr, "Cadence test needs headers matching the running FFmpeg\n");
        exit(EXIT_FAILURE);
    }
    int32_t rc = send(ctx, frame);
    if (!rc && frame) {
        int32_t detail = getenv("NV_TEST_CADENCE_DETAIL") != nullptr;
        if (!detail && frame->repeat_pict != 0 && frame->repeat_pict != 1) {
            fprintf(stderr, "Unexpected repeat count %d\n", frame->repeat_pict);
            exit(EXIT_FAILURE);
        }
        const char *fields = frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST ? "TBT" : "BTB";
        if (!(frame->flags & AV_FRAME_FLAG_INTERLACED)) {
            fields = "P";
        }
        FILE *out = fopen(getenv("NV_TEST_CADENCE"), "a");
        if (!out) {
            perror("opening field cadence");
            exit(EXIT_FAILURE);
        }
        /* MPEG-2 soft telecine retains field order on progressive pictures. */
        int32_t written = detail ? fprintf(out, "%c%c%d\n",
                                       frame->flags & AV_FRAME_FLAG_INTERLACED ? 'I' : 'P',
                                       frame->flags & AV_FRAME_FLAG_TOP_FIELD_FIRST ? 'T' : 'B',
                                       frame->repeat_pict)
                             : fprintf(out, "%.*s\n", 2 + frame->repeat_pict, fields);
        if (written < 0 || fclose(out)) {
            perror("writing field cadence");
            exit(EXIT_FAILURE);
        }
    }
    return rc;
}
