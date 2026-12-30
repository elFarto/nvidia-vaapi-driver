#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <drm_fourcc.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

#include "drm/fourcc.h"
#include "export_desc.h"
#include "fourcc.h"

static int32_t failures;
static const nv_presentation_policy policy = {0};

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,  \
                    #cond);                                           \
            ++failures;                                               \
        }                                                             \
    } while (0)

static nv_layout nv12_layout(void)
{
    nv_layout layout = {0};
    layout.width = 640;
    layout.height = 360;
    layout.fourcc = DRM_FORMAT_NV12;
    layout.plane_count = 2;
    layout.object_count = 1;
    layout.planes[0] = (nv_plane){ .object_index = 0, .pitch = 768,
                                   .padded_rows = 360, .offset = 0 };
    layout.planes[1] = (nv_plane){ .object_index = 0, .pitch = 768,
                                   .padded_rows = 180, .offset = 0x43800 };
    layout.image_size = 0x5e800;
    layout.allocation_size = 0x60000;
    return layout;
}

static void test_composed(void)
{
    nv_layout layout = nv12_layout();
    VADRMPRIME3SurfaceDescriptor out = {0};
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 7, 0x60000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_NV12);
    CHECK(out.width == 640 && out.height == 360);
    CHECK(out.num_objects == 1);
    CHECK(out.objects[0].fd == 7);
    CHECK(out.objects[0].size == 0x60000);
    CHECK(out.objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR);
    CHECK(out.num_layers == 1);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_NV12);
    CHECK(out.layers[0].num_planes == 2);
    CHECK(out.layers[0].object_index[0] == 0);
    CHECK(out.layers[0].object_index[1] == 0);
    CHECK(out.layers[0].offset[0] == 0);
    CHECK(out.layers[0].offset[1] == 0x43800);
    CHECK(out.layers[0].pitch[0] == 768);
    CHECK(out.layers[0].pitch[1] == 768);
}

static void test_separate(void)
{
    nv_layout layout = nv12_layout();
    VADRMPRIME3SurfaceDescriptor out = {0};
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 9, 0x60000 }, &policy, &out) == 0);
    CHECK(out.num_layers == 2);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_R8);
    CHECK(out.layers[0].num_planes == 1);
    CHECK(out.layers[0].object_index[0] == 0);
    CHECK(out.layers[0].offset[0] == 0);
    CHECK(out.layers[0].pitch[0] == 768);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_GR88);
    CHECK(out.layers[1].num_planes == 1);
    CHECK(out.layers[1].object_index[0] == 0);
    CHECK(out.layers[1].offset[0] == 0x43800);
    CHECK(out.layers[1].pitch[0] == 768);

    layout.modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 1);
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 9, 0x60000 }, &policy, &out) == 0);
    CHECK(out.objects[0].drm_format_modifier == layout.modifier);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_RG88);

    nv_layout high = nv12_layout();
    high.fourcc = DRM_FORMAT_P010;
    CHECK(nv_va_export_fill_descriptor(&high, VA_FOURCC_P010,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 9, 0x60000 }, &policy, &out) == 0);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_R16);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_GR1616);
    high.modifier = layout.modifier;
    CHECK(nv_va_export_fill_descriptor(&high, VA_FOURCC_P010,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 9, 0x60000 }, &policy, &out) == 0);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_RG1616);

    nv_layout p012 = nv12_layout();
    p012.fourcc = DRM_FORMAT_P012;
    CHECK(nv_va_export_fill_descriptor(&p012, VA_FOURCC_P012,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 9, 0x60000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_P016);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_P016);
    CHECK(nv_va_export_fill_descriptor(&p012, VA_FOURCC_P012,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 9, 0x60000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_P016);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_R16);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_GR1616);

    nv_layout p212 = nv12_layout();
    p212.fourcc = DRM_FORMAT_P212;
    p212.height = 360;
    p212.planes[0] = (nv_plane){ .object_index = 0, .pitch = 1280,
                                 .padded_rows = 384, .offset = 0 };
    p212.planes[1] = (nv_plane){ .object_index = 0, .pitch = 1280,
                                 .padded_rows = 384, .offset = 0x78000 };
    p212.image_size = 0xf0000;
    p212.allocation_size = 0xf0000;
    CHECK(nv_va_export_fill_descriptor(&p212, VA_FOURCC_P212,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 3, 0xf0000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_P212 && out.layers[0].drm_format == DRM_FORMAT_P212);
    CHECK(out.layers[0].pitch[1] == 1280 && out.layers[0].offset[1] == 0x78000);
    CHECK(nv_va_export_fill_descriptor(&p212, VA_FOURCC_P212,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 3, 0xf0000 }, &policy, &out) == 0);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_R16);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_GR1616);
    p212.modifier = layout.modifier;
    CHECK(nv_va_export_fill_descriptor(&p212, VA_FOURCC_P212,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 3, 0xf0000 }, &policy, &out) == 0);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_RG1616);

    nv_layout nv16 = nv12_layout();
    nv16.fourcc = DRM_FORMAT_NV16;
    nv16.planes[1].padded_rows = 360;
    nv16.planes[1].offset = 0x43800;
    CHECK(nv_va_export_fill_descriptor(&nv16, VA_FOURCC_P208,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 5, 0x60000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_P208);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_R8);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_GR88);

    nv_layout yuv = {0};
    yuv.width = 64;
    yuv.height = 64;
    yuv.fourcc = DRM_FORMAT_YUV444;
    yuv.plane_count = 3;
    yuv.object_count = 1;
    yuv.planes[0] = (nv_plane){ .pitch = 64, .padded_rows = 64, .offset = 0 };
    yuv.planes[1] = (nv_plane){ .pitch = 64, .padded_rows = 64, .offset = 0x1000 };
    yuv.planes[2] = (nv_plane){ .pitch = 64, .padded_rows = 64, .offset = 0x2000 };
    CHECK(nv_va_export_fill_descriptor(&yuv, VA_FOURCC_444P,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 4, 0x3000 }, &policy, &out) == 0);
    CHECK(out.num_layers == 3);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(out.layers[i].drm_format == DRM_FORMAT_R8);
        CHECK(out.layers[i].num_planes == 1);
        CHECK(out.layers[i].offset[0] == i * 0x1000);
    }

    nv_layout q416 = {0};
    q416.width = 64;
    q416.height = 64;
    q416.fourcc = DRM_FORMAT_S416;
    q416.plane_count = 3;
    q416.object_count = 1;
    q416.planes[0] = (nv_plane){ .pitch = 128, .padded_rows = 64, .offset = 0 };
    q416.planes[1] = (nv_plane){ .pitch = 128, .padded_rows = 64, .offset = 0x2000 };
    q416.planes[2] = (nv_plane){ .pitch = 128, .padded_rows = 64, .offset = 0x4000 };
    CHECK(nv_va_export_fill_descriptor(&q416, VA_FOURCC_Q416,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 5, 0x6000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_Q416 && out.num_layers == 1);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_S416 && out.layers[0].num_planes == 3);
    CHECK(nv_va_export_fill_descriptor(&q416, VA_FOURCC_Q416,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 5, 0x6000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_Q416 && out.num_layers == 3);
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK(out.layers[i].drm_format == DRM_FORMAT_R16);
        CHECK(out.layers[i].num_planes == 1);
        CHECK(out.layers[i].offset[0] == i * 0x2000);
        CHECK(out.layers[i].pitch[0] == 128);
    }

    nv_layout nv24 = {0};
    nv24.width = 64;
    nv24.height = 64;
    nv24.fourcc = DRM_FORMAT_NV24;
    nv24.plane_count = 2;
    nv24.object_count = 1;
    nv24.planes[0] = (nv_plane){ .pitch = 64, .padded_rows = 64, .offset = 0 };
    nv24.planes[1] = (nv_plane){ .pitch = 128, .padded_rows = 64, .offset = 0x1000 };
    CHECK(nv_va_export_fill_descriptor(&nv24, VA_FOURCC_NV24,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 5, 0x4000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_NV24 && out.num_layers == 1);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_NV24 && out.layers[0].num_planes == 2);
    CHECK(out.layers[0].pitch[0] == 64 && out.layers[0].pitch[1] == 128);
    CHECK(out.layers[0].offset[1] == 0x1000);
    CHECK(nv_va_export_fill_descriptor(&nv24, VA_FOURCC_NV24,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 5, 0x4000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_NV24 && out.num_layers == 2);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_R8 && out.layers[0].pitch[0] == 64);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_GR88 && out.layers[1].pitch[0] == 128);
    nv24.modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 1);
    CHECK(nv_va_export_fill_descriptor(&nv24, VA_FOURCC_NV24,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 5, 0x4000 }, &policy, &out) == 0);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_RG88);

    nv_layout p410 = {0};
    p410.width = 64;
    p410.height = 64;
    p410.fourcc = DRM_FORMAT_P410;
    p410.plane_count = 2;
    p410.object_count = 1;
    p410.planes[0] = (nv_plane){ .pitch = 128, .padded_rows = 64, .offset = 0 };
    p410.planes[1] = (nv_plane){ .pitch = 256, .padded_rows = 64, .offset = 0x2000 };
    CHECK(nv_va_export_fill_descriptor(&p410, VA_FOURCC_P410,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 6, 0x8000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_P410 && out.layers[0].drm_format == DRM_FORMAT_P410);
    CHECK(out.layers[0].num_planes == 2 && out.layers[0].pitch[1] == 256);
    CHECK(nv_va_export_fill_descriptor(&p410, VA_FOURCC_P410,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 6, 0x8000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_P410 && out.num_layers == 2);
    CHECK(out.layers[0].drm_format == DRM_FORMAT_R16 && out.layers[0].pitch[0] == 128);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_GR1616 && out.layers[1].pitch[0] == 256);
    p410.modifier = nv24.modifier;
    CHECK(nv_va_export_fill_descriptor(&p410, VA_FOURCC_P410,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 6, 0x8000 }, &policy, &out) == 0);
    CHECK(out.layers[1].drm_format == DRM_FORMAT_RG1616);

    nv_layout p412 = p410;
    p412.fourcc = DRM_FORMAT_P412;
    CHECK(nv_va_export_fill_descriptor(&p412, VA_FOURCC_P412,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 6, 0x8000 }, &policy, &out) == 0);
    CHECK(out.fourcc == VA_FOURCC_P412 && out.layers[0].drm_format == DRM_FORMAT_P412);
}

static void test_split(void)
{
    nv_layout layout = nv12_layout();
    layout.object_count = 2;
    layout.planes[1].object_index = 1;
    layout.planes[1].offset = 0;
    layout.modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 1);
    nv_export_object objects[] = { { 7, 0x50000 }, { 8, 0x30000 } };
    VADRMPRIME3SurfaceDescriptor out;
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       objects, &policy, &out) == 0);
    CHECK(out.num_objects == 2 && out.num_layers == 1 && out.layers[0].num_planes == 2);
    CHECK(out.objects[0].fd == 7 && out.objects[1].fd == 8);
    CHECK(out.objects[0].size == 0x50000 && out.objects[1].size == 0x30000);
    CHECK(out.layers[0].object_index[1] == 1 && !out.layers[0].offset[1]);
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       objects, &policy, &out) == 0);
    CHECK(out.num_objects == 2 && out.num_layers == 2);
    CHECK(out.layers[1].object_index[0] == 1 && !out.layers[1].offset[0]);
    CHECK(out.objects[1].drm_format_modifier == layout.modifier);
}

static void test_errors(void)
{
    nv_layout layout = nv12_layout();
    VADRMPRIME3SurfaceDescriptor out = {0};
    CHECK(nv_va_export_fill_descriptor(nullptr, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 1, 0x1000 }, &policy, &out) == -EINVAL);
    CHECK(nv_va_export_fill_descriptor(&layout, 0,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 1, 0x1000 }, &policy, &out) == -EINVAL);
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ -1, 0x1000 }, &policy, &out) == -EINVAL);
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 1, 0x1000 }, &policy, nullptr) == -EINVAL);
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12, 0,
                                       &(nv_export_object){ 1, 0x1000 }, &policy, &out) == -EINVAL);
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS |
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 1, 0x1000 }, &policy, &out) == -EINVAL);
    layout.object_count = NV_SURFACE_MAX_OBJECTS + 1;
    CHECK(nv_va_export_fill_descriptor(&layout, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &(nv_export_object){ 1, 0x1000 }, &policy, &out) == -ENOTSUP);

    nv_layout unknown = nv12_layout();
    unknown.fourcc = DRM_FORMAT_P010;
    CHECK(nv_va_export_fill_descriptor(&unknown, VA_FOURCC_P010,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 1, 0x1000 }, &policy, &out) == 0);
    unknown.fourcc = 0x12345678u;
    CHECK(nv_va_export_fill_descriptor(&unknown, VA_FOURCC_NV12,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &(nv_export_object){ 1, 0x1000 }, &policy, &out) == -ENOTSUP);
}

int32_t main(void)
{
    test_composed();
    test_separate();
    test_split();
    test_errors();
    if (failures) {
        fprintf(stderr, "va_export: %d failure(s)\n", failures);
        return 1;
    }
    printf("va_export: PASS\n");
    return 0;
}
