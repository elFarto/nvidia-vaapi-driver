#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>

#include "buffer.h"
#include "context.h"
#include "rm/video_classes.h"
#include "driver.h"
#include "quarantine.h"
#include "submit.h"

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static uint8_t probe_expected;
static uint32_t probe_calls;

static VAStatus probe_begin(nv_va_context *ctx)
{
    (void)ctx;
    return VA_STATUS_SUCCESS;
}

static VAStatus probe_process(nv_va_context *ctx, const nv_va_buffer *buffer)
{
    /* The parser must run without the driver lock, but with the buffer lock. */
    if (pthread_mutex_trylock(&ctx->drv->lock) != 0) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    pthread_mutex_unlock(&ctx->drv->lock);
    if (pthread_mutex_trylock((pthread_mutex_t *)&buffer->lock) == 0) {
        pthread_mutex_unlock((pthread_mutex_t *)&buffer->lock);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (!buffer->data || ((const uint8_t *)buffer->data)[0] != probe_expected) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    ++probe_calls;
    return VA_STATUS_SUCCESS;
}

static VAStatus probe_finish(nv_va_context *ctx)
{
    (void)ctx;
    return VA_STATUS_ERROR_INVALID_PARAMETER;
}

static void probe_release(nv_va_context *ctx, bool submitted)
{
    (void)ctx;
    (void)submitted;
}

static const nv_va_codec_ops probe_codec = {
    .picture_size = sizeof(nv_picture),
    .begin = probe_begin,
    .process_buffer = probe_process,
    .finish = probe_finish,
    .release = probe_release,
};

static void check_buffers(VADriverContextP ctx, VAContextID context)
{
    const struct VADriverVTable *vt = ctx->vtable;
    VABufferID ids[65];
    uint32_t data[] = {11, 22, 33};
    CHECK(vt->vaCreateBuffer(ctx, context, VAEncCodedBufferType, 4, 1,
                             nullptr, ids) ==
          VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
    CHECK(vt->vaCreateBuffer(ctx, context, VASliceDataBufferType, 0, 1,
                             nullptr, ids) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vt->vaCreateBuffer(ctx, context, VASliceParameterBufferType, 4, 3,
                             data, ids) == VA_STATUS_SUCCESS);
    data[0] = 99;
    void *ptr, *again;
    CHECK(vt->vaMapBuffer(ctx, ids[0], &ptr) == VA_STATUS_SUCCESS);
    for (size_t i = 1; i < sizeof ids / sizeof *ids; ++i) {
        CHECK(vt->vaCreateBuffer(ctx, context, VASliceDataBufferType, 1, 16,
                                 nullptr, &ids[i]) == VA_STATUS_SUCCESS);
    }
    CHECK(((uint32_t *)ptr)[0] == 11 && ((uint32_t *)ptr)[2] == 33);
    CHECK(vt->vaMapBuffer2(ctx, ids[0], &again, VA_MAPBUFFER_FLAG_READ) ==
          VA_STATUS_SUCCESS);
    CHECK(ptr == again);
    CHECK(vt->vaUnmapBuffer(ctx, ids[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaDestroyBuffer(ctx, ids[0]) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(vt->vaUnmapBuffer(ctx, ids[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaUnmapBuffer(ctx, ids[0]) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt->vaBufferSetNumElements(ctx, ids[0], 2) == VA_STATUS_SUCCESS);
    CHECK(vt->vaBufferSetNumElements(ctx, ids[0], 4) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    VABufferType type;
    uint32_t size, count;
    CHECK(vt->vaBufferInfo(ctx, ids[0], &type, &size, &count) ==
          VA_STATUS_SUCCESS);
    CHECK(type == VASliceParameterBufferType && size == 4 && count == 2);
    CHECK(vt->vaBufferSetNumElements(ctx, ids[0], 3) == VA_STATUS_SUCCESS);

    VABufferID stale = ids[0];
    CHECK(vt->vaDestroyBuffer(ctx, stale) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, context, VAPictureParameterBufferType,
                             sizeof(VAPictureParameterBufferMPEG2), 1,
                              nullptr, ids) == VA_STATUS_SUCCESS);
    CHECK(ids[0] != stale);
    CHECK(vt->vaMapBuffer(ctx, stale, &ptr) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt->vaDestroyBuffer(ctx, stale) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt->vaMapBuffer2(ctx, ids[0], &ptr, VA_MAPBUFFER_FLAG_WRITE) ==
          VA_STATUS_SUCCESS);
    memset(ptr, 42, sizeof(VAPictureParameterBufferMPEG2));
    CHECK(vt->vaUnmapBuffer(ctx, ids[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaDestroyContext(ctx, context) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, context, VASliceDataBufferType, 1, 8,
                             nullptr, &stale) == VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(vt->vaDestroyBuffer(ctx, ids[0]) == VA_STATUS_SUCCESS);
    /* Leave the other buffers live for termination. */
}

int32_t main(void)
{
    rm_device dev = {0};
    dev.profile.surface_formats = nv_format_bit(DRM_FORMAT_NV12);
    nv_driver drv = { .rm = &dev, .export_lock = PTHREAD_MUTEX_INITIALIZER };
    struct VADriverVTable table;
    struct VADriverContext ctx = { .vtable = &table };
    nv_va_init_vtable(&ctx, &drv);
    CHECK(pthread_mutex_init(&drv.lock, nullptr) == 0);
    CHECK(nv_va_surface_pool_init(&drv.surfaces, &drv) == 0);
    dev.profile.decoder = NVCFB0_VIDEO_DECODER;
    nv_drm_device_info info = {0};
    nv_presentation_init(&drv.presentation, &dev, NV_PRESENTATION_SAME_GPU, &info, false);
    nv_decode_caps caps = {0};
    caps.codecs[NV_DECODE_CODEC_MPEG2] = (nv_decode_codec_caps){
        .supported = true, .max_width = 4096, .max_height = 4096,
        .max_surface_width = 4096, .max_surface_height = 4096,
        .max_bit_depth = 8, .chroma = NV_DECODE_CHROMA_420,
    };
    caps.codecs[NV_DECODE_CODEC_HEVC] = caps.codecs[NV_DECODE_CODEC_MPEG2];
    CHECK(nv_va_profiles_resolve(&drv.profiles, &dev.profile, &caps, false) == 0);

    struct VADriverContext empty = {0};
    CHECK(table.vaBeginPicture(&empty, VA_INVALID_ID, VA_INVALID_SURFACE) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(table.vaSyncSurface(&empty, VA_INVALID_SURFACE) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(table.vaDestroyContext(nullptr, VA_INVALID_ID) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(table.vaMapBuffer(&ctx, VA_INVALID_ID, nullptr) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    VAContextID context, stale;
    CHECK(table.vaCreateContext(&ctx, VA_INVALID_ID, -1, 360, 0, nullptr, 0,
                                &context) == VA_STATUS_ERROR_INVALID_PARAMETER);
    VAConfigID config;
    VAEntrypoint unsupported;
    int32_t entries = -1;
    CHECK(table.vaQueryConfigEntrypoints(&ctx, VAProfileAV1Profile0, &unsupported,
                                         &entries) == VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    CHECK(entries == 0);
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileAV1Profile0, VAEntrypointVLD,
                                      nullptr, 0) == VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    CHECK(table.vaCreateConfig(&ctx, VAProfileAV1Profile0, VAEntrypointVLD,
                               nullptr, 0, &config) == VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    VAConfigAttrib attr = { VAConfigAttribRTFormat, VA_RT_FORMAT_YUV444 };
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               &attr, 1, &config) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    attr.value = VA_RT_FORMAT_YUV420;
    VAConfigAttrib config_attrs[] = {
        { VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420 },
        { VAConfigAttribDecSliceMode, VA_DEC_SLICE_MODE_NORMAL },
        { VAConfigAttribDecProcessing, VA_DEC_PROCESSING_NONE },
    };
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               config_attrs, 3, &config) == VA_STATUS_SUCCESS);
    config_attrs[1].value = VA_DEC_SLICE_MODE_BASE;
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               config_attrs, 3, &stale) ==
          VA_STATUS_ERROR_INVALID_VALUE);
    config_attrs[1].value = VA_DEC_SLICE_MODE_NORMAL;
    config_attrs[2].value = VA_DEC_PROCESSING;
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               config_attrs, 3, &stale) ==
          VA_STATUS_ERROR_INVALID_VALUE);
    config_attrs[2].value = VA_DEC_PROCESSING_NONE;
    config_attrs[0].type = VAConfigAttribEncryption;
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               config_attrs, 3, &stale) ==
          VA_STATUS_ERROR_ATTR_NOT_SUPPORTED);
    VAProfile profile;
    VAEntrypoint entry;
    int32_t count;
    CHECK(table.vaQueryConfigAttributes(&ctx, config, &profile, &entry,
                                        &attr, &count) == VA_STATUS_SUCCESS);
    CHECK(profile == VAProfileMPEG2Main && entry == VAEntrypointVLD);
    CHECK(count == 1 && attr.value == VA_RT_FORMAT_YUV420);

    CHECK(table.vaCreateContext(&ctx, config, 5000, 360, 0, nullptr, 0,
                                &context) ==
          VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    CHECK(table.vaCreateContext(&ctx, config, 640, 360, 0, nullptr, 0,
                                &stale) == VA_STATUS_SUCCESS);
    CHECK(table.vaDestroyContext(&ctx, stale) == VA_STATUS_SUCCESS);
    /* Context creation ignores the optional target hints. */
    VASurfaceID target = VA_INVALID_SURFACE;
    CHECK(table.vaCreateContext(&ctx, config, 640, 360, VA_PROGRESSIVE, &target,
                                1, &context) == VA_STATUS_SUCCESS);
    CHECK(table.vaDestroyContext(&ctx, stale) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    CHECK(table.vaDestroyConfig(&ctx, config) == VA_STATUS_SUCCESS);
    CHECK(table.vaCreateContext(&ctx, config, 640, 360, 0, nullptr, 0,
                                &stale) == VA_STATUS_ERROR_INVALID_CONFIG);
    check_buffers(&ctx, context);

    /* Both dimensions fit, but the last partial row takes the picture
     * beyond MPEG-4's 8192 macroblocks. Reject it before touching a target. */
    CHECK(rm_decode_caps_resolve(dev.profile.decoder, nullptr, 0, &caps) == 0);
    CHECK(nv_va_profiles_resolve(&drv.profiles, &dev.profile, &caps, false) == 0);
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG4Simple, VAEntrypointVLD,
                               nullptr, 0, &config) == VA_STATUS_SUCCESS);
    CHECK(table.vaCreateContext(&ctx, config, 2048, 1025, 0, nullptr, 0,
                                &context) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    CHECK(table.vaCreateContext(&ctx, config, 2048, 1024, 0, nullptr, 0,
                                &context) == VA_STATUS_SUCCESS);
    nv_va_context *mpeg4 = nv_va_pool_get(&drv.contexts, context);
    nv_picture over_budget = { .coded = { 2048, 1025 } };
    CHECK(nv_va_submit_picture(mpeg4, &over_budget) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    CHECK(table.vaDestroyContext(&ctx, context) == VA_STATUS_SUCCESS);
    CHECK(table.vaDestroyConfig(&ctx, config) == VA_STATUS_SUCCESS);

    /* Config and surface queries must both report the device capabilities. */
    CHECK(rm_decode_caps_resolve(GK104_MSVLD, nullptr, 0, &caps) == 0);
    dev.profile.decoder = GK104_MSVLD;
    dev.profile.reconstruction_class = GK104_MSPDEC;
    dev.profile.presentation_class = GF100_MSPPP;
    CHECK(nv_va_profiles_resolve(&drv.profiles, &dev.profile, &caps, false) == 0);
    CHECK(table.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                               nullptr, 0, &config) == VA_STATUS_SUCCESS);
    attr.type = VAConfigAttribMaxPictureWidth;
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                                      &attr, 1) == VA_STATUS_SUCCESS);
    CHECK(attr.value == 4032);
    attr.type = VAConfigAttribMaxPictureHeight;
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                                      &attr, 1) == VA_STATUS_SUCCESS);
    CHECK(attr.value == 4048);
    attr.type = VAConfigAttribDecSliceMode;
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                                      &attr, 1) == VA_STATUS_SUCCESS);
    CHECK(attr.value == VA_DEC_SLICE_MODE_NORMAL);
    attr.type = VAConfigAttribDecProcessing;
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                                      &attr, 1) == VA_STATUS_SUCCESS);
    CHECK(attr.value == VA_DEC_PROCESSING_NONE);
    attr.type = VAConfigAttribEncryption;
    CHECK(table.vaGetConfigAttributes(&ctx, VAProfileMPEG2Main, VAEntrypointVLD,
                                      &attr, 1) == VA_STATUS_SUCCESS);
    CHECK(attr.value == VA_ATTRIB_NOT_SUPPORTED);
    VASurfaceAttrib attrs[8];
    uint32_t num_attrs = 8;
    CHECK(table.vaQuerySurfaceAttributes(&ctx, config, attrs, &num_attrs) == VA_STATUS_SUCCESS);
    CHECK(num_attrs == 7);
    bool have_format = false, have_minw = false, have_maxw = false,
         have_minh = false, have_maxh = false, have_memory = false,
         have_usage = false;
    for (uint32_t i = 0; i < num_attrs; ++i) {
        switch (attrs[i].type) {
            case VASurfaceAttribPixelFormat:
                have_format |= attrs[i].value.value.i == VA_FOURCC_NV12;
                break;
            case VASurfaceAttribMinWidth:
                have_minw = attrs[i].value.value.i == 1;
                break;
            case VASurfaceAttribMaxWidth:
                have_maxw = attrs[i].value.value.i == 4096;
                break;
            case VASurfaceAttribMinHeight:
                have_minh = attrs[i].value.value.i == 1;
                break;
            case VASurfaceAttribMaxHeight:
                have_maxh = attrs[i].value.value.i == 4096;
                break;
            case VASurfaceAttribMemoryType:
                have_memory = (attrs[i].value.value.i &
                               (VA_SURFACE_ATTRIB_MEM_TYPE_VA |
                                VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 |
                                VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3)) ==
                              (VA_SURFACE_ATTRIB_MEM_TYPE_VA |
                               VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 |
                               VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3);
                break;
            case VASurfaceAttribUsageHint:
                have_usage = (attrs[i].value.value.i &
                              (VA_SURFACE_ATTRIB_USAGE_HINT_DECODER |
                               VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY |
                               VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT)) ==
                             (VA_SURFACE_ATTRIB_USAGE_HINT_DECODER |
                              VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY |
                              VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT);
                break;
            default:
                break;
        }
    }
    CHECK(have_format && have_minw && have_maxw && have_minh && have_maxh &&
          have_memory && have_usage);

    VASurfaceAttrib legacy[] = {
        { .type = VASurfaceAttribMinWidth },
        { .type = VASurfaceAttribMinHeight },
        { .type = VASurfaceAttribMaxWidth },
        { .type = VASurfaceAttribMaxHeight },
        { .type = VASurfaceAttribMemoryType },
        { .type = VASurfaceAttribUsageHint },
        { .type = VASurfaceAttribPixelFormat,
          .value = { VAGenericValueTypeInteger, { .i = VA_FOURCC_NV12 } } },
        { .type = VASurfaceAttribPixelFormat,
          .value = { VAGenericValueTypeInteger, { .i = VA_FOURCC_P010 } } },
        { .type = VASurfaceAttribExternalBufferDescriptor },
    };
    CHECK(table.vaGetSurfaceAttributes(&ctx, config, legacy, 9) ==
          VA_STATUS_SUCCESS);
    CHECK(legacy[0].value.value.i == 1 && legacy[1].value.value.i == 1);
    CHECK(legacy[2].value.value.i == 4096 && legacy[3].value.value.i == 4096);
    CHECK(legacy[4].value.value.i ==
          (VA_SURFACE_ATTRIB_MEM_TYPE_VA |
           VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 |
           VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3));
    CHECK((legacy[5].value.value.i & VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT) != 0);
    CHECK(legacy[6].flags != VA_SURFACE_ATTRIB_NOT_SUPPORTED);
    CHECK(legacy[7].flags == VA_SURFACE_ATTRIB_NOT_SUPPORTED &&
          legacy[7].value.value.i == 0);
    CHECK(legacy[8].flags == VA_SURFACE_ATTRIB_NOT_SUPPORTED);
    CHECK(table.vaGetSurfaceAttributes(&ctx, VA_INVALID_ID, legacy, 1) ==
          VA_STATUS_ERROR_INVALID_CONFIG);
    CHECK(table.vaGetSurfaceAttributes(&ctx, config, nullptr, 1) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(table.vaCreateContext(&ctx, config, 4032, 4048, VA_PROGRESSIVE,
                                nullptr, 0, &context) == VA_STATUS_SUCCESS);
    nv_va_context *decoder = nv_va_pool_get(&drv.contexts, context);
    nv_picture oversized = { .coded = { 4033, 384 } };
    CHECK(nv_va_submit_picture(decoder, &oversized) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    nv_surface field_target = {
        .lock = PTHREAD_MUTEX_INITIALIZER, .writer_id = context,
        .width = 720, .height = 480, .coded_width = 720, .coded_height = 480,
    };
    nv_picture second = { .target = &field_target, .coded = { 720, 480 }, .part = NV_SECOND_FIELD };
    CHECK(nv_va_submit_picture(decoder, &second) == VA_STATUS_ERROR_INVALID_SURFACE);
    field_target.first_field = true;
    field_target.writer_sequence = decoder->decoder.sequence + 1;
    CHECK(nv_va_submit_picture(decoder, &second) == VA_STATUS_ERROR_INVALID_SURFACE);
    pthread_mutex_destroy(&field_target.lock);
    CHECK(!decoder->decoder.opened);

    /* Surface error and status contracts remain coherent after a failed write. */
    VASurfaceID error_surface;
    CHECK(table.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 1,
                                 &error_surface) == VA_STATUS_SUCCESS);
    void *error_info = (void *)1;
    CHECK(table.vaQuerySurfaceError(&ctx, error_surface,
                                    VA_STATUS_ERROR_DECODING_ERROR,
                                    &error_info) == VA_STATUS_SUCCESS);
    VASurfaceDecodeMBErrors *records = error_info;
    CHECK(records && records[0].status == -1);
    nv_surface *error_nv = nv_va_surface_pool_get(&drv.surfaces, error_surface);
    CHECK(error_nv);
    pthread_mutex_lock(&error_nv->lock);
    error_nv->error = (nv_surface_error){
        .type = NV_DECODE_ERROR_MB,
        .start_mb = 3, .end_mb = 5, .num_mb = 3,
    };
    pthread_mutex_unlock(&error_nv->lock);
    surface_unref(error_nv);
    CHECK(table.vaQuerySurfaceError(&ctx, error_surface,
                                    VA_STATUS_ERROR_DECODING_ERROR,
                                    &error_info) == VA_STATUS_SUCCESS);
    records = error_info;
    CHECK(records && records[0].status == 1 &&
          records[0].start_mb == 3 && records[0].end_mb == 5 &&
          records[0].num_mb == 3 &&
          records[0].decode_error_type == VADecodeMBError &&
          records[1].status == -1);
    CHECK(table.vaSyncSurface2(&ctx, error_surface, 0) ==
          VA_STATUS_ERROR_DECODING_ERROR);
    /* Both writable modes reach decode error handling before hardware allocation. */
    VADRMPRIME3SurfaceDescriptor export_desc;
    CHECK(table.vaExportSurfaceHandle(&ctx, error_surface,
                                      VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3,
                                      VA_EXPORT_SURFACE_WRITE_ONLY |
                                      VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                      &export_desc) ==
          VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(table.vaExportSurfaceHandle(&ctx, error_surface,
                                      VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3,
                                      VA_EXPORT_SURFACE_READ_WRITE |
                                      VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                      &export_desc) ==
          VA_STATUS_ERROR_DECODING_ERROR);
    VASurfaceStatus error_status = VASurfaceDisplaying;
    CHECK(table.vaQuerySurfaceStatus(&ctx, error_surface, &error_status) ==
          VA_STATUS_SUCCESS);
    CHECK(error_status == VASurfaceReady);
    CHECK(table.vaQuerySurfaceError(&ctx, error_surface,
                                    VA_STATUS_ERROR_DECODING_ERROR,
                                    nullptr) == VA_STATUS_ERROR_INVALID_PARAMETER);
    error_info = (void *)1;
    CHECK(table.vaQuerySurfaceError(&ctx, VA_INVALID_SURFACE,
                                    VA_STATUS_ERROR_DECODING_ERROR,
                                    &error_info) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(error_info == nullptr);
    CHECK(table.vaDestroySurfaces(&ctx, &error_surface, 1) == VA_STATUS_SUCCESS);

    /* Render parsing runs without drv->lock and pins buffer storage. */
    const nv_va_codec_ops *saved_codec = decoder->codec;
    void *saved_state = decoder->state;
    decoder->codec = &probe_codec;
    decoder->state = nullptr;
    VASurfaceID probe_surface;
    CHECK(table.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 1,
                                 &probe_surface) == VA_STATUS_SUCCESS);
    CHECK(table.vaBeginPicture(&ctx, context, probe_surface) == VA_STATUS_SUCCESS);
    uint8_t probe_bytes[8] = { 0x6b, 1, 2, 3, 4, 5, 6, 7 };
    VABufferID probe_buffer;
    CHECK(table.vaCreateBuffer(&ctx, context, VASliceDataBufferType, 1,
                               sizeof probe_bytes, probe_bytes,
                               &probe_buffer) == VA_STATUS_SUCCESS);
    probe_expected = probe_bytes[0];
    probe_calls = 0;
    CHECK(table.vaRenderPicture(&ctx, context, &probe_buffer, 1) ==
          VA_STATUS_SUCCESS);
    CHECK(probe_calls == 1);
    CHECK(table.vaDestroyBuffer(&ctx, probe_buffer) == VA_STATUS_SUCCESS);
    CHECK(table.vaEndPicture(&ctx, context) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(table.vaDestroySurfaces(&ctx, &probe_surface, 1) == VA_STATUS_SUCCESS);
    decoder->codec = saved_codec;
    decoder->state = saved_state;

    CHECK(table.vaDestroyContext(&ctx, context) == VA_STATUS_SUCCESS);
    CHECK(table.vaDestroyConfig(&ctx, config) == VA_STATUS_SUCCESS);

    /* Quarantine keeps picture surfaces and provisional storages alive. */
    nv_surface *held = nullptr;
    nv_surface_desc held_desc = {
        .width = 64, .height = 64, .fourcc = DRM_FORMAT_NV12,
    };
    CHECK(surface_create(&dev, &held_desc, &held) == 0);
    nv_surface_storage *held_storage = calloc(1, sizeof *held_storage);
    CHECK(held_storage);
    held_storage->objects[0].prime_fd = -1;
    atomic_init(&held_storage->refs, 1);
    uint32_t held_refs = held->refs;
    nv_job *held_job = nv_job_create();
    CHECK(held_job && !nv_job_add_surface(held_job, held));
    CHECK(!nv_job_add_storage(held_job, held_storage, NV_DECODE_READ));
    nv_decoder_guard guard = {0};
    nv_va_context owner = {0};
    held_job->ctx = &owner;
    CHECK(!nv_job_reserve_storage(&drv.jobs, held_job, nullptr));
    CHECK(nv_quarantine_add_job(&drv, held_job, &guard));
    nv_job_release_storage(held_job);
    CHECK(nv_job_reserve_storage(&drv.jobs, held_job, nullptr) == -EIO);
    nv_job_unref(held_job);
    CHECK(held->refs == held_refs + 1 && held_storage->refs == 2 && held_storage->quarantined);
    CHECK(drv.quarantine != nullptr);
    nv_quarantine_release_all(&drv);
    CHECK(held->refs == held_refs && drv.quarantine == nullptr);
    surface_storage_unref(held_storage);
    surface_unref(held);

    nv_va_pool_fini(&drv.contexts, nv_va_context_free);
    nv_va_pool_fini(&drv.buffers, nv_va_buffer_free);
    nv_va_pool_fini(&drv.configs, free);
    nv_va_surface_pool_fini(&drv.surfaces);
    pthread_mutex_destroy(&drv.export_lock);
    pthread_mutex_destroy(&drv.lock);
    return 0;
}
