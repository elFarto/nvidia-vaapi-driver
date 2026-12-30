/* Direct VA-API H.264 High 4:2:2 progressive I/P decode check.
 *
 * FFmpeg 8.1 does not offer VA-API for H.264 4:2:2 bitstreams, so the
 * check-va-h264.sh FFmpeg probe cannot exercise this path. Build the VA
 * picture and slice buffers from the parsed bitstream, decode into the
 * driver's native NV16/P210 surfaces, export separate layers, sample both
 * planes through EGL and compare them with a software-decoded raw frame. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <xf86drm.h>

#define GST_USE_UNSTABLE_API
#include <gst/codecparsers/gsth264parser.h>

#ifndef DRM_FORMAT_P212
#define DRM_FORMAT_P212 fourcc_code('P', '2', '1', '2')
#endif
#ifndef VA_FOURCC_P208
#define VA_FOURCC_P208 VA_FOURCC('P', '2', '0', '8')
#endif
#ifndef VA_FOURCC_P210
#define VA_FOURCC_P210 VA_FOURCC('P', '2', '1', '0')
#endif

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            exit(EXIT_FAILURE);                                              \
        }                                                                    \
    } while (0)

static const char *node = "/dev/dri/renderD128";
static int32_t drm_fd = -1;
static uint32_t width = 640, height = 360;
static uint32_t expected_va_fourcc = VA_FOURCC_P208;
static uint32_t bytes_per_sample = 1;
static FILE *reference;
static EGLDisplay display;
static EGLContext context;
static void (*bind_image)(GLenum, void *);
static uint32_t frame_no;

static void init_egl(void)
{
    struct stat st;
    drmDevicePtr drm = nullptr;
    CHECK(stat(node, &st) == 0);
    CHECK(drmGetDeviceFromDevId(st.st_rdev, 0, &drm) == 0);
    PFNEGLQUERYDEVICESEXTPROC query =
        (void *)eglGetProcAddress("eglQueryDevicesEXT");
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
    CHECK(eglBindAPI(EGL_OPENGL_API));
    context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, nullptr);
    CHECK(context);
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context));
}

static void check_plane(const VADRMPRIMESurfaceDescriptor *desc, uint32_t plane)
{
    uint32_t object = desc->num_objects == 2 ? plane : 0;
    const uint64_t modifier = desc->objects[object].drm_format_modifier;
    CHECK(modifier == desc->objects[0].drm_format_modifier);
    CHECK(desc->layers[plane].num_planes == 1);
    const uint32_t plane_width = desc->width >> plane;
    const uint32_t plane_height = desc->height;
    const uint32_t visible_plane_height = height;
    bool nvidia = strstr((const char *)glGetString(GL_VENDOR), "NVIDIA") != nullptr;
    uint32_t uv = bytes_per_sample == 1 ? (nvidia ? DRM_FORMAT_RG88 : DRM_FORMAT_GR88)
                                        : (fourcc_mod_is_vendor(modifier, NVIDIA) ? DRM_FORMAT_RG1616 : DRM_FORMAT_GR1616);
    uint32_t plane_format = plane ? uv : (bytes_per_sample == 1 ? DRM_FORMAT_R8 : DRM_FORMAT_R16);
    CHECK(desc->layers[plane].drm_format == plane_format);
    CHECK(desc->layers[plane].object_index[0] == object);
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
    size_t bytes = (size_t)width * height * bytes_per_sample;
    uint8_t *actual = malloc(bytes), *expected = malloc(bytes);
    CHECK(actual && expected);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    GLuint texture;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    bind_image(GL_TEXTURE_2D, image);
    CHECK(glGetError() == GL_NO_ERROR);
    GLuint framebuffer;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    glReadPixels(0, 0, width >> plane, visible_plane_height,
                 plane ? GL_RG : GL_RED,
                 bytes_per_sample == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE,
                 actual);
    CHECK(glGetError() == GL_NO_ERROR);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture);
    eglDestroyImage(display, image);
    CHECK(fread(expected, 1, bytes, reference) == bytes);
    for (size_t i = 0; i < bytes; ++i) {
        if (expected[i] != actual[i]) {
            fprintf(stderr, "frame %u plane %u byte %zu: expected %u, got %u\n",
                    frame_no, plane, i, expected[i], actual[i]);
            exit(EXIT_FAILURE);
        }
    }
    free(actual);
    free(expected);
}

struct decode_state {
    VAContextID ctx;
    VASurfaceID surfaces[4];
    bool have_ref;
    VASurfaceID ref_id;
    uint16_t ref_frame_num;
    int32_t ref_poc;
    int32_t prev_poc_lsb;
    int32_t prev_poc_msb;
    uint32_t frames;
};

static void decode_frame(VADisplay dpy, struct decode_state *st,
                         const GstH264NalUnit *nal, const GstH264SliceHdr *slice)
{
    const GstH264PPS *pps = slice->pps;
    const GstH264SPS *sps = pps->sequence;
    bool idr = nal->type == GST_H264_NAL_SLICE_IDR;
    uint32_t slice_type = slice->type % 5;
    CHECK(sps->chroma_format_idc == 2);
    CHECK(sps->frame_mbs_only_flag && !sps->mb_adaptive_frame_field_flag);
    CHECK(slice->first_mb_in_slice == 0);
    CHECK(slice_type == (idr ? 2u : 0u));
    CHECK(sps->bit_depth_luma_minus8 == (bytes_per_sample == 1 ? 0 : 2));
    CHECK(sps->bit_depth_luma_minus8 == sps->bit_depth_chroma_minus8);

    int32_t poc = 0;
    if (!idr) {
        if (sps->pic_order_cnt_type == 0) {
            int32_t max_lsb = 1 << (sps->log2_max_pic_order_cnt_lsb_minus4 + 4);
            int32_t lsb = slice->pic_order_cnt_lsb;
            if (lsb < st->prev_poc_lsb && st->prev_poc_lsb - lsb >= max_lsb / 2)
                st->prev_poc_msb += max_lsb;
            else if (lsb > st->prev_poc_lsb && lsb - st->prev_poc_lsb > max_lsb / 2)
                st->prev_poc_msb -= max_lsb;
            st->prev_poc_lsb = lsb;
            poc = st->prev_poc_msb + lsb;
        } else if (sps->pic_order_cnt_type == 2) {
            poc = 2 * (int32_t)slice->frame_num;
        } else {
            fprintf(stderr, "unsupported POC type %u\n", sps->pic_order_cnt_type);
            exit(EXIT_FAILURE);
        }
    } else {
        st->prev_poc_lsb = 0;
        st->prev_poc_msb = 0;
    }

    uint32_t slot = st->frames % 4;
    VASurfaceID target = st->surfaces[slot];
    CHECK(target != st->ref_id);

    VAPictureParameterBufferH264 params = {0};
    params.CurrPic = (VAPictureH264){
        .picture_id = target,
        .frame_idx = slice->frame_num,
        .flags = nal->ref_idc ? VA_PICTURE_H264_SHORT_TERM_REFERENCE : 0,
        .TopFieldOrderCnt = poc,
        .BottomFieldOrderCnt = poc,
    };
    for (uint32_t i = 0; i < 16; ++i) {
        params.ReferenceFrames[i] = (VAPictureH264){
            .picture_id = VA_INVALID_SURFACE,
            .flags = VA_PICTURE_H264_INVALID,
        };
    }
    if (!idr && st->have_ref) {
        params.ReferenceFrames[0] = (VAPictureH264){
            .picture_id = st->ref_id,
            .frame_idx = st->ref_frame_num,
            .flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE,
            .TopFieldOrderCnt = st->ref_poc,
            .BottomFieldOrderCnt = st->ref_poc,
        };
    }
    params.picture_width_in_mbs_minus1 = (uint16_t)sps->pic_width_in_mbs_minus1;
    params.picture_height_in_mbs_minus1 = (uint16_t)sps->pic_height_in_map_units_minus1;
    params.bit_depth_luma_minus8 = sps->bit_depth_luma_minus8;
    params.bit_depth_chroma_minus8 = sps->bit_depth_chroma_minus8;
    params.num_ref_frames = (uint8_t)sps->num_ref_frames;
    params.seq_fields.bits.chroma_format_idc = sps->chroma_format_idc;
    params.seq_fields.bits.frame_mbs_only_flag = sps->frame_mbs_only_flag;
    params.seq_fields.bits.direct_8x8_inference_flag = sps->direct_8x8_inference_flag;
    params.seq_fields.bits.log2_max_frame_num_minus4 = sps->log2_max_frame_num_minus4;
    params.seq_fields.bits.pic_order_cnt_type = sps->pic_order_cnt_type;
    params.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = sps->log2_max_pic_order_cnt_lsb_minus4;
    params.seq_fields.bits.delta_pic_order_always_zero_flag = sps->delta_pic_order_always_zero_flag;
    params.pic_init_qp_minus26 = pps->pic_init_qp_minus26;
    params.pic_init_qs_minus26 = pps->pic_init_qs_minus26;
    params.chroma_qp_index_offset = pps->chroma_qp_index_offset;
    params.second_chroma_qp_index_offset = pps->second_chroma_qp_index_offset;
    params.pic_fields.bits.entropy_coding_mode_flag = pps->entropy_coding_mode_flag;
    params.pic_fields.bits.weighted_pred_flag = pps->weighted_pred_flag;
    params.pic_fields.bits.weighted_bipred_idc = pps->weighted_bipred_idc;
    params.pic_fields.bits.transform_8x8_mode_flag = pps->transform_8x8_mode_flag;
    params.pic_fields.bits.constrained_intra_pred_flag = pps->constrained_intra_pred_flag;
    params.pic_fields.bits.pic_order_present_flag = pps->pic_order_present_flag;
    params.pic_fields.bits.deblocking_filter_control_present_flag = pps->deblocking_filter_control_present_flag;
    params.pic_fields.bits.redundant_pic_cnt_present_flag = pps->redundant_pic_cnt_present_flag;
    params.pic_fields.bits.reference_pic_flag = nal->ref_idc != 0;
    params.frame_num = slice->frame_num;

    VAIQMatrixBufferH264 iq = {0};
    memset(iq.ScalingList4x4, 16, sizeof iq.ScalingList4x4);
    memset(iq.ScalingList8x8, 16, sizeof iq.ScalingList8x8);

    VASliceParameterBufferH264 sp = {0};
    sp.slice_data_size = nal->size;
    sp.slice_data_offset = 0;
    sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    sp.slice_data_bit_offset = 0;
    sp.first_mb_in_slice = (uint16_t)slice->first_mb_in_slice;
    sp.slice_type = (uint8_t)slice->type;
    sp.direct_spatial_mv_pred_flag = slice->direct_spatial_mv_pred_flag;
    sp.num_ref_idx_l0_active_minus1 = slice->num_ref_idx_l0_active_minus1;
    sp.num_ref_idx_l1_active_minus1 = slice->num_ref_idx_l1_active_minus1;
    sp.cabac_init_idc = slice->cabac_init_idc;
    sp.slice_qp_delta = slice->slice_qp_delta;
    sp.disable_deblocking_filter_idc = slice->disable_deblocking_filter_idc;
    sp.slice_alpha_c0_offset_div2 = slice->slice_alpha_c0_offset_div2;
    sp.slice_beta_offset_div2 = slice->slice_beta_offset_div2;

    VABufferID bufs[4];
    CHECK(vaCreateBuffer(dpy, st->ctx, VAPictureParameterBufferType,
                         sizeof params, 1, &params, &bufs[0]) == VA_STATUS_SUCCESS);
    CHECK(vaCreateBuffer(dpy, st->ctx, VAIQMatrixBufferType,
                         sizeof iq, 1, &iq, &bufs[1]) == VA_STATUS_SUCCESS);
    CHECK(vaCreateBuffer(dpy, st->ctx, VASliceParameterBufferType,
                         sizeof sp, 1, &sp, &bufs[2]) == VA_STATUS_SUCCESS);
    CHECK(vaCreateBuffer(dpy, st->ctx, VASliceDataBufferType,
                         nal->size, 1, nal->data + nal->offset, &bufs[3]) == VA_STATUS_SUCCESS);
    CHECK(vaBeginPicture(dpy, st->ctx, target) == VA_STATUS_SUCCESS);
    CHECK(vaRenderPicture(dpy, st->ctx, bufs, 4) == VA_STATUS_SUCCESS);
    CHECK(vaEndPicture(dpy, st->ctx) == VA_STATUS_SUCCESS);
    for (uint32_t i = 0; i < 4; ++i)
        (void)vaDestroyBuffer(dpy, bufs[i]);
    CHECK(vaSyncSurface(dpy, target) == VA_STATUS_SUCCESS);

    VADRMPRIMESurfaceDescriptor desc = {0};
    CHECK(vaExportSurfaceHandle(dpy, target, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == expected_va_fourcc);
    CHECK(desc.num_layers == 2);
    CHECK(desc.layers[0].drm_format == (bytes_per_sample == 1 ? DRM_FORMAT_R8 : DRM_FORMAT_R16));
    check_plane(&desc, 0);
    check_plane(&desc, 1);
    for (uint32_t i = 0; i < desc.num_objects; ++i)
        close(desc.objects[i].fd);

    frame_no++;
    st->frames++;
    if (nal->ref_idc) {
        st->have_ref = true;
        st->ref_id = target;
        st->ref_frame_num = slice->frame_num;
        st->ref_poc = poc;
    }
}

int32_t main(int32_t argc, char **argv)
{
    CHECK(argc == 6 || argc == 7);
    const char *input = argv[1];
    const char *ref = argv[2];
    const char *fmt = argv[3];
    width = (uint32_t)strtoul(argv[4], nullptr, 0);
    height = (uint32_t)strtoul(argv[5], nullptr, 0);
    CHECK(width && !(width & 15) && height && !(height & 1));
    if (argc == 7)
        node = argv[6];
    if (!strcmp(fmt, "p208")) {
        expected_va_fourcc = VA_FOURCC_P208;
        bytes_per_sample = 1;
    } else if (!strcmp(fmt, "p210")) {
        expected_va_fourcc = VA_FOURCC_P210;
        bytes_per_sample = 2;
    } else {
        fprintf(stderr, "unknown format %s\n", fmt);
        return 1;
    }
    reference = fopen(ref, "rb");
    CHECK(reference);
    FILE *f = fopen(input, "rb");
    CHECK(f);
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    rewind(f);
    CHECK(len > 0);
    uint8_t *data = malloc((size_t)len);
    CHECK(data && fread(data, 1, (size_t)len, f) == (size_t)len);
    fclose(f);

    init_egl();
    drm_fd = open(node, O_RDWR | O_CLOEXEC);
    CHECK(drm_fd >= 0);
    VADisplay dpy = vaGetDisplayDRM(drm_fd);
    int32_t major, minor;
    CHECK(dpy && vaInitialize(dpy, &major, &minor) == VA_STATUS_SUCCESS);
    VAConfigID cfg;
    CHECK(vaCreateConfig(dpy, VAProfileH264High422, VAEntrypointVLD, nullptr, 0, &cfg) == VA_STATUS_SUCCESS);
    struct decode_state st = {0};
    uint32_t coded_height = (height + 15) & ~15u;
    CHECK(vaCreateContext(dpy, cfg, (int32_t)width, (int32_t)coded_height, VA_PROGRESSIVE, nullptr, 0, &st.ctx) == VA_STATUS_SUCCESS);
    CHECK(vaCreateSurfaces(dpy, bytes_per_sample == 1 ? VA_RT_FORMAT_YUV422 : VA_RT_FORMAT_YUV422_10,
                           width, coded_height, st.surfaces, 4, nullptr, 0) == VA_STATUS_SUCCESS);

    GstH264NalParser *parser = gst_h264_nal_parser_new();
    CHECK(parser);
    for (size_t offset = 0; offset + 3 < (size_t)len;) {
        GstH264NalUnit nal = {0};
        GstH264ParserResult parsed = gst_h264_parser_identify_nalu(parser, data, (guint)offset, (gsize)len, &nal);
        CHECK(parsed == GST_H264_PARSER_OK || parsed == GST_H264_PARSER_NO_NAL_END);
        size_t next = (size_t)nal.offset + nal.size;
        CHECK(next > offset && next <= (size_t)len);
        offset = next;
        if (nal.type == GST_H264_NAL_SPS || nal.type == GST_H264_NAL_PPS) {
            CHECK(gst_h264_parser_parse_nal(parser, &nal) == GST_H264_PARSER_OK);
        } else if (nal.type == GST_H264_NAL_SLICE || nal.type == GST_H264_NAL_SLICE_IDR) {
            GstH264SliceHdr slice = {0};
            CHECK(gst_h264_parser_parse_slice_hdr(parser, &nal, &slice, TRUE, TRUE) == GST_H264_PARSER_OK);
            decode_frame(dpy, &st, &nal, &slice);
        }
    }
    CHECK(fgetc(reference) == EOF && feof(reference));
    fprintf(stderr, "Matched %u %s frames\n", frame_no, strcmp(fmt, "p208") ? "P210" : "P208");
    gst_h264_nal_parser_free(parser);
    free(data);
    fclose(reference);
    vaDestroySurfaces(dpy, st.surfaces, 4);
    vaDestroyContext(dpy, st.ctx);
    vaDestroyConfig(dpy, cfg);
    vaTerminate(dpy);
    close(drm_fd);
    eglDestroyContext(display, context);
    eglTerminate(display);
    return 0;
}
