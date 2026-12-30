#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <drm_fourcc.h>

#include "context.h"
#include "submit.h"
#include "nvdec/nvdec.h"
#include "nvdec/mpeg2_mspdec.h"
#include "rm/video_classes.h"
#include "driver.h"
#include "video/mpeg2.h"
#include "mpeg2_ts.h"

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static struct VADriverVTable vt;
static struct VADriverContext va = { .vtable = &vt };
static VAContextID context;
static VASurfaceID targets[3];
static nv_surface *surfaces[3];
static nvdec_mpeg2_pic_s expected;
static uint8_t bytes[1024 * 1024];
static uint32_t offsets[4096];
static uint32_t submissions;

static uint32_t opens, closes, retire_calls;
static bool reject_picture;
static bool expect_local_prediction;
static bool fail_retire_once;
static bool pending_teardown;
static uint32_t pending_teardown_retire;

static int32_t fake_open(nv_decoder *dec)
{
    CHECK(!dec->opened);
    ++opens;
    return 0;
}

static void fake_close(nv_decoder *dec)
{
    CHECK(dec->opened);
    ++closes;
}

static int32_t fake_retire(nv_decoder *dec, nv_job *job)
{
    (void)dec;
    (void)job;
    ++retire_calls;
    if (fail_retire_once) {
        fail_retire_once = false;
        return -EIO;
    }
    return 0;
}

static int32_t compare_any(nv_decoder *dec, const nv_picture *pic,
                       const nv_bindings *bindings, nv_job *job)
{
    (void)pic;
    (void)bindings;
    (void)job;
    ++dec->sequence;
    return 0;
}

static int32_t compare_picture(nv_decoder *dec, const nv_picture *picture,
                           const nv_bindings *bindings, nv_job *job)
{
    (void)job;
    const nv_picture_mpeg2 *pic = (const nv_picture_mpeg2 *)picture;
    const nv_bitstream *stream = &picture->stream;
    CHECK(dec->opened && picture->target == surfaces[0]);
    CHECK(surfaces[0]->decode == surfaces[0]->presentation);
    CHECK(bindings->target.layout == &surfaces[0]->decode->spec.layout);
    CHECK(bindings->target.va == surfaces[0]->decode->objects[0].gpu.va);
    CHECK(bindings->output == NV_OUTPUT_DIRECT && !bindings->display.size &&
          bindings->presentation.va == bindings->target.va);
    CHECK(bindings->refs[MPEG2_FORWARD].va == (picture->refs[MPEG2_FORWARD] ?
                                           surfaces[1]->decode->objects[0].gpu.va : 0));
    CHECK(bindings->refs[MPEG2_BACKWARD].va == (picture->refs[MPEG2_BACKWARD] ?
                                            surfaces[2]->decode->objects[0].gpu.va : 0));
    ++dec->sequence;
    if (reject_picture) {
        return -EIO;
    }
    CHECK(picture->coded.width == (uint32_t)expected.FrameWidth);
    CHECK(picture->coded.height == (uint32_t)expected.FrameHeight);
    bool local = expected.picture_coding_type == MPEG2_PICTURE_I || expect_local_prediction;
    CHECK(picture->refs[MPEG2_FORWARD] == (local ? nullptr : surfaces[1]));
    CHECK(picture->refs[MPEG2_BACKWARD] == (expected.picture_coding_type == MPEG2_PICTURE_B ?
                            surfaces[2] : nullptr));
    CHECK(!memcmp(&pic->setup, &expected, sizeof expected));
    CHECK(picture->part == (expected.picture_structure == 3 ? NV_FRAME :
                            expected.secondfield ? NV_SECOND_FIELD : NV_FIRST_FIELD));
    CHECK(stream->count == expected.slice_count);
    CHECK(stream->size == expected.stream_len);
    CHECK(!memcmp(stream->data, bytes, stream->size));
    CHECK(!memcmp(stream->offsets, offsets, (stream->count + 1) * sizeof *offsets));
    ++submissions;
    return VA_STATUS_SUCCESS;
}

/* Destroy every client buffer immediately, including pending slice metadata. */
static VAStatus render(VABufferType type, void *data, uint32_t size, uint32_t count)
{
    VABufferID id;
    CHECK(vt.vaCreateBuffer(&va, context, type, size, count, data, &id) == 0);
    VAStatus status = vt.vaRenderPicture(&va, context, &id, 1);
    CHECK(vt.vaDestroyBuffer(&va, id) == 0);
    return status;
}

static VAPictureParameterBufferMPEG2 parameters(void)
{
    VAPictureParameterBufferMPEG2 p = {
        .horizontal_size = expected.FrameWidth,
        .vertical_size = expected.FrameHeight,
        .forward_reference_picture = targets[1],
        .backward_reference_picture = targets[2],
        .picture_coding_type = expected.picture_coding_type,
        .picture_coding_extension.bits = {
            .progressive_frame = 1,
            .picture_structure = expected.picture_structure,
            .intra_dc_precision = expected.intra_dc_precision,
            .top_field_first = expected.top_field_first,
            .frame_pred_frame_dct = expected.frame_pred_frame_dct,
            .concealment_motion_vectors = expected.concealment_motion_vectors,
            .q_scale_type = expected.q_scale_type,
            .intra_vlc_format = expected.intra_vlc_format,
            .alternate_scan = expected.alternate_scan,
        },
    };
    for (int32_t i = 0; i < 4; ++i) {
        p.f_code = (p.f_code << 4) | expected.f_code[i];
    }
    return p;
}

#ifdef HAVE_MPEG2_TS
static void fixture(const char *path)
{
    struct mpeg2_reader reader = {0};
    CHECK(mpeg2_read_ts(path, &reader) == 0);
    struct mpeg2_picture parsed;
    uint32_t frames = 0;
    size_t total = 0;
    int32_t next;
    while ((next = mpeg2_next_picture(&reader, &parsed)) > 0) {
        expected = parsed.setup;
        int32_t len = mpeg2_fill_slices(&parsed, offsets, 4096, bytes, sizeof bytes);
        CHECK(len > 0);
        expected.stream_len = len;
        total += len;
        VAPictureParameterBufferMPEG2 p = parameters();
        VASliceParameterBufferMPEG2 *slices = calloc(expected.slice_count,
                                                     sizeof *slices);
        CHECK(slices);
        for (uint32_t i = 0; i < expected.slice_count; ++i) {
            slices[i].slice_data_offset = offsets[i];
            slices[i].slice_data_size = offsets[i + 1] - offsets[i];
        }
        CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
        CHECK(render(VAPictureParameterBufferType, &p, sizeof p, 1) == 0);
        CHECK(render(VASliceParameterBufferType, slices, sizeof *slices,
                     expected.slice_count) == 0);
        free(slices);
        CHECK(render(VASliceDataBufferType, (void *)parsed.slices,
                     parsed.slice_bytes, 1) == 0);
        CHECK(vt.vaEndPicture(&va, context) == 0);
        ++frames;
    }
    CHECK(next == 0 && frames && submissions == frames);
    printf("%s: %u matching descriptors and slice tables, %zu stream bytes\n",
           path, frames, total);
    free(reader.data);
}
#endif

static void check_assembly(nv_va_context *ctx)
{
    expected = (nvdec_mpeg2_pic_s){
        .FrameWidth = 640, .FrameHeight = 360, .picture_coding_type = MPEG2_PICTURE_B,
        .picture_structure = 3, .f_code = {1, 2, 3, 4},
        .slice_count = 1, .stream_len = 22,
    };
    VAIQMatrixBufferMPEG2 iq = { .load_intra_quantiser_matrix = 1 };
    for (uint32_t i = 0; i < 64; ++i) {
        iq.intra_quantiser_matrix[i] = i + 1;
    }
    /* Raster order for the input values 1 through 64 in MPEG zigzag order. */
    static const uint8_t raster[64] = {
         1,  2,  6,  7, 15, 16, 28, 29,
         3,  5,  8, 14, 17, 27, 30, 43,
         4,  9, 13, 18, 26, 31, 42, 44,
        10, 12, 19, 25, 32, 41, 45, 54,
        11, 20, 24, 33, 40, 46, 53, 55,
        21, 23, 34, 39, 47, 52, 56, 61,
        22, 35, 38, 48, 51, 57, 60, 62,
        36, 37, 49, 50, 58, 59, 63, 64,
    };
    memcpy(expected.quant_mat_8x8intra, raster, sizeof raster);
    memset(expected.quant_mat_8x8nonintra, 16, 64);
    memcpy(bytes, (uint8_t[]){0,0,1,1,42,43,0,0,1,0xb7,0,0,0,0,0,0,1,0xb7}, 18);
    offsets[1] = 6;
    VAPictureParameterBufferMPEG2 p = parameters();
    VASliceParameterBufferMPEG2 slice = { .slice_data_size = 6 };
    CHECK(vt.vaEndPicture(&va, context) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(vt.vaBeginPicture(&va, context, VA_INVALID_SURFACE) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(vt.vaEndPicture(&va, context) == VA_STATUS_ERROR_INVALID_PARAMETER);

    VABufferID ids[2];
    CHECK(vt.vaCreateBuffer(&va, context, VAPictureParameterBufferType,
                            sizeof p, 1, &p, &ids[0]) == 0);
    CHECK(vt.vaCreateBuffer(&va, context, VAIQMatrixBufferType,
                            sizeof iq, 1, &iq, &ids[1]) == 0);
    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
    CHECK(vt.vaRenderPicture(&va, context, ids, 2) == 0);
    CHECK(vt.vaDestroyBuffer(&va, ids[0]) == 0);
    CHECK(vt.vaDestroyBuffer(&va, ids[1]) == 0);
    CHECK(vt.vaRenderPicture(&va, context, ids, 1) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt.vaEndPicture(&va, context) == VA_STATUS_ERROR_OPERATION_FAILED);

    /* Both field orders use a single frame target and the usual references. */
    for (uint32_t frame = 0; frame < 3; ++frame) {
        p.picture_coding_extension.bits.progressive_frame = frame == 0;
        p.picture_coding_extension.bits.top_field_first = frame == 1;
        expected.top_field_first = frame == 1;
        CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
        CHECK(render(VAPictureParameterBufferType, &p, sizeof p, 1) == 0);
        if (frame < 2) {
            CHECK(render(VAIQMatrixBufferType, &iq, sizeof iq, 1) == 0);
        }
        /* Split a start code across buffers and skip a byte of leading padding. */
        uint32_t flags[] = {VA_SLICE_DATA_FLAG_BEGIN, VA_SLICE_DATA_FLAG_MIDDLE,
                            VA_SLICE_DATA_FLAG_END};
        for (int32_t i = 0; i < 3; ++i) {
            uint8_t fragment[] = {99, bytes[2 * i], bytes[2 * i + 1]};
            slice.slice_data_offset = 1;
            slice.slice_data_size = 2;
            slice.slice_data_flag = flags[i];
            CHECK(render(VASliceParameterBufferType, &slice, sizeof slice, 1) == 0);
            CHECK(render(VASliceDataBufferType, fragment, 1, sizeof fragment) == 0);
        }
        reject_picture = frame == 0;
        CHECK(vt.vaEndPicture(&va, context) ==
              (frame ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR));
        if (frame) {
            CHECK(vt.vaSyncSurface(&va, targets[0]) == VA_STATUS_SUCCESS);
        }
        CHECK(ctx->decoder.coded.height == (frame ? 360 : 0));
        if (!frame) {
            void *info = nullptr;
            CHECK(vt.vaQuerySurfaceError(&va, targets[0],
                                         VA_STATUS_ERROR_DECODING_ERROR,
                                         &info) == VA_STATUS_SUCCESS);
            VASurfaceDecodeMBErrors *record = info;
            CHECK(record && record[0].status == 1 &&
                  record[0].decode_error_type == VADecodeMBError &&
                  record[1].status == -1);
            CHECK(vt.vaSyncSurface2(&va, targets[0], 0) ==
                  VA_STATUS_ERROR_DECODING_ERROR);
        }
    }
    CHECK(submissions == 2);

    VAPictureParameterBufferMPEG2 field = p;
    VASliceParameterBufferMPEG2 whole = { .slice_data_size = 6 };
    for (uint32_t first = 1; first <= 2; ++first) {
        field.picture_coding_extension.bits.picture_structure = first;
        field.picture_coding_extension.bits.is_first_field = 0;
        CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
        CHECK(render(VAPictureParameterBufferType, &field, sizeof field, 1) ==
              VA_STATUS_ERROR_INVALID_PARAMETER);
        for (uint32_t second = 0; second <= 1; ++second) {
            if (second) {
                /* Same parity cannot complete the pending field. */
                field.picture_coding_extension.bits.is_first_field = 0;
                CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
                CHECK(render(VAPictureParameterBufferType, &field, sizeof field, 1) ==
                      VA_STATUS_ERROR_INVALID_PARAMETER);
            }
            if (first == 1) {
                expected.picture_coding_type = second ? MPEG2_PICTURE_P : MPEG2_PICTURE_I;
                field.picture_coding_type = expected.picture_coding_type;
                field.forward_reference_picture = VA_INVALID_SURFACE;
                expect_local_prediction = second;
            }
            expected.picture_structure = second ? 3 - first : first;
            expected.secondfield = second;
            field.picture_coding_extension.bits.picture_structure = expected.picture_structure;
            field.picture_coding_extension.bits.is_first_field = !second;
            CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
            CHECK(render(VAPictureParameterBufferType, &field, sizeof field, 1) == 0);
            CHECK(render(VASliceParameterBufferType, &whole, sizeof whole, 1) == 0);
            CHECK(render(VASliceDataBufferType, bytes, 6, 1) == 0);
            CHECK(vt.vaEndPicture(&va, context) == 0);
            CHECK(vt.vaSyncSurface(&va, targets[0]) == VA_STATUS_SUCCESS);
        }
        expected.picture_coding_type = MPEG2_PICTURE_B;
        expect_local_prediction = false;
        field = p;
    }
    CHECK(submissions == 6);
    expected.picture_structure = 3;
    expected.secondfield = 0;

    /* Fits the context but exceeds the target's 640x368 storage. */
    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
    p.vertical_size = 480;
    CHECK(render(VAPictureParameterBufferType, &p, sizeof p, 1) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(ctx->decoder.coded.height == 360);
    p.vertical_size = 360;

    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
    CHECK(render(VAPictureParameterBufferType, &p, sizeof p, 1) == 0);
    slice.slice_data_offset = 0;
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
    CHECK(render(VASliceParameterBufferType, &slice, sizeof slice, 1) == 0);
    CHECK(render(VASliceDataBufferType, bytes, 6, 1) == 0);
    CHECK(vt.vaEndPicture(&va, context) == VA_STATUS_ERROR_INVALID_PARAMETER);

    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_END;
    CHECK(render(VASliceParameterBufferType, &slice, sizeof slice, 1) == 0);
    CHECK(render(VASliceDataBufferType, bytes, 6, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slice.slice_data_offset = UINT32_MAX;
    CHECK(render(VASliceParameterBufferType, &slice, sizeof slice, 1) == 0);
    CHECK(render(VASliceDataBufferType, bytes, 6, 1) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
    p.backward_reference_picture = VA_INVALID_SURFACE;
    CHECK(render(VAPictureParameterBufferType, &p, sizeof p, 1) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(vt.vaBeginPicture(&va, context, targets[0]) == 0);
    /* Destroy an unfinished picture in main. */
}

/* Exercise the AV1-style two-target contract without a hardware codec. */
static int32_t check_outputs(nv_decoder *dec, const nv_picture *pic, const nv_bindings *bindings, nv_job *job)
{
    (void)job;
    CHECK(pic->target == surfaces[0] && pic->display_target == surfaces[1]);
    CHECK(pthread_mutex_trylock(&pic->target->lock) == EBUSY);
    CHECK(pthread_mutex_trylock(&pic->display_target->lock) == EBUSY);
    CHECK(bindings->target.va == bindings->clean_presentation.va);
    CHECK(bindings->display.va == bindings->presentation.va);
    CHECK(bindings->target.va != bindings->display.va);
    ++dec->sequence;
    return reject_picture ? -EIO : 0;
}

static void check_display_target(nv_va_context *ctx, nv_decoder_ops *ops)
{
    /* check_assembly left an unfinished picture pinned until context teardown. */
    nv_picture *pic = ctx->picture;
    pic->coded = (nv_dimensions){ 640, 360 };
    CHECK(nv_va_set_display_target(ctx, targets[0]) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(nv_va_set_display_target(ctx, VA_INVALID_ID) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(!nv_va_set_display_target(ctx, targets[1]));
    CHECK(nv_va_set_display_target(ctx, targets[2]) == VA_STATUS_ERROR_INVALID_PARAMETER);
    ops->plan = nvdec_plan_display_nv12;
    ops->decode = check_outputs;
    ops->retire = fake_retire;
    pic->refs[0] = surfaces[1];
    CHECK(nv_va_submit_picture(ctx, pic) == VA_STATUS_ERROR_INVALID_SURFACE);
    pic->refs[0] = nullptr;
    uint64_t generation = surfaces[1]->generation;
    reject_picture = true;
    CHECK(nv_va_submit_picture(ctx, pic) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(!surfaces[0]->decode->accesses && !surfaces[1]->presentation->accesses);
    CHECK(surfaces[0]->error.type == NV_DECODE_ERROR_MB && surfaces[1]->error.type == NV_DECODE_ERROR_MB);
    CHECK(surfaces[1]->decode && !surfaces[1]->display);
    reject_picture = false;
    CHECK(!nv_va_submit_picture(ctx, pic));
    CHECK(surfaces[0]->error.type == NV_DECODE_ERROR_NONE && surfaces[1]->error.type == NV_DECODE_ERROR_NONE);
    CHECK(surfaces[1]->writer_id == context && surfaces[1]->generation == generation + 2);
    CHECK(!surfaces[1]->decode && surfaces[1]->display == surfaces[1]->presentation);
    CHECK(surfaces[0]->decode && !surfaces[0]->display);
    CHECK(vt.vaSyncSurface(&va, targets[1]) == VA_STATUS_SUCCESS);

    /* Submission publishes pending state and retires on vaSyncSurface. */
    uint32_t before = retire_calls;
    CHECK(nv_va_submit_picture(ctx, pic) == VA_STATUS_SUCCESS);
    CHECK(retire_calls == before);
    CHECK(surfaces[1]->content == NV_CONTENT_PENDING && surfaces[1]->pending_job != 0);
    CHECK(vt.vaSyncSurface(&va, targets[1]) == VA_STATUS_SUCCESS);
    CHECK(retire_calls == before + 1);
    CHECK(surfaces[1]->content == NV_CONTENT_READY && surfaces[1]->pending_job == 0);

    /* A separately exported display target also requires completion. */
    ctx->drv->wait_on_end_picture = true;
    surfaces[1]->exported = true;
    CHECK(!nv_va_submit_picture(ctx, pic));
    CHECK(!surfaces[0]->pending_job && !surfaces[1]->pending_job && retire_calls == before + 2);
    ctx->drv->wait_on_end_picture = false;

    /* A foreign reader of the second output blocks the whole transaction.
     * The first output remains available, with no provisional write left. */
    nv_va_context foreign = {
        .drv = ctx->drv, .id = ctx->id + 1, .refs = 1, .config = ctx->config,
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .decoder = { .ops = ops, .opened = true, .dev = ctx->decoder.dev },
    };
    nv_job *reader = nv_job_create();
    CHECK(reader);
    reader->ctx = &foreign;
    CHECK(!nv_job_add_storage(reader, surfaces[1]->presentation, NV_DECODE_READ));
    CHECK(!nv_job_reserve_storage(&ctx->drv->jobs, reader, nullptr));
    uint32_t sequence = ctx->decoder.sequence;
    uint64_t original = surfaces[0]->generation;
    CHECK(nv_va_submit_picture(ctx, pic) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(ctx->decoder.sequence == sequence && surfaces[0]->generation == original);
    CHECK(!surfaces[0]->decode->accesses && !surfaces[0]->pending_job);
    CHECK(surfaces[1]->presentation->accesses == &reader->accesses[0]);
    nv_job_release_storage(reader);
    nv_job_unref(reader);

    /* A dependent job fails when its pending producer fails, even if its own
     * fence and status would otherwise look successful. */
    ops->plan = nvdec_plan_nv12;
    ops->decode = compare_any;
    ops->retire = fake_retire;
    nv_surface *saved_display = pic->display_target;
    nv_surface *saved_target = pic->target;
    pic->display_target = nullptr;
    pic->target = surfaces[0];
    pic->refs[0] = nullptr;
    pic->part = NV_FRAME;
    fail_retire_once = true;
    before = retire_calls;
    CHECK(nv_va_submit_picture(ctx, pic) == VA_STATUS_SUCCESS);
    CHECK(surfaces[0]->content == NV_CONTENT_PENDING && surfaces[0]->pending_job != 0);
    uint64_t producer = surfaces[0]->pending_job;
    pic->target = surfaces[1];
    pic->refs[MPEG2_FORWARD] = surfaces[0];
    CHECK(nv_va_submit_picture(ctx, pic) == VA_STATUS_SUCCESS);
    CHECK(surfaces[1]->content == NV_CONTENT_PENDING && surfaces[1]->pending_job != 0);
    CHECK(surfaces[1]->pending_job != producer);
    CHECK(vt.vaSyncSurface(&va, targets[1]) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(retire_calls == before + 1);
    CHECK(surfaces[0]->content == NV_CONTENT_FAILED &&
          surfaces[0]->error.type == NV_DECODE_ERROR_MB);
    CHECK(surfaces[1]->content == NV_CONTENT_FAILED &&
          surfaces[1]->error.type == NV_DECODE_ERROR_MB);
    CHECK(surfaces[0]->pending_job == 0 && surfaces[1]->pending_job == 0);
    CHECK(!surfaces[0]->decode->accesses && !surfaces[1]->decode->accesses);
    pic->refs[MPEG2_FORWARD] = nullptr;
    pic->target = saved_target;
    pic->display_target = saved_display;

    /* Two prediction slots share a pin. Retiring the job lets another
     * context write immediately, even if the completed job remains pinned. */
    nv_picture read = { .target = surfaces[0], .coded = pic->coded, .refs = { surfaces[2], surfaces[2] } };
    CHECK(!nv_va_submit_picture(ctx, &read));
    nv_job *held = nv_job_registry_get(&ctx->drv->jobs, surfaces[0]->pending_job);
    CHECK(held && held->storage_count == 2 && held->references[0] == held->references[1]);
    nv_picture overwrite = { .target = surfaces[2], .coded = pic->coded };
    CHECK(nv_va_submit_picture(&foreign, &overwrite) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(!foreign.decoder.sequence && !surfaces[2]->pending_job);
    CHECK(vt.vaSyncSurface(&va, targets[0]) == VA_STATUS_SUCCESS);
    CHECK(!nv_va_submit_picture(&foreign, &overwrite));
    CHECK(surfaces[2]->writer_id == foreign.id && foreign.decoder.sequence == 1);
    CHECK(vt.vaSyncSurface(&va, targets[2]) == VA_STATUS_SUCCESS);
    CHECK(foreign.refs == 1);
    pthread_mutex_destroy(&foreign.lock);
    nv_job_unref(held);

    /* Error queries retire a pending write before reporting its error. */
    ops->plan = nvdec_plan_nv12;
    ops->decode = compare_any;
    ops->retire = fake_retire;
    pic->display_target = nullptr;
    pic->target = surfaces[2];
    pic->refs[0] = nullptr;
    pic->part = NV_FRAME;
    fail_retire_once = true;
    before = retire_calls;
    CHECK(nv_va_submit_picture(ctx, pic) == VA_STATUS_SUCCESS);
    CHECK(surfaces[2]->pending_job != 0);
    void *error_info = nullptr;
    CHECK(vt.vaQuerySurfaceError(&va, targets[2], VA_STATUS_ERROR_DECODING_ERROR,
                                 &error_info) == VA_STATUS_SUCCESS);
    VASurfaceDecodeMBErrors *records = error_info;
    CHECK(records && records[0].status == 1 &&
          records[0].decode_error_type == VADecodeMBError &&
          records[1].status == -1);
    CHECK(retire_calls == before + 1);
    CHECK(surfaces[2]->content == NV_CONTENT_FAILED &&
          surfaces[2]->pending_job == 0);
    pic->target = saved_target;
    pic->display_target = saved_display;

    /* Only previously exported outputs need the implicit end-picture wait. */
    ctx->drv->wait_on_end_picture = true;
    before = retire_calls;
    nv_picture output = { .target = surfaces[2], .coded = pic->coded };
    CHECK(!nv_va_submit_picture(ctx, &output));
    CHECK(surfaces[2]->pending_job && retire_calls == before);
    CHECK(!vt.vaSyncSurface(&va, targets[2]));
    surfaces[2]->exported = true;
    CHECK(!nv_va_submit_picture(ctx, &output));
    CHECK(!surfaces[2]->pending_job && retire_calls == before + 2);
    fail_retire_once = true;
    CHECK(nv_va_submit_picture(ctx, &output) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(!surfaces[2]->pending_job && surfaces[2]->content == NV_CONTENT_FAILED);
    ctx->drv->wait_on_end_picture = false;

    /* Leave one async job pending for context destruction to drain. */
    ops->plan = nvdec_plan_nv12;
    ops->decode = compare_any;
    ops->retire = fake_retire;
    pic->display_target = nullptr;
    pic->target = surfaces[2];
    pic->refs[0] = nullptr;
    pic->part = NV_FRAME;
    fail_retire_once = false;
    before = retire_calls;
    CHECK(nv_va_submit_picture(ctx, pic) == VA_STATUS_SUCCESS);
    CHECK(surfaces[2]->pending_job != 0);
    pending_teardown = true;
    pending_teardown_retire = before + 1;
    pic->target = saved_target;
    pic->display_target = saved_display;
}

static void check_mspdec_workspace(void)
{
    /* R470.256.02 on GK104, MSVLD method 0x60c and MSPDEC setup +0x24. */
    static const struct {
        nv_dimensions coded;
        uint32_t ring_bytes, bucket_units;
    } traces[] = {
        { { 96, 64 }, 0x10000, 18 },
        { { 284, 160 }, 0x2af00, 54 },
        { { 640, 360 }, 0xe1200, 120 },
        { { 720, 480 }, 0x13c500, 135 },
        { { 1280, 720 }, 0x359700, 240 },
        { { 1920, 1080 }, 0x769400, 360 },
        { { 3840, 2160 }, 0x1d93900, 720 },
        { { 3840, 2176 }, 0x1d93b00, 720 },
    };
    mpeg2_mspdec_workspace w;
    nv_bitstream stream = { .count = 23, .size = 12345 };
    for (size_t i = 0; i < sizeof traces / sizeof *traces; ++i) {
        CHECK(!mpeg2_mspdec_layout(traces[i].coded, &stream, &w));
        CHECK(w.ring_bytes == traces[i].ring_bytes);
        CHECK(w.bucket_bytes == traces[i].bucket_units * 256);
        CHECK(w.setup == w.ring + w.ring_bytes);
        CHECK(w.stream >= w.setup + 0x180 + (stream.count + 1) * sizeof(uint32_t));
        CHECK(w.bytes >= w.stream + stream.size);
        CHECK(!((w.ring | w.setup | w.stream | w.bytes) & 255));
        CHECK(w.parse_control == 0xb0171);
    }

    nv_dimensions coded = { 3840, 2176 };
    stream.size = 13302990;
    stream.count = 4096;
    CHECK(!mpeg2_mspdec_layout(coded, &stream, &w));
    CHECK(w.parse_control == 0x1b0001);
    CHECK(w.bytes >= w.stream + stream.size);
    stream.count = 8191;
    CHECK(!mpeg2_mspdec_layout(coded, &stream, &w));
    CHECK(w.parse_control == 0x1bfff1);
    CHECK(w.stream >= w.setup + 0x180 + 8192 * sizeof(uint32_t));
    stream.count++;
    CHECK(mpeg2_mspdec_layout(coded, &stream, &w) == -E2BIG);
    stream.count = 1;
    coded.height = 4096;
    CHECK(mpeg2_mspdec_layout(coded, &stream, &w) == -E2BIG);
}

int32_t main(int32_t argc, char **argv)
{
    check_mspdec_workspace();
    rm_device dev = {0};
    dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12);
    nv_driver drv = { .rm = &dev };
    dev.profile.decoder = NVCFB0_VIDEO_DECODER;
    nv_drm_device_info info = {0};
    nv_presentation_init(&drv.presentation, &dev, NV_PRESENTATION_SAME_GPU, &info, false);
    nv_decode_caps caps = {0};
    caps.codecs[NV_DECODE_CODEC_MPEG2] = (nv_decode_codec_caps){
        .supported = true, .max_width = 4096, .max_height = 4096,
        .max_surface_width = 4096, .max_surface_height = 4096,
        .max_bit_depth = 8, .chroma = NV_DECODE_CHROMA_420,
    };
    CHECK(nv_va_profiles_resolve(&drv.profiles, &dev.profile, &caps, false) == 0);
    CHECK(pthread_mutex_init(&dev.rm_lock, nullptr) == 0);
    CHECK(pthread_mutex_init(&drv.lock, nullptr) == 0);
    CHECK(nv_va_surface_pool_init(&drv.surfaces, &drv) == 0);
    nv_va_init_vtable(&va, &drv);
    VAConfigID config;
    CHECK(vt.vaCreateConfig(&va, VAProfileMPEG2Main, VAEntrypointVLD,
                            nullptr, 0, &config) == 0);
    VAImageFormat format;
    int32_t formats;
    CHECK(vt.vaQueryImageFormats(&va, &format, &formats) == 0);
    CHECK(formats == 1 && format.fourcc == VA_FOURCC_NV12);
    uint32_t count = 0;
    CHECK(vt.vaQuerySurfaceAttributes(&va, config, nullptr, &count) == 0);
    CHECK(count == 7);
    VASurfaceAttrib attrs[8];
    count = 1;
    CHECK(vt.vaQuerySurfaceAttributes(&va, config, attrs, &count) ==
          VA_STATUS_ERROR_MAX_NUM_EXCEEDED);
    CHECK(count == 7);
    CHECK(vt.vaQuerySurfaceAttributes(&va, config, attrs, &count) == 0);
    CHECK(count == 7);
    CHECK(attrs[0].value.value.i == VA_FOURCC_NV12);
    /* Context limits, storage size and coded size are deliberately different. */
    CHECK(vt.vaCreateContext(&va, config, 1920, 1080, VA_PROGRESSIVE,
                             nullptr, 0, &context) == 0);
    CHECK(vt.vaDestroyConfig(&va, config) == 0);
    CHECK(vt.vaCreateSurfaces(&va, 640, 368, VA_RT_FORMAT_YUV420, 3, targets) == 0);
    rm_memory memory = { .kind = RM_MEMORY_KIND_LOCAL };
    for (int32_t i = 0; i < 3; ++i) {
        surfaces[i] = nv_va_surface_pool_get(&drv.surfaces, targets[i]);
        CHECK(surfaces[i]);
        /* Stand in for resident, already decoded reference pictures. */
        nv_surface_storage *storage = calloc(1, sizeof *storage);
        CHECK(storage);
        storage->objects[0].prime_fd = -1;
        storage->objects[0].gpu.va = (i + 1) * 0x100000;
        storage->objects[0].memory = &memory;
        atomic_init(&storage->refs, 2);
        CHECK(!nv_presentation_default(&drv.presentation, surfaces[i], &storage->spec));
        surfaces[i]->decode = storage;
        surfaces[i]->presentation = storage;
        surfaces[i]->writer_id = context;
        surfaces[i]->coded_width = 640;
        surfaces[i]->coded_height = 360;
    }
    VASurfaceStatus status;
    CHECK(vt.vaSyncSurface(&va, VA_INVALID_SURFACE) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(vt.vaSyncSurface(&va, targets[0]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaQuerySurfaceStatus(&va, targets[0], &status) == VA_STATUS_SUCCESS);
    CHECK(status == VASurfaceReady);
    pthread_mutex_lock(&surfaces[0]->lock);
    CHECK(vt.vaSyncSurface2(&va, targets[0], 0) == VA_STATUS_ERROR_TIMEDOUT);
    CHECK(vt.vaQuerySurfaceStatus(&va, targets[0], &status) == VA_STATUS_SUCCESS);
    CHECK(status == VASurfaceRendering);
    pthread_mutex_unlock(&surfaces[0]->lock);
    nv_va_context *ctx = nv_va_pool_get(&drv.contexts, context);
    CHECK(ctx);
    nv_decoder_ops fake = *ctx->decoder.ops;
    fake.open = fake_open;
    fake.close = fake_close;
    fake.decode = compare_picture;
    fake.retire = fake_retire;
    ctx->decoder.ops = &fake;
    if (argc > 1) {
#ifdef HAVE_MPEG2_TS
        fixture(argv[1]);
#else
        fprintf(stderr, "%s: TS fixtures require GStreamer codec parsers\n", argv[0]);
        return EXIT_FAILURE;
#endif
    } else {
        check_assembly(ctx);
        check_display_target(ctx, &fake);
    }
    CHECK(vt.vaDestroyContext(&va, context) == 0);
    if (pending_teardown) {
        CHECK(retire_calls == pending_teardown_retire);
        CHECK(surfaces[2]->content == NV_CONTENT_READY &&
              surfaces[2]->pending_job == 0);
    }
    CHECK(opens == 1 && closes == 1);
    for (int32_t i = 0; i < 3; ++i) {
        CHECK(surfaces[i]->refs == 2);
        CHECK(!surfaces[i]->presentation->accesses);
        surface_unref(surfaces[i]);
    }
    CHECK(vt.vaDestroySurfaces(&va, targets, 3) == 0);
    nv_va_pool_fini(&drv.contexts, nv_va_context_free);
    nv_va_pool_fini(&drv.buffers, nv_va_buffer_free);
    nv_va_pool_fini(&drv.configs, free);
    nv_va_surface_pool_fini(&drv.surfaces);
    pthread_mutex_destroy(&drv.lock);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}
