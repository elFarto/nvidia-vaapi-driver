/* Test-only interposer for FFmpeg's VAAPI -> DRM PRIME hwmap filter.
 * Default to the MPEG-2 fixtures. VC-1 supplies visible size and frame count.
 * No GL readback or reference handling belongs in the driver. */
#include <dlfcn.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <xf86drm.h>

#ifndef DRM_FORMAT_P212
#define DRM_FORMAT_P212 fourcc_code('P', '2', '1', '2')
#endif
#ifndef DRM_FORMAT_P410
#define DRM_FORMAT_P410 fourcc_code('P', '4', '1', '0')
#endif
#ifndef DRM_FORMAT_P412
#define DRM_FORMAT_P412 fourcc_code('P', '4', '1', '2')
#endif
#ifndef VA_FOURCC_P208
#define VA_FOURCC_P208 VA_FOURCC('P', '2', '0', '8')
#endif
#ifndef VA_FOURCC_P210
#define VA_FOURCC_P210 VA_FOURCC('P', '2', '1', '0')
#endif
#ifndef VA_FOURCC_P212
#define VA_FOURCC_P212 VA_FOURCC('P', '2', '1', '2')
#endif
#ifndef VA_FOURCC_Q416
#define VA_FOURCC_Q416 VA_FOURCC('Q', '4', '1', '6')
#endif
#ifndef VA_FOURCC_Y410
#define VA_FOURCC_Y410 VA_FOURCC('Y', '4', '1', '0')
#endif
#ifndef VA_FOURCC_Y412
#define VA_FOURCC_Y412 VA_FOURCC('Y', '4', '1', '2')
#endif
#ifndef VA_FOURCC_NV24
#define VA_FOURCC_NV24 VA_FOURCC('N', 'V', '2', '4')
#endif
#ifndef VA_FOURCC_P410
#define VA_FOURCC_P410 VA_FOURCC('P', '4', '1', '0')
#endif
#ifndef VA_FOURCC_P412
#define VA_FOURCC_P412 VA_FOURCC('P', '4', '1', '2')
#endif

static uint32_t visible_width = 640, visible_height = 360, frames = 36;
static uint32_t expected_va_fourcc = VA_FOURCC_NV12;
static uint32_t expected_export_va_fourcc = VA_FOURCC_NV12;
static uint32_t expected_drm_fourcc = DRM_FORMAT_NV12;
static uint32_t fake_va_fourcc;
static const char *format_name = "NV12";
static uint32_t bytes_per_sample = 1;
static uint32_t chroma_height_divisor = 2;
static uint32_t planes = 2;
static bool planar_444;
static bool semiplanar_444;
static bool format_initialised;

/* FFmpeg 8.1 maps only planar 422H and packed Y210/Y212. Translate those
 * surface pixel formats in the test interposer so FFmpeg can request the
 * driver's native semiplanar P208/P210/P212 surfaces without changing the
 * exported bytes or the driver's format advertisement. */
static void initialise_format(void)
{
    if (format_initialised) {
        return;
    }
    format_initialised = true;
    const char *format = getenv("NV_TEST_FORMAT");
    if (!format || !strcmp(format, "nv12")) {
        expected_va_fourcc = VA_FOURCC_NV12;
        expected_export_va_fourcc = VA_FOURCC_NV12;
        expected_drm_fourcc = DRM_FORMAT_NV12;
        format_name = "NV12";
        bytes_per_sample = 1;
        chroma_height_divisor = 2;
    } else if (!strcmp(format, "p010")) {
        expected_va_fourcc = VA_FOURCC_P010;
        expected_export_va_fourcc = VA_FOURCC_P010;
        expected_drm_fourcc = DRM_FORMAT_P010;
        format_name = "P010";
        bytes_per_sample = 2;
    } else if (!strcmp(format, "p012")) {
        expected_va_fourcc = VA_FOURCC_P012;
        expected_export_va_fourcc = VA_FOURCC_P016;
        expected_drm_fourcc = DRM_FORMAT_P016;
        format_name = "P012";
        bytes_per_sample = 2;
    } else if (!strcmp(format, "p208")) {
        expected_va_fourcc = VA_FOURCC_P208;
        expected_export_va_fourcc = VA_FOURCC_P208;
        expected_drm_fourcc = DRM_FORMAT_NV16;
        fake_va_fourcc = VA_FOURCC_422H;
        format_name = "P208";
        bytes_per_sample = 1;
        chroma_height_divisor = 1;
    } else if (!strcmp(format, "p210")) {
        expected_va_fourcc = VA_FOURCC_P210;
        expected_export_va_fourcc = VA_FOURCC_P210;
        expected_drm_fourcc = DRM_FORMAT_P210;
        fake_va_fourcc = VA_FOURCC_Y210;
        format_name = "P210";
        bytes_per_sample = 2;
        chroma_height_divisor = 1;
    } else if (!strcmp(format, "p212")) {
        expected_va_fourcc = VA_FOURCC_P212;
        expected_export_va_fourcc = VA_FOURCC_P212;
        expected_drm_fourcc = DRM_FORMAT_P212;
        fake_va_fourcc = VA_FOURCC_Y212;
        format_name = "P212";
        bytes_per_sample = 2;
        chroma_height_divisor = 1;
    } else if (!strcmp(format, "444p")) {
        expected_va_fourcc = VA_FOURCC_444P;
        expected_export_va_fourcc = VA_FOURCC_444P;
        expected_drm_fourcc = DRM_FORMAT_YUV444;
        format_name = "444P";
        bytes_per_sample = 1;
        chroma_height_divisor = 1;
        planes = 3;
        planar_444 = true;
    } else if (!strcmp(format, "q416-10")) {
        expected_va_fourcc = VA_FOURCC_Q416;
        expected_export_va_fourcc = VA_FOURCC_Q416;
        expected_drm_fourcc = DRM_FORMAT_S416;
        fake_va_fourcc = VA_FOURCC_Y410;
        format_name = "Q416-10";
        bytes_per_sample = 2;
        chroma_height_divisor = 1;
        planes = 3;
        planar_444 = true;
    } else if (!strcmp(format, "q416-12")) {
        expected_va_fourcc = VA_FOURCC_Q416;
        expected_export_va_fourcc = VA_FOURCC_Q416;
        expected_drm_fourcc = DRM_FORMAT_S416;
        fake_va_fourcc = VA_FOURCC_Y412;
        format_name = "Q416-12";
        bytes_per_sample = 2;
        chroma_height_divisor = 1;
        planes = 3;
        planar_444 = true;
    } else if (!strcmp(format, "nv24")) {
        expected_va_fourcc = VA_FOURCC_NV24;
        expected_export_va_fourcc = VA_FOURCC_NV24;
        expected_drm_fourcc = DRM_FORMAT_NV24;
        fake_va_fourcc = VA_FOURCC_444P;
        format_name = "NV24";
        bytes_per_sample = 1;
        chroma_height_divisor = 1;
        planes = 2;
        semiplanar_444 = true;
    } else if (!strcmp(format, "p410-10")) {
        expected_va_fourcc = VA_FOURCC_P410;
        expected_export_va_fourcc = VA_FOURCC_P410;
        expected_drm_fourcc = DRM_FORMAT_P410;
        fake_va_fourcc = VA_FOURCC_Y410;
        format_name = "P410-10";
        bytes_per_sample = 2;
        chroma_height_divisor = 1;
        planes = 2;
        semiplanar_444 = true;
    } else if (!strcmp(format, "p412-12")) {
        expected_va_fourcc = VA_FOURCC_P412;
        expected_export_va_fourcc = VA_FOURCC_P412;
        expected_drm_fourcc = DRM_FORMAT_P412;
        fake_va_fourcc = VA_FOURCC_Y412;
        format_name = "P412-12";
        bytes_per_sample = 2;
        chroma_height_divisor = 1;
        planes = 2;
        semiplanar_444 = true;
    } else {
        fprintf(stderr, "unknown NV_TEST_FORMAT %s\n", format);
        exit(EXIT_FAILURE);
    }
}

static EGLDisplay display;
static EGLContext context;
static void (*bind_image)(GLenum, void *);
static FILE *reference;
static uint32_t frame;
static uint32_t max_delta, peak;
static uint64_t total_delta, samples;
static bool report_mismatches;
static bool frame_mismatch;
static uint32_t frame_peak, frame_mismatches;
static uint32_t mismatched_frames;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "frame %u: %s failed at line %d\n", frame,      \
                    #cond, __LINE__);                                      \
            exit(EXIT_FAILURE);                                            \
        }                                                                  \
    } while (0)

static void initialise(void)
{
    const char *node = getenv("NV_TEST_DRM");
    const char *path = getenv("NV_TEST_REFERENCE");
    CHECK(node && path);
    /* Recovery checks keep decoding after pixel mismatches and print one
     * FRAME line per surface instead of stopping at the first difference. */
    report_mismatches = getenv("NV_TEST_REPORT_MISMATCHES") != nullptr;
    const char *limit = getenv("NV_TEST_MAX_DELTA");
    if (limit) {
        char *end;
        unsigned long value = strtoul(limit, &end, 10);
        CHECK(end != limit && !*end && value <= 255);
        max_delta = value;
    }
    reference = fopen(path, "rb");
    CHECK(reference);

    struct stat st;
    drmDevicePtr drm = nullptr;
    CHECK(stat(node, &st) == 0);
    CHECK(drmGetDeviceFromDevId(st.st_rdev, 0, &drm) == 0);
    PFNEGLQUERYDEVICESEXTPROC query = (void *)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC name =
        (void *)eglGetProcAddress("eglQueryDeviceStringEXT");
    bind_image = (void *)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    EGLDeviceEXT devices[32];
    EGLint count;
    CHECK(query && name && bind_image && query(32, devices, &count));
    for (int32_t i = 0; i < count; ++i) {
        const char *primary = name(devices[i], EGL_DRM_DEVICE_FILE_EXT);
        if (primary && drm->nodes[DRM_NODE_PRIMARY] &&
            !strcmp(primary, drm->nodes[DRM_NODE_PRIMARY])) {
            display = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, devices[i], nullptr);
            break;
        }
    }
    drmFreeDevice(&drm);
    CHECK(display && eglInitialize(display, nullptr, nullptr));
    bool shader = getenv("NV_TEST_LINEAR") || getenv("NV_TEST_SAMPLE");
    CHECK(eglBindAPI(shader ? EGL_OPENGL_ES_API : EGL_OPENGL_API));
    const EGLint es[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, shader ? es : nullptr);
    CHECK(context);
}

/* Linear images can be external-only on R470. Sample the exported plane
 * in a GLES shader and read the visible rectangle from an RGBA8 FBO.
 * Pack each 16-bit component into two bytes to preserve P010/P012 precision. */
static GLuint compile_shader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(shader, sizeof log, nullptr, log);
        fprintf(stderr, "%s\n", log);
    }
    CHECK(ok);
    return shader;
}

static void sample_texture(EGLImage image, uint32_t plane, uint32_t width,
                          uint32_t height, uint8_t *actual)
{
    const uint32_t plane_width = (planar_444 || semiplanar_444) ? visible_width : visible_width >> plane;
    const uint32_t plane_height = plane ? visible_height / chroma_height_divisor : visible_height;
    static GLuint program;
    if (!program) {
        GLuint vs = compile_shader(GL_VERTEX_SHADER,
            "#version 300 es\n"
            "void main() { gl_Position = vec4(gl_VertexID == 1 ? 3. : -1.,"
            "gl_VertexID == 2 ? 3. : -1., 0., 1.); }");
        GLuint fs = compile_shader(GL_FRAGMENT_SHADER,
            "#version 300 es\n"
            "#extension GL_OES_EGL_image_external_essl3 : require\n"
            "precision highp float; uniform highp samplerExternalOES src;"
            "uniform vec2 size; uniform bool wide; out vec4 color;"
            "void main() { color = texture(src, gl_FragCoord.xy / size);"
            "if (wide) { uvec2 s = uvec2(round(color.rg * 65535.0));"
            "color = vec4(s.r & 255u, s.r >> 8, s.g & 255u, s.g >> 8) / 255.0; } }");
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glLinkProgram(program);
        GLint ok;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        CHECK(ok);
        glDeleteShader(vs);
        glDeleteShader(fs);
        glUseProgram(program);
        glDisable(GL_DITHER);
    }
    glUniform2f(glGetUniformLocation(program, "size"), width, height);
    glUniform1i(glGetUniformLocation(program, "wide"), bytes_per_sample == 2);
    GLuint texture, fb, rb;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
    bind_image(GL_TEXTURE_EXTERNAL_OES, image);
    CHECK(glGetError() == GL_NO_ERROR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenFramebuffers(1, &fb);
    glBindFramebuffer(GL_FRAMEBUFFER, fb);
    glGenRenderbuffers(1, &rb);
    glBindRenderbuffer(GL_RENDERBUFFER, rb);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, plane_width, plane_height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, plane_width, plane_height);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    uint8_t *rgba = malloc((size_t)plane_width * plane_height * 4);
    CHECK(rgba);
    glReadPixels(0, 0, plane_width, plane_height, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    CHECK(glGetError() == GL_NO_ERROR);
    uint32_t pixel_bytes = ((!planar_444 && plane) ? 2 : 1) * bytes_per_sample;
    size_t pixels = (size_t)plane_width * plane_height;
    for (size_t i = 0; i < pixels; ++i) {
        memcpy(actual + i * pixel_bytes, rgba + i * 4, pixel_bytes);
    }
    free(rgba);
    glDeleteRenderbuffers(1, &rb);
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &texture);
}

static uint32_t expected_objects(void)
{
    const char *split = getenv("NVD_SPLIT_PLANES");
    return !planar_444 && !getenv("NV_TEST_LINEAR") && split && !strcmp(split, "1") ? 2 : 1;
}

static void check_plane(const VADRMPRIMESurfaceDescriptor *desc, uint32_t plane)
{
    uint32_t object = desc->num_objects == 2 ? plane : 0;
    const uint64_t modifier = desc->objects[object].drm_format_modifier;
    CHECK(modifier == desc->objects[0].drm_format_modifier);
    CHECK(desc->layers[plane].num_planes == 1);
    const bool full_width_444 = planar_444 || semiplanar_444;
    const uint32_t plane_width = full_width_444 ? desc->width : desc->width >> plane;
    const uint32_t plane_height = plane ? desc->height / chroma_height_divisor : desc->height;
    const uint32_t visible_plane_width = full_width_444 ? visible_width : visible_width >> plane;
    const uint32_t visible_plane_height = plane ? visible_height / chroma_height_divisor : visible_height;
    bool nvidia = strstr((const char *)glGetString(GL_VENDOR), "NVIDIA") != nullptr;
    uint32_t uv = bytes_per_sample == 1 ? (nvidia ? DRM_FORMAT_RG88 : DRM_FORMAT_GR88)
                                        : (fourcc_mod_is_vendor(modifier, NVIDIA) ? DRM_FORMAT_RG1616 : DRM_FORMAT_GR1616);
    uint32_t plane_format = planar_444 ? (bytes_per_sample == 1 ? DRM_FORMAT_R8 : DRM_FORMAT_R16)
                                       : (plane ? uv : (bytes_per_sample == 1 ? DRM_FORMAT_R8 : DRM_FORMAT_R16));
    CHECK(desc->layers[plane].drm_format == plane_format);
    CHECK(desc->layers[plane].object_index[0] == object);
    if (desc->num_objects == 2) {
        CHECK(desc->layers[plane].offset[0] == 0);
        CHECK(desc->objects[object].size && !(desc->objects[object].size & 0xffff));
    }
    const EGLAttrib attrs[] = {
        EGL_WIDTH, plane_width,
        EGL_HEIGHT, plane_height,
        EGL_LINUX_DRM_FOURCC_EXT, desc->layers[plane].drm_format,
        EGL_DMA_BUF_PLANE0_FD_EXT, desc->objects[object].fd,
        EGL_DMA_BUF_PLANE0_OFFSET_EXT, desc->layers[plane].offset[0],
        EGL_DMA_BUF_PLANE0_PITCH_EXT, desc->layers[plane].pitch[0],
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (uint32_t)modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, modifier >> 32,
        EGL_NONE,
    };
    EGLImage image = eglCreateImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                    nullptr, attrs);
    if (!image) {
        fprintf(stderr, "plane %u EGL error %#x\n", plane, eglGetError());
    }
    CHECK(image);
    const uint32_t channels = (!planar_444 && plane) ? 2 : 1;
    size_t bytes = (size_t)visible_plane_width * visible_plane_height * channels * bytes_per_sample;
    uint8_t *actual = malloc(bytes), *expected = malloc(bytes);
    CHECK(actual && expected);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    if ((modifier == DRM_FORMAT_MOD_LINEAR || getenv("NV_TEST_SAMPLE")) && (!planar_444 || bytes_per_sample == 1)) {
        sample_texture(image, plane, plane_width, plane_height, actual);
    } else {
        GLuint texture;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        bind_image(GL_TEXTURE_2D, image);
        CHECK(glGetError() == GL_NO_ERROR);

        /* On GP106/R470 glGetTexImage returns zeros for these EGL images.
         * Attach the full plane and read only the visible rectangle. */
        GLuint framebuffer;
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, texture, 0);
        CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

        glReadPixels(0, 0, visible_plane_width, visible_plane_height,
                     channels == 2 ? GL_RG : GL_RED,
                     bytes_per_sample == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE,
                     actual);
        CHECK(glGetError() == GL_NO_ERROR);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &texture);
    }
    eglDestroyImage(display, image);

    CHECK(fread(expected, 1, bytes, reference) == bytes);
    for (size_t i = 0; i < bytes; ++i) {
        uint32_t delta = abs(expected[i] - actual[i]);
        total_delta += delta;
        if (delta > peak) {
            peak = delta;
        }
        if (delta > max_delta) {
            if (!frame_mismatch) {
                frame_mismatch = true;
                frame_peak = 0;
                frame_mismatches = 0;
            }
            if (delta > frame_peak) {
                frame_peak = delta;
            }
            ++frame_mismatches;
            if (!report_mismatches) {
                fprintf(stderr, "frame %u plane %u byte %zu: expected %u, got %u\n",
                        frame, plane, i, expected[i], actual[i]);
                exit(EXIT_FAILURE);
            }
        }
    }
    samples += bytes;
    free(actual);
    free(expected);
}

/* Hold the original composed exports across context creation and decode.
 * FFmpeg subsequently requests separate layers in display order. */
static struct {
    VASurfaceID id;
    VADRMPRIMESurfaceDescriptor desc;
} early[16];
static VASurfaceID pool[16];
static uint32_t used;
static uint32_t published;
static bool created_context;
static uint32_t seen_sizes;

static bool mixed_sizes(void)
{
    const char *mode = getenv("NV_TEST_PADDED");
    return mode && !strcmp(mode, "mixed");
}

static void publish_target(VADisplay dpy, VASurfaceID id)
{
    typeof(&vaExportSurfaceHandle) publish = dlsym(RTLD_NEXT, "vaExportSurfaceHandle");
    CHECK(publish && published < sizeof pool / sizeof *pool);
    VADRMPRIMESurfaceDescriptor *desc = &early[published].desc;
    CHECK(publish(dpy, id, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                  desc) == VA_STATUS_SUCCESS);
    CHECK(desc->num_objects == expected_objects() && desc->num_layers == 1);
    CHECK(desc->fourcc == expected_export_va_fourcc);
    CHECK(desc->layers[0].drm_format == expected_drm_fourcc && desc->layers[0].num_planes == 2);
    early[published++].id = id;
}

static void check_readback(VADisplay dpy, VASurfaceID id, const VADRMPRIMESurfaceDescriptor *desc)
{
    VAImageFormat fmt = {
        .fourcc = expected_export_va_fourcc,
        .byte_order = VA_LSB_FIRST,
    };
    VAImage image;
    CHECK(vaCreateImage(dpy, &fmt, visible_width, visible_height, &image) == VA_STATUS_SUCCESS);
    CHECK(image.num_planes == planes);
    CHECK(vaGetImage(dpy, id, 0, 0, visible_width, visible_height, image.image_id) == VA_STATUS_SUCCESS);
    void *data = nullptr;
    CHECK(vaMapBuffer(dpy, image.buf, &data) == VA_STATUS_SUCCESS && data);
    uint8_t *expected = malloc((size_t)visible_width * visible_height * 6 * bytes_per_sample);
    CHECK(expected);
    for (uint32_t plane = 0; plane < planes; ++plane) {
        const bool full_width = planar_444 || semiplanar_444;
        const uint32_t plane_width = full_width ? visible_width : (plane ? visible_width >> 1 : visible_width);
        const uint32_t channels = (!planar_444 && plane) ? 2 : 1;
        const uint32_t rows = plane ? visible_height / chroma_height_divisor : visible_height;
        size_t row_bytes = (size_t)plane_width * channels * bytes_per_sample;
        size_t plane_bytes = row_bytes * rows;
        CHECK(desc->layers[plane].num_planes == 1);
        if (plane == 0 || planar_444) {
            CHECK(desc->layers[plane].drm_format == (bytes_per_sample == 1 ? DRM_FORMAT_R8 : DRM_FORMAT_R16));
        } else {
            CHECK(desc->layers[plane].drm_format == (bytes_per_sample == 1 ? DRM_FORMAT_RG88 : DRM_FORMAT_RG1616) ||
                  desc->layers[plane].drm_format == (bytes_per_sample == 1 ? DRM_FORMAT_GR88 : DRM_FORMAT_GR1616));
        }
        CHECK(desc->layers[plane].object_index[0] == 0);
        CHECK(desc->layers[plane].pitch[0] >= row_bytes);
        CHECK(image.pitches[plane] >= row_bytes);
        CHECK(fread(expected, 1, plane_bytes, reference) == plane_bytes);
        for (uint32_t row = 0; row < rows; ++row) {
            const uint8_t *actual = (const uint8_t *)data + image.offsets[plane] + (size_t)row * image.pitches[plane];
            if (memcmp(actual, expected + (size_t)row * row_bytes, row_bytes)) {
                fprintf(stderr, "frame %u plane %u row %u pixel mismatch\n", frame, plane, row);
                exit(EXIT_FAILURE);
            }
        }
    }
    free(expected);
    CHECK(vaUnmapBuffer(dpy, image.buf) == VA_STATUS_SUCCESS);
    CHECK(vaDestroyImage(dpy, image.image_id) == VA_STATUS_SUCCESS);
}

VAStatus vaExportSurfaceHandle(VADisplay dpy, VASurfaceID id, uint32_t type,
                               uint32_t flags, void *descriptor)
{
    initialise_format();
    typeof(&vaExportSurfaceHandle) real = dlsym(RTLD_NEXT, "vaExportSurfaceHandle");
    CHECK(real);
    VAStatus status = real(dpy, id, type, flags, descriptor);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    CHECK(type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2);
    VADRMPRIMESurfaceDescriptor view = *(VADRMPRIMESurfaceDescriptor *)descriptor;
    const VADRMPRIMESurfaceDescriptor *desc = &view;
    CHECK(desc->fourcc == expected_export_va_fourcc && desc->num_layers == planes);
    if (!frame && getenv("NV_TEST_VIDEO")) {
        CHECK(sscanf(getenv("NV_TEST_VIDEO"), "%ux%ux%u", &visible_width,
                     &visible_height, &frames) == 3);
        CHECK(visible_width && visible_width <= 8192 && !(visible_width & 1));
        CHECK(visible_height && visible_height <= 8192 && !(visible_height & 1) && frames);
    }
    CHECK(desc->width >= visible_width && desc->height >= visible_height);
    CHECK(desc->num_objects == expected_objects() && frame < frames);
    if (getenv("NV_TEST_PADDED")) {
        uint32_t i = 0;
        while (i < published && early[i].id != id) {
            ++i;
        }
        CHECK(i < published);
        const VADRMPRIMESurfaceDescriptor *first = &early[i].desc;
        CHECK(desc->width == first->width && desc->height == first->height);
        seen_sizes |= desc->width == 704 ? 1u : 2u;
        for (uint32_t obj = 0; obj < desc->num_objects; ++obj) {
            CHECK(first->objects[obj].fd != desc->objects[obj].fd);
            CHECK(fcntl(desc->objects[obj].fd, F_GETFD) == FD_CLOEXEC);
            struct stat before, after;
            CHECK(fstat(first->objects[obj].fd, &before) == 0);
            CHECK(fstat(desc->objects[obj].fd, &after) == 0);
            CHECK(before.st_dev == after.st_dev && before.st_ino == after.st_ino);
            CHECK(first->objects[obj].drm_format_modifier == desc->objects[obj].drm_format_modifier);
            CHECK(first->objects[obj].size == desc->objects[obj].size);
            view.objects[obj].fd = first->objects[obj].fd;
        }
        for (uint32_t plane = 0; plane < 2; ++plane) {
            CHECK(first->layers[0].object_index[plane] == desc->layers[plane].object_index[0]);
            CHECK(first->layers[0].pitch[plane] == desc->layers[plane].pitch[0]);
            CHECK(first->layers[0].offset[plane] == desc->layers[plane].offset[0]);
        }
    }
    if (getenv("NV_TEST_LINEAR") || planar_444) {
        CHECK(desc->objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR);
    } else {
        CHECK(fourcc_mod_is_vendor(desc->objects[0].drm_format_modifier, NVIDIA));
    }
    CHECK(vaSyncSurface(dpy, id) == VA_STATUS_SUCCESS);
    if (!frame) {
        initialise();
    }
    frame_mismatch = false;
    frame_peak = 0;
    frame_mismatches = 0;
    if (planar_444 && bytes_per_sample == 2) {
        check_readback(dpy, id, desc);
    } else {
        if (semiplanar_444) {
            fpos_t saved;
            CHECK(fgetpos(reference, &saved) == 0);
            check_readback(dpy, id, desc);
            CHECK(fsetpos(reference, &saved) == 0);
        }
        CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
        if (!frame) {
            fprintf(stderr, "EGL renderer %s, modifier %#llx\n", glGetString(GL_RENDERER),
                    (unsigned long long)desc->objects[0].drm_format_modifier);
        }
        for (uint32_t plane = 0; plane < planes; ++plane) {
            check_plane(desc, plane);
        }
        CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    }
    if (report_mismatches) {
        if (frame_mismatch) {
            ++mismatched_frames;
        }
        fprintf(stderr, "FRAME %u %s peak=%u mismatches=%u\n", frame, frame_mismatch ? "MISMATCH" : "MATCH", frame_peak, frame_mismatches);
    }
    if (++frame == frames) {
        CHECK(!mixed_sizes() || seen_sizes == 3);
        CHECK(fgetc(reference) == EOF && feof(reference));
        fclose(reference);
        for (uint32_t i = 0; i < published; ++i) {
            for (uint32_t j = 0; j < early[i].desc.num_objects; ++j) {
                close(early[i].desc.objects[j].fd);
            }
        }
        if (used < published) {
            CHECK(vaDestroySurfaces(dpy, pool + used, published - used) == VA_STATUS_SUCCESS);
        }
        eglDestroyContext(display, context);
        eglTerminate(display);
        if (max_delta) {
            fprintf(stderr, "%s peak delta %u, mean absolute error %.6f\n",
                    format_name, peak, (double)total_delta / samples);
        }
        if (report_mismatches) {
            fprintf(stderr, "Checked %u %s frames, %u mismatched\n", frame, format_name, mismatched_frames);
        } else {
            fprintf(stderr, "Matched %u %s frames\n", frame, format_name);
        }
    }
    return status;
}

/* Exercise independent context limits, allocation geometry and coded size
 * without changing the bitstream or the driver's production entry points. */
VAStatus vaQueryImageFormats(VADisplay dpy, VAImageFormat *format_list,
                             int32_t *num_formats)
{
    initialise_format();
    typeof(&vaQueryImageFormats) real = dlsym(RTLD_NEXT, "vaQueryImageFormats");
    CHECK(real);
    VAStatus status = real(dpy, format_list, num_formats);
    if (status == VA_STATUS_SUCCESS && format_list && fake_va_fourcc) {
        for (int32_t i = 0; i < *num_formats; ++i) {
            if (format_list[i].fourcc == expected_va_fourcc) {
                format_list[i].fourcc = fake_va_fourcc;
            }
        }
    }
    return status;
}

VAStatus vaQuerySurfaceAttributes(VADisplay dpy, VAConfigID config,
                                  VASurfaceAttrib *attrib_list,
                                  uint32_t *num_attribs)
{
    initialise_format();
    typeof(&vaQuerySurfaceAttributes) real = dlsym(RTLD_NEXT, "vaQuerySurfaceAttributes");
    CHECK(real);
    VAStatus status = real(dpy, config, attrib_list, num_attribs);
    if (status == VA_STATUS_SUCCESS && attrib_list && fake_va_fourcc) {
        if (planar_444 || semiplanar_444) {
            uint32_t out = 0;
            for (uint32_t i = 0; i < *num_attribs; ++i) {
                if (attrib_list[i].type == VASurfaceAttribPixelFormat) {
                    if (attrib_list[i].value.type != VAGenericValueTypeInteger ||
                        (uint32_t)attrib_list[i].value.value.i != expected_va_fourcc) {
                        continue;
                    }
                    attrib_list[i].value.value.i = (int32_t)fake_va_fourcc;
                }
                attrib_list[out++] = attrib_list[i];
            }
            *num_attribs = out;
        } else {
            for (uint32_t i = 0; i < *num_attribs; ++i) {
                if (attrib_list[i].type == VASurfaceAttribPixelFormat &&
                    attrib_list[i].value.type == VAGenericValueTypeInteger &&
                    (uint32_t)attrib_list[i].value.value.i == expected_va_fourcc) {
                    attrib_list[i].value.value.i = (int32_t)fake_va_fourcc;
                }
            }
        }
    }
    return status;
}

VAStatus vaCreateSurfaces(VADisplay dpy, uint32_t format, uint32_t width,
                          uint32_t height, VASurfaceID *ids, uint32_t count,
                          VASurfaceAttrib *attrs, uint32_t num_attrs)
{
    typeof(&vaCreateSurfaces) real = dlsym(RTLD_NEXT, "vaCreateSurfaces");
    CHECK(real);
    initialise_format();
    if (!getenv("NV_TEST_PADDED")) {
        if (fake_va_fourcc && attrs && num_attrs) {
            for (uint32_t i = 0; i < num_attrs; ++i) {
                if (attrs[i].type == VASurfaceAttribPixelFormat &&
                    attrs[i].value.type == VAGenericValueTypeInteger &&
                    (uint32_t)attrs[i].value.value.i == fake_va_fourcc) {
                    VASurfaceAttrib *copy = malloc(num_attrs * sizeof *copy);
                    CHECK(copy);
                    memcpy(copy, attrs, num_attrs * sizeof *copy);
                    for (uint32_t j = 0; j < num_attrs; ++j) {
                        if (copy[j].type == VASurfaceAttribPixelFormat &&
                            copy[j].value.type == VAGenericValueTypeInteger &&
                            (uint32_t)copy[j].value.value.i == fake_va_fourcc) {
                            copy[j].value.value.i = (int32_t)expected_va_fourcc;
                        }
                    }
                    VAStatus status = real(dpy, format, width, height, ids, count,
                                           copy, num_attrs);
                    free(copy);
                    return status;
                }
            }
        }
        return real(dpy, format, width, height, ids, count, attrs, num_attrs);
    }
    /* FFmpeg can request additional targets lazily. Supply them from a
     * fixed pool to exercise clients that publish every surface up front. */
    CHECK(format == VA_RT_FORMAT_YUV420 && width == visible_width && height >= visible_height);
    if (!published) {
        CHECK(!created_context);
        uint32_t capacity = sizeof pool / sizeof *pool;
        CHECK(real(dpy, format, 704, 448, pool, 1, attrs, num_attrs) == VA_STATUS_SUCCESS);
        publish_target(dpy, pool[0]);
        CHECK(early[0].desc.width == 704 && early[0].desc.height == 448);

        /* Use the first export to learn the device's native modifier. The
         * remaining targets must find it after an unsupported candidate. */
        uint64_t native = early[0].desc.objects[0].drm_format_modifier;
        uint64_t modifiers[] = { DRM_FORMAT_MOD_INVALID, DRM_FORMAT_MOD_LINEAR, native };
        VADRMFormatModifierList lists[sizeof pool / sizeof *pool];
        for (uint32_t i = 0; i < capacity - 1; ++i) {
            lists[i] = (VADRMFormatModifierList){ .num_modifiers = 3, .modifiers = modifiers };
        }
        VASurfaceAttrib *extended = calloc(num_attrs + 1, sizeof *extended);
        CHECK(extended);
        if (num_attrs) {
            memcpy(extended, attrs, num_attrs * sizeof *extended);
        }
        extended[num_attrs] = (VASurfaceAttrib){
            .type = VASurfaceAttribDRMFormatModifiers,
            .flags = VA_SURFACE_ATTRIB_SETTABLE,
            .value = { .type = VAGenericValueTypePointer, .value.p = lists },
        };
        /* Both sizes have a 704-byte pitch and 448 padded luma rows. */
        uint32_t w = mixed_sizes() ? 672 : 704;
        uint32_t h = mixed_sizes() ? 416 : 448;
        CHECK(real(dpy, format, w, h, pool + 1, capacity - 1, extended, num_attrs + 1)
              == VA_STATUS_SUCCESS);
        free(extended);
        memset(modifiers, 0xff, sizeof modifiers);
        for (uint32_t i = 1; i < capacity; ++i) {
            publish_target(dpy, pool[i]);
            CHECK(early[i].desc.width == w && early[i].desc.height == h);
            CHECK(early[i].desc.objects[0].drm_format_modifier == native);
        }
    }
    CHECK(count <= published - used);
    memcpy(ids, pool + used, count * sizeof *ids);
    used += count;
    return VA_STATUS_SUCCESS;
}

/* The VP9 resize fixture has three pictures. Keep the first context
 * while FFmpeg replaces its surface pool for the hidden frame and back. */
static VAContextID vp9_context = VA_INVALID_ID;
static uint32_t vp9_creates;
static VAContextID vp9_deferred[2];

VAStatus vaDestroyContext(VADisplay dpy, VAContextID id)
{
    typeof(&vaDestroyContext) real = dlsym(RTLD_NEXT, "vaDestroyContext");
    CHECK(real);
    if (getenv("NV_TEST_VP9_PENDING")) {
        CHECK(vp9_creates >= 1 && vp9_creates <= 3);
        if (vp9_creates < 3) {
            vp9_deferred[vp9_creates - 1] = id;
            return VA_STATUS_SUCCESS;
        }
        for (uint32_t i = 0; i < 2; ++i)
            CHECK(real(dpy, vp9_deferred[i]) == VA_STATUS_SUCCESS);
    }
    if (vp9_context != VA_INVALID_ID && id == vp9_context && vp9_creates < 3)
        return VA_STATUS_SUCCESS;
    return real(dpy, id);
}

VAStatus vaCreateContext(VADisplay dpy, VAConfigID config, int32_t width, int32_t height,
                         int32_t flags, VASurfaceID *targets, int32_t count, VAContextID *id)
{
    typeof(&vaCreateContext) real = dlsym(RTLD_NEXT, "vaCreateContext");
    CHECK(real);
    if (getenv("NV_TEST_PADDED")) {
        CHECK(published > 0);
        fprintf(stderr, "Exported %u surfaces before vaCreateContext\n", published);
        created_context = true;
        width = 1920;
        height = 1080;
    }
    if (getenv("NV_TEST_VP9_PENDING"))
        ++vp9_creates;
    if (getenv("NV_TEST_VP9_SINGLE_CONTEXT")) {
        ++vp9_creates;
        CHECK(vp9_creates <= 3 && width <= 640 && height <= 368);
        if (vp9_creates == 1) {
            VAStatus status = real(dpy, config, 640, 368, flags, targets, count, id);
            if (status == VA_STATUS_SUCCESS)
                vp9_context = *id;
            return status;
        }
        CHECK(vp9_context != VA_INVALID_ID);
        *id = vp9_context;
        fprintf(stderr, "Reusing VP9 context %u for %dx%d\n", *id, width, height);
        return VA_STATUS_SUCCESS;
    }
    return real(dpy, config, width, height, flags, targets, count, id);
}
