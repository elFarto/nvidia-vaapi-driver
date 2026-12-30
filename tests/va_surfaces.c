#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <drm_fourcc.h>
#include <va/va_drmcommon.h>

#include "context.h"
#include "drm/fourcc.h"
#include "driver.h"
#include "fourcc.h"
#include "rm/video_classes.h"
#include "video/plan.h"
#include "surface.h"

static int32_t failures;

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,  \
                    #cond);                                           \
            ++failures;                                               \
        }                                                             \
    } while (0)

static const uint32_t test_formats[] = {
    DRM_FORMAT_NV12, DRM_FORMAT_NV21, DRM_FORMAT_NV16,
    DRM_FORMAT_P010, DRM_FORMAT_P210, DRM_FORMAT_P212, DRM_FORMAT_YUV444,
    DRM_FORMAT_S416, DRM_FORMAT_NV24, DRM_FORMAT_P410, DRM_FORMAT_P412,
};

static void init_device(rm_device *dev)
{
    *dev = (rm_device){0};
    for (size_t i = 0; i < sizeof test_formats / sizeof *test_formats; ++i) {
        dev->profile.surface_formats |= nv_format_bit(test_formats[i]);
    }
    dev->profile.max_surface_width = 4096;
    dev->profile.max_surface_height = 4096;
    pthread_mutex_init(&dev->rm_lock, nullptr);
}

static VASurfaceAttrib int_attr(VASurfaceAttribType type, int32_t value)
{
    VASurfaceAttrib attr = {0};
    attr.type = type;
    attr.value.type = VAGenericValueTypeInteger;
    attr.value.value.i = value;
    return attr;
}

static void test_desc_parse(const rm_profile *profile)
{
    nv_surface_desc desc = {0};
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   nullptr, 0, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.width == 640 && desc.height == 360);
    CHECK(desc.fourcc == DRM_FORMAT_NV12);
    CHECK(desc.usage ==
          (NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE));
    CHECK(!desc.modifier_count);

    VASurfaceAttrib attrs[4] = {0};
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_NV21);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_NV21);

    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_P010);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_I420);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_444P);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_YUV444);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_10, 640, 360,
                                   nullptr, 0, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_S416);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_12, 640, 360,
                                   nullptr, 0, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_S416);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_Q416);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_10, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_S416);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_12, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_S416);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);

    /* Semiplanar 4:4:4 maps NV24/P410/P412 to the matching DRM formats. */
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_NV24);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_NV24);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_10, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_P410);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_10, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_P410);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_12, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_P412);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_12, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_P412);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV444_10, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);

    /* Semiplanar 4:2:2 maps P208/NV16, P210 and P212 to NV16/P210/P212. */
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV422, 640, 360,
                                   nullptr, 0, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_NV16);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV422_10, 640, 360,
                                   nullptr, 0, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_P210);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV422_12, 640, 360,
                                   nullptr, 0, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_P212);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_P208);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV422, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_NV16);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC('N', 'V', '1', '6'));
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV422, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_NV16);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_P210);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV422_10, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_P210);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_P212);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV422_12, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.fourcc == DRM_FORMAT_P212);
    attrs[0] = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_P210);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV422, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);

    uint64_t modifiers[] = {0x1234};
    VADRMFormatModifierList modifier_list = {
        .num_modifiers = 1,
        .modifiers = modifiers,
    };
    attrs[0] = (VASurfaceAttrib){
        .type = VASurfaceAttribDRMFormatModifiers,
        .value = {
            .type = VAGenericValueTypePointer,
            .value.p = &modifier_list,
        },
    };
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK(desc.modifier_count == 1 && desc.modifiers[0] == 0x1234);

    VADRMFormatModifierList bad_list = {
        .num_modifiers = 1,
        .modifiers = nullptr,
    };
    attrs[0].value.value.p = &bad_list;
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    attrs[0].value.type = VAGenericValueTypeInteger;
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);

    attrs[0] = int_attr(VASurfaceAttribUsageHint,
                        VA_SURFACE_ATTRIB_USAGE_HINT_DISPLAY);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK((desc.usage & NV_SURFACE_USAGE_EXPORT) != 0);
    attrs[0] = int_attr(VASurfaceAttribUsageHint, 0);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    CHECK((desc.usage & NV_SURFACE_USAGE_EXPORT) == 0);

    attrs[0] = int_attr(VASurfaceAttribMemoryType,
                        VA_SURFACE_ATTRIB_MEM_TYPE_VA);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) == VA_STATUS_SUCCESS);
    attrs[0] = int_attr(VASurfaceAttribMemoryType,
                        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
    attrs[0] = (VASurfaceAttrib){
        .type = VASurfaceAttribExternalBufferDescriptor,
        .value = {
            .type = VAGenericValueTypePointer,
            .value.p = nullptr,
        },
    };
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);

    attrs[0] = int_attr(VASurfaceAttribPixelFormat, -1);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 1, 0, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);

    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 0, 360,
                                   nullptr, 0, 0, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_RGB32, 640, 360,
                                   nullptr, 0, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    CHECK(nv_va_surface_desc_parse(profile, 0, 640, 360, nullptr, 0, 0, &desc) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    CHECK(nv_va_surface_desc_parse(profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   nullptr, 1, 0, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(nv_va_surface_desc_parse(nullptr, VA_RT_FORMAT_YUV420, 640, 360,
                                   nullptr, 0, 0, &desc) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
}

static VASurfaceAttrib pointer_attr(VASurfaceAttribType type, const void *p)
{
    return (VASurfaceAttrib){
        .type = type,
        .flags = VA_SURFACE_ATTRIB_SETTABLE,
        .value = {
            .type = VAGenericValueTypePointer,
            .value.p = (void *)p,
        },
    };
}

static void test_import_desc(rm_device *dev)
{
    static const uint32_t formats[] = {
        DRM_FORMAT_NV12, DRM_FORMAT_P010, DRM_FORMAT_P012,
        DRM_FORMAT_P016, DRM_FORMAT_NV16, DRM_FORMAT_P210, DRM_FORMAT_P212,
        DRM_FORMAT_YUV444, DRM_FORMAT_S416, DRM_FORMAT_NV24,
        DRM_FORMAT_P410, DRM_FORMAT_P412,
    };
    rm_profile profile = {
        .max_surface_width = 4096, .max_surface_height = 4096,
    };
    for (size_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
        profile.surface_formats |= nv_format_bit(formats[i]);
    }
    (void)dev;
    uint64_t block = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 1);
    VADRMPRIMESurfaceDescriptor prime = {
        .fourcc = VA_FOURCC_NV12,
        .width = 640, .height = 360,
        .num_objects = 1,
        .objects = {{ .fd = 7, .size = 393216, .drm_format_modifier = block }},
        .num_layers = 1,
        .layers = {{
            .drm_format = DRM_FORMAT_NV12, .num_planes = 2,
            .object_index = {0, 0}, .offset = {0, 245760},
            .pitch = {640, 640},
        }},
    };
    VASurfaceAttrib attrs[2] = {
        int_attr(VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2),
        pointer_attr(VASurfaceAttribExternalBufferDescriptor, &prime),
    };
    nv_surface_import import = {0};
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.fourcc == DRM_FORMAT_NV12);
    CHECK(import.object_count == 1 && !import.split_planes);
    CHECK(import.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(import.layout.gob_height == 1);
    CHECK(import.layout.modifier == block);
    CHECK(import.layout.object_count == 1);
    CHECK(import.layout.planes[0].offset == 0);
    CHECK(import.layout.planes[0].pitch == 640);
    CHECK(import.layout.planes[0].padded_rows == 384);
    CHECK(import.layout.planes[1].offset == 245760);
    CHECK(import.layout.planes[1].pitch == 640);
    CHECK(import.layout.planes[1].padded_rows == 192);
    CHECK(import.layout.image_size == 368640);
    CHECK(import.layout.allocation_size == 393216);
    CHECK(import.objects[0].fd == 7 && import.objects[0].size == 393216);
    CHECK(import.objects[0].map_offset == 0 && import.objects[0].map_size == 368640);

    /* GBM's 16-GOB rendering modifier at a non-contiguous UV offset. */
    prime.objects[0].drm_format_modifier =
        DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 4);
    prime.objects[0].size = 458752;
    prime.layers[0].offset[1] = 262144;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.gob_height == 4);
    CHECK(import.layout.planes[0].padded_rows == 384);
    CHECK(import.layout.planes[1].padded_rows == 256);
    CHECK(import.layout.image_size == 425984);
    CHECK(import.objects[0].map_size == 425984);

    /* P012 is described as P016 on export and maps back to P012. */
    prime.fourcc = VA_FOURCC_P016;
    prime.num_objects = 1;
    prime.objects[0].drm_format_modifier = block;
    prime.objects[0].size = 786432;
    prime.layers[0].drm_format = DRM_FORMAT_P016;
    prime.layers[0].offset[1] = 491520;
    prime.layers[0].pitch[0] = prime.layers[0].pitch[1] = 1280;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420_12, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.fourcc == DRM_FORMAT_P012);
    CHECK(import.layout.planes[0].pitch == 1280);
    CHECK(import.layout.planes[0].padded_rows == 384);
    CHECK(import.layout.planes[1].padded_rows == 192);
    CHECK(import.layout.image_size == 737280);

    /* 4:4:4 semiplanar has a full-width interleaved chroma surface. */
    prime.fourcc = VA_FOURCC_NV24;
    prime.num_objects = 1;
    prime.objects[0].drm_format_modifier = block;
    prime.objects[0].size = 0xc0000;
    prime.layers[0] = (typeof(prime.layers[0])){
        .drm_format = DRM_FORMAT_NV24, .num_planes = 2,
        .object_index = {0, 0}, .offset = {0, 245760},
        .pitch = {640, 1280},
    };
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV444, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.fourcc == DRM_FORMAT_NV24);
    CHECK(import.layout.planes[0].pitch == 640 && import.layout.planes[0].padded_rows == 384);
    CHECK(import.layout.planes[1].pitch == 1280 && import.layout.planes[1].padded_rows == 384);
    CHECK(import.layout.planes[1].offset == 245760 && import.layout.image_size == 737280);
    prime.fourcc = VA_FOURCC_P410;
    prime.objects[0].size = 0x180000;
    prime.layers[0] = (typeof(prime.layers[0])){
        .drm_format = DRM_FORMAT_P410, .num_planes = 2,
        .object_index = {0, 0}, .offset = {0, 491520},
        .pitch = {1280, 2560},
    };
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV444_10, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.fourcc == DRM_FORMAT_P410);
    CHECK(import.layout.planes[0].pitch == 1280 && import.layout.planes[0].padded_rows == 384);
    CHECK(import.layout.planes[1].pitch == 2560 && import.layout.planes[1].padded_rows == 384);
    CHECK(import.layout.planes[1].offset == 491520 && import.layout.image_size == 1474560);

    /* Separate layers carry one plane each. */
    prime.fourcc = VA_FOURCC_NV12;
    prime.objects[0].size = 393216;
    prime.layers[0].drm_format = DRM_FORMAT_R8;
    prime.layers[0].num_planes = 1;
    prime.layers[0].offset[0] = 0;
    prime.layers[0].pitch[0] = 640;
    prime.layers[0].object_index[0] = 0;
    prime.layers[0].offset[1] = 0;
    prime.layers[0].pitch[1] = 0;
    prime.layers[0].object_index[1] = 0;
    prime.num_layers = 2;
    prime.layers[1].drm_format = DRM_FORMAT_RG88;
    prime.layers[1].num_planes = 1;
    prime.layers[1].object_index[0] = 0;
    prime.layers[1].offset[0] = 245760;
    prime.layers[1].pitch[0] = 640;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.fourcc == DRM_FORMAT_NV12);
    CHECK(import.layout.planes[1].offset == 245760);

    prime.fourcc = VA_FOURCC_NV24;
    prime.objects[0].size = 0xc0000;
    prime.layers[0].drm_format = DRM_FORMAT_R8;
    prime.layers[0].pitch[0] = 640;
    prime.layers[1].drm_format = DRM_FORMAT_RG88;
    prime.layers[1].pitch[0] = 1280;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV444, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.fourcc == DRM_FORMAT_NV24);
    CHECK(import.layout.planes[1].pitch == 1280 && import.layout.planes[1].offset == 245760);
    prime.fourcc = VA_FOURCC_P410;
    prime.objects[0].size = 0x180000;
    prime.layers[0].drm_format = DRM_FORMAT_R16;
    prime.layers[0].offset[0] = 0;
    prime.layers[0].pitch[0] = 1280;
    prime.layers[1].drm_format = DRM_FORMAT_GR1616;
    prime.layers[1].offset[0] = 491520;
    prime.layers[1].pitch[0] = 2560;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV444_10, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.fourcc == DRM_FORMAT_P410);
    CHECK(import.layout.planes[1].pitch == 2560 && import.layout.planes[1].offset == 491520);

    /* Two objects are placed in one internal VA range for plane addressing. */
    VADRMPRIMESurfaceDescriptor split = {
        .fourcc = VA_FOURCC_NV12,
        .width = 640, .height = 360,
        .num_objects = 2,
        .objects = {
            { .fd = 7, .size = 262144, .drm_format_modifier = block },
            { .fd = 8, .size = 196608, .drm_format_modifier = block },
        },
        .num_layers = 1,
        .layers = {{
            .drm_format = DRM_FORMAT_NV12, .num_planes = 2,
            .object_index = {0, 1}, .offset = {0, 0}, .pitch = {640, 640},
        }},
    };
    attrs[1] = pointer_attr(VASurfaceAttribExternalBufferDescriptor, &split);
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.split_planes && import.object_count == 2);
    CHECK(import.objects[0].map_offset == 0);
    CHECK(import.objects[0].map_size == 640 * 368);
    CHECK(import.objects[1].map_offset ==
          ((640 * 368 + 4095) & ~4095ull));
    CHECK(import.layout.planes[1].offset ==
          import.objects[1].map_offset);
    CHECK(import.layout.image_size ==
          import.objects[1].map_offset + 640 * 192);

    /* Linear modifier, no forced block alignment. */
    prime.fourcc = VA_FOURCC_NV12;
    prime.num_layers = 1;
    prime.layers[0] = (typeof(prime.layers[0])){
        .drm_format = DRM_FORMAT_NV12, .num_planes = 2,
        .object_index = {0, 0}, .offset = {0, 245760},
        .pitch = {640, 640},
    };
    prime.objects[0].drm_format_modifier = DRM_FORMAT_MOD_LINEAR;
    prime.objects[0].size = 393216;
    attrs[1] = pointer_attr(VASurfaceAttribExternalBufferDescriptor, &prime);
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) == VA_STATUS_SUCCESS);
    CHECK(import.layout.image_kind == NV_IMAGE_LINEAR);
    CHECK(import.layout.gob_height == 0);
    CHECK(import.layout.planes[0].padded_rows == 384);
    CHECK(import.layout.planes[1].padded_rows == 192);

    /* Reject malformed descriptors before any allocation. */
    prime.objects[0].drm_format_modifier = block;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 361,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    prime.width = 640;
    prime.objects[0].size = 100000;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    prime.objects[0].size = 393216;
    prime.layers[0].offset[1] = 640 * 100;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    prime.layers[0].offset[1] = 245760;
    prime.layers[0].pitch[0] = 128;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    prime.layers[0].pitch[0] = 640;
    prime.layers[0].object_index[1] = 1;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    prime.layers[0].object_index[1] = 0;
    prime.objects[0].drm_format_modifier = 0x0100000000000001ull;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
    prime.objects[0].drm_format_modifier = block;
    prime.layers[0].drm_format = DRM_FORMAT_RG88;
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    prime.layers[0].drm_format = DRM_FORMAT_NV12;

    attrs[0] = int_attr(VASurfaceAttribMemoryType,
                        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2);
    attrs[1] = pointer_attr(VASurfaceAttribExternalBufferDescriptor, nullptr);
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    VADRMPRIME3SurfaceDescriptor prime3 = {0};
    prime3.fourcc = VA_FOURCC_NV12;
    prime3.width = 640;
    prime3.height = 360;
    prime3.flags = 1;
    attrs[0] = int_attr(VASurfaceAttribMemoryType,
                        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_3);
    attrs[1] = pointer_attr(VASurfaceAttribExternalBufferDescriptor, &prime3);
    CHECK(nv_va_surface_import_parse(&profile, VA_RT_FORMAT_YUV420, 640, 360,
                                   attrs, 2, 0, &import) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
}

static VAStatus test_surface_attributes(const nv_decode_codec_caps *caps,
                                        VASurfaceAttrib *attrs,
                                        uint32_t *count)
{
    (void)caps;
    const VASurfaceAttrib supported[] = {
        { VASurfaceAttribPixelFormat,
          VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE,
          { VAGenericValueTypeInteger, { .i = VA_FOURCC_NV12 } } },
    };
    uint32_t required = sizeof supported / sizeof *supported;
    if (attrs && *count < required) {
        *count = required;
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    if (attrs) {
        memcpy(attrs, supported, sizeof supported);
    }
    *count = required;
    return VA_STATUS_SUCCESS;
}

static const nv_va_codec_ops test_codec_ops = {
    .surface_attributes = test_surface_attributes,
};
static const nv_decoder_ops test_backend_ops = { .name = "test" };

static void set_test_profiles(nv_driver *drv, uint32_t max_width,
                              uint32_t max_height)
{
    drv->profiles.hardware.codecs[NV_DECODE_CODEC_MPEG2] =
        (nv_decode_codec_caps){
            .supported = true,
            .max_width = max_width, .max_height = max_height,
            .max_surface_width = max_width,
            .max_surface_height = max_height,
        };
    drv->profiles.frontend[NV_DECODE_CODEC_MPEG2] = &test_codec_ops;
    drv->profiles.backend[NV_DECODE_CODEC_MPEG2] = &test_backend_ops;
}

static void test_pool(rm_device *dev)
{
    nv_va_surface_pool pool = {0};
    dev->profile.decoder = 0xc2b0;
    dev->card.gpu_id = 1;
    nv_drm_device_info info = {
        .gpu_id = 1, .generic_page_kind = 6, .sector_layout = 1,
    };
    nv_driver drv = { .rm = dev };
    set_test_profiles(&drv, 640, 360);
    nv_presentation_init(&drv.presentation, dev,
                         NV_PRESENTATION_SAME_GPU, &info, false);
    CHECK(nv_va_surface_pool_init(&pool, &drv) == 0);

    VASurfaceID rejected;
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 361, nullptr, 0, 1, &rejected) ==
          VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    VASurfaceAttrib nv21 = int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_NV21);
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, &nv21, 1, 1, &rejected) ==
          VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    CHECK(pool.objects.count == 0);

    VASurfaceID ids[3] = {0};
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, nullptr, 0, 3, ids) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.objects.count == 3);
    CHECK(ids[0] != VA_INVALID_SURFACE && ids[1] != VA_INVALID_SURFACE &&
          ids[2] != VA_INVALID_SURFACE);
    CHECK(ids[0] != ids[1] && ids[1] != ids[2] && ids[0] != ids[2]);

    for (uint32_t i = 0; i < 3; ++i) {
        nv_surface *surface = nv_va_surface_pool_get(&pool, ids[i]);
        CHECK(surface != nullptr);
        CHECK(surface->width == 640 && surface->height == 360);
        CHECK(surface->fourcc == DRM_FORMAT_NV12);
        CHECK(surface->usage ==
              (NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE));
        CHECK(surface->decode == nullptr && surface->presentation == nullptr);
        surface_unref(surface);
    }

    uint64_t modifiers[] = {0xabcd, DRM_FORMAT_MOD_LINEAR};
    VADRMFormatModifierList lists[] = {
        { .num_modifiers = 2, .modifiers = modifiers },
        { .num_modifiers = 1, .modifiers = modifiers + 1 },
    };
    VASurfaceAttrib attrs[2] = {
        int_attr(VASurfaceAttribPixelFormat, VA_FOURCC_NV12),
        {
            .type = VASurfaceAttribDRMFormatModifiers,
            .value = {
                .type = VAGenericValueTypePointer,
                .value.p = lists,
            },
        },
    };
    VASurfaceID modifier_ids[2];
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, attrs, 2, 2, modifier_ids) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.objects.count == 5);
    nv_surface *modifier_surface =
        nv_va_surface_pool_get(&pool, modifier_ids[0]);
    modifiers[0] = modifiers[1] = 0xdead;
    CHECK(modifier_surface && modifier_surface->modifier_count == 2);
    CHECK(surface_allows_modifier(modifier_surface, 0xabcd));
    CHECK(surface_allows_modifier(modifier_surface, DRM_FORMAT_MOD_LINEAR));
    CHECK(!surface_allows_modifier(modifier_surface, 0xdead));
    surface_unref(modifier_surface);
    modifier_surface = nv_va_surface_pool_get(&pool, modifier_ids[1]);
    CHECK(modifier_surface && modifier_surface->modifier_count == 1);
    CHECK(!surface_allows_modifier(modifier_surface, 0xabcd));
    CHECK(surface_allows_modifier(modifier_surface, DRM_FORMAT_MOD_LINEAR));
    surface_unref(modifier_surface);
    CHECK(nv_va_surface_pool_destroy(&pool, modifier_ids, 2) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.objects.count == 3);

    VASurfaceID duplicate[2] = {ids[0], ids[0]};
    CHECK(nv_va_surface_pool_destroy(&pool, duplicate, 2) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(pool.objects.count == 3);
    VASurfaceID invalid = VA_INVALID_SURFACE;
    CHECK(nv_va_surface_pool_destroy(&pool, &invalid, 1) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(nv_va_surface_pool_destroy(&pool, nullptr, 1) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(nv_va_surface_pool_destroy(&pool, nullptr, 0) == VA_STATUS_SUCCESS);

    VASurfaceID old = ids[0];
    CHECK(nv_va_surface_pool_destroy(&pool, &ids[0], 1) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.objects.count == 2);
    CHECK(nv_va_surface_pool_get(&pool, old) == nullptr);
    CHECK(nv_va_surface_pool_destroy(&pool, &old, 1) ==
          VA_STATUS_ERROR_INVALID_SURFACE);

    VASurfaceID recreated = 0;
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, nullptr, 0, 1, &recreated) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.objects.count == 3);
    CHECK(recreated != old && recreated != VA_INVALID_SURFACE);
    CHECK(nv_va_surface_pool_get(&pool, old) == nullptr);

    VASurfaceID remaining[3] = {ids[1], ids[2], recreated};
    CHECK(nv_va_surface_pool_destroy(&pool, remaining, 3) ==
          VA_STATUS_SUCCESS);
    CHECK(pool.objects.count == 0);

    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    10000, 360, nullptr, 0, 1, &recreated) ==
          VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, nullptr, 0, 1, &recreated) ==
          VA_STATUS_SUCCESS);
    nv_va_surface_pool_fini(&pool);
}

static void test_policy_usage(rm_device *dev)
{
    nv_va_surface_pool pool = {0};
    dev->profile.decoder = 0xc2b0;
    dev->profile.reconstruction_class = 0;
    dev->card.gpu_id = 1;
    nv_drm_device_info info = { .gpu_id = 1, .generic_page_kind = 6, .sector_layout = 1 };
    nv_driver drv = { .rm = dev };
    CHECK(nv_va_surface_pool_init(&pool, &drv) == 0);
    set_test_profiles(&drv, 640, 360);
    nv_presentation_init(&drv.presentation, dev,
                         NV_PRESENTATION_SAME_GPU, &info, false);

    VASurfaceID id;
    VASurfaceAttrib hint = int_attr(VASurfaceAttribUsageHint,
                                    VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT);
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, nullptr, 0, 1, &id) ==
          VA_STATUS_SUCCESS);
    nv_surface *surface = nv_va_surface_pool_get(&pool, id);
    CHECK(surface && surface->usage ==
          (NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE));
    surface_unref(surface);
    CHECK(nv_va_surface_pool_destroy(&pool, &id, 1) == VA_STATUS_SUCCESS);

    /* Usage is a client hint. The planner decides whether the decoder can
     * write directly or needs separate presentation storage. */
    nv_presentation_init(&drv.presentation, dev,
                         NV_PRESENTATION_FOREIGN, nullptr, false);
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, &hint, 1, 1, &id) ==
          VA_STATUS_SUCCESS);
    surface = nv_va_surface_pool_get(&pool, id);
    CHECK(surface && surface->usage ==
          (NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE |
           NV_SURFACE_USAGE_EXPORT));
    surface_unref(surface);
    CHECK(nv_va_surface_pool_destroy(&pool, &id, 1) == VA_STATUS_SUCCESS);

    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, nullptr, 0, 1, &id) ==
          VA_STATUS_SUCCESS);
    surface = nv_va_surface_pool_get(&pool, id);
    CHECK(surface && surface->usage ==
          (NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE));
    surface_unref(surface);
    CHECK(nv_va_surface_pool_destroy(&pool, &id, 1) == VA_STATUS_SUCCESS);

    /* A modifier list excluding the native modifier selects linear. */
    nv_presentation_init(&drv.presentation, dev,
                         NV_PRESENTATION_SAME_GPU, &info, false);
    uint64_t modifiers[] = { DRM_FORMAT_MOD_LINEAR };
    VADRMFormatModifierList lists = {
        .num_modifiers = 1, .modifiers = modifiers,
    };
    VASurfaceAttrib attr = {
        .type = VASurfaceAttribDRMFormatModifiers,
        .value = {
            .type = VAGenericValueTypePointer,
            .value.p = &lists,
        },
    };
    CHECK(nv_va_surface_pool_create(&pool, &drv, VA_RT_FORMAT_YUV420,
                                    640, 360, &attr, 1, 1, &id) ==
          VA_STATUS_SUCCESS);
    surface = nv_va_surface_pool_get(&pool, id);
    CHECK(surface && surface->usage ==
          (NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE));
    nv_surface_alloc linear_spec;
    CHECK(nv_presentation_default(&drv.presentation, surface, &linear_spec) == 0);
    CHECK(linear_spec.placement.kind == RM_MEMORY_KIND_LOCAL);
    CHECK(linear_spec.layout.image_kind == NV_IMAGE_LINEAR);
    CHECK(linear_spec.layout.modifier == DRM_FORMAT_MOD_LINEAR);
    CHECK(linear_spec.layout.planes[0].pitch == 640);
    CHECK(linear_spec.layout.planes[0].padded_rows == 384);
    CHECK(linear_spec.layout.planes[1].offset == 640 * 384);
    CHECK(linear_spec.layout.planes[1].padded_rows == 192);
    surface_unref(surface);
    CHECK(nv_va_surface_pool_destroy(&pool, &id, 1) == VA_STATUS_SUCCESS);
    nv_va_surface_pool_fini(&pool);
}

static void test_nv12_presentation(rm_device *dev)
{
    nv_drm_device_info info = { .gpu_id = 1, .generic_page_kind = 6, .sector_layout = 1 };
    dev->card.gpu_id = info.gpu_id;
    dev->profile.decoder = 0xc2b0;
    nv_surface surface = { .dev = dev, .fourcc = DRM_FORMAT_NV12, .width = 284, .height = 160 };
    pthread_mutex_init(&surface.lock, nullptr);
    pthread_mutex_lock(&surface.lock);
    nv_presentation_policy policy;
    nv_surface_alloc spec;
    const struct {
        bool split_decoder;
        nv_presentation_mode mode;
        enum rm_memory_kind memory;
        bool tiled;
    } cases[] = {
        { true, NV_PRESENTATION_SAME_GPU, RM_MEMORY_KIND_LOCAL, true },
        { true, NV_PRESENTATION_OTHER_NVIDIA, RM_MEMORY_KIND_SYSTEM, true },
        { true, NV_PRESENTATION_FOREIGN, RM_MEMORY_KIND_SHARED, false },
        { false, NV_PRESENTATION_SAME_GPU, RM_MEMORY_KIND_LOCAL, true },
        { false, NV_PRESENTATION_OTHER_NVIDIA, RM_MEMORY_KIND_SYSTEM, true },
        { false, NV_PRESENTATION_FOREIGN, RM_MEMORY_KIND_SHARED, false },
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        dev->profile.reconstruction_class = cases[i].split_decoder ? GK104_MSPDEC : 0;
        dev->profile.presentation_class = cases[i].split_decoder ? GF100_MSPPP : 0;
        nv_presentation_mode mode = cases[i].mode;
        info.gpu_id = mode == NV_PRESENTATION_SAME_GPU ? 1 : 2;
        nv_presentation_init(&policy, dev, mode,
                             mode == NV_PRESENTATION_FOREIGN ? nullptr : &info, false);
        CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
        CHECK(spec.placement.kind == cases[i].memory && spec.placement.exportable);
        CHECK(spec.layout.width == 284 && spec.layout.height == 160);
        CHECK(spec.layout.planes[0].pitch == 320 && spec.layout.planes[1].offset == 320 * 192);
        CHECK(spec.layout.allocation_size == 131072);
        CHECK(nv_presentation_chroma(&policy, &spec.layout) ==
              (mode == NV_PRESENTATION_FOREIGN ? DRM_FORMAT_GR88 : DRM_FORMAT_RG88));
        if (cases[i].tiled) {
            CHECK(policy.default_modifier == DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 6, 1));
            CHECK(spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
            CHECK(spec.layout.gob_height == 1);
            CHECK((spec.placement.memory_flags & RM_MEMORY_BLOCK_LINEAR) ==
                  (mode == NV_PRESENTATION_SAME_GPU ? RM_MEMORY_BLOCK_LINEAR : 0));
            CHECK(spec.layout.modifier == DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 6, 1));
        } else {
            CHECK(policy.default_modifier == DRM_FORMAT_MOD_LINEAR);
            CHECK(spec.layout.image_kind == NV_IMAGE_LINEAR);
            CHECK(spec.layout.gob_height == 0);
            CHECK(spec.layout.modifier == DRM_FORMAT_MOD_LINEAR);
        }
        nv_surface_plan export_plan;
        CHECK(nv_surface_plan_export(&policy, &surface, &export_plan) == 0);
        CHECK(export_plan.presentation.layout.modifier == spec.layout.modifier);

        uint32_t major = dev->driver.major;
        dev->driver.major = 470;
        nv_presentation_init(&policy, dev, mode, &info, true);
        dev->driver.major = major;
        CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
        CHECK(spec.placement.kind == cases[i].memory);
        CHECK((spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR) == (mode == NV_PRESENTATION_SAME_GPU));
        if (mode == NV_PRESENTATION_OTHER_NVIDIA) {
            CHECK(!spec.placement.split_planes);
            CHECK(nv_presentation_chroma(&policy, &spec.layout) == DRM_FORMAT_RG88);
            uint64_t offered[] = {export_plan.presentation.layout.modifier, DRM_FORMAT_MOD_LINEAR};
            surface.modifiers = offered;
            surface.modifier_count = 1;
            CHECK(nv_surface_plan_export(&policy, &surface, &export_plan) == -ENOTSUP);
            surface.modifier_count = 2;
            CHECK(nv_surface_plan_export(&policy, &surface, &export_plan) == 0);
            CHECK(export_plan.presentation.layout.modifier == DRM_FORMAT_MOD_LINEAR);
            surface.modifiers = nullptr;
            surface.modifier_count = 0;
        }
    }

    info.gpu_id = 1;
    dev->profile.reconstruction_class = GK104_MSPDEC;
    dev->profile.presentation_class = 0;
    nv_presentation_init(&policy, dev, NV_PRESENTATION_SAME_GPU, &info, false);
    CHECK(policy.default_modifier == DRM_FORMAT_MOD_LINEAR);
    dev->profile.reconstruction_class = 0;
    dev->profile.copy_class = 0;
    nv_presentation_init(&policy, dev, NV_PRESENTATION_FOREIGN, nullptr, false);
    CHECK(policy.default_modifier == DRM_FORMAT_MOD_LINEAR);
    info.gpu_id = 2;
    nv_presentation_init(&policy, dev, NV_PRESENTATION_OTHER_NVIDIA, &info, false);
    CHECK(policy.default_modifier != DRM_FORMAT_MOD_LINEAR);
    uint64_t cross_modifiers[] = {DRM_FORMAT_MOD_LINEAR};
    surface.modifiers = cross_modifiers;
    surface.modifier_count = 1;
    surface.usage = NV_SURFACE_USAGE_EXPORT;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.placement.kind == RM_MEMORY_KIND_SYSTEM);
    CHECK(spec.layout.image_kind == NV_IMAGE_LINEAR);
    CHECK(spec.layout.modifier == DRM_FORMAT_MOD_LINEAR);
    surface.modifiers = nullptr;
    surface.modifier_count = 0;
    surface.usage = 0;
    nv_presentation_init(&policy, dev, NV_PRESENTATION_SAME_GPU, &info, false);
    CHECK(policy.default_modifier == DRM_FORMAT_MOD_LINEAR);
    info.gpu_id = 1;
    nv_presentation_init(&policy, dev, NV_PRESENTATION_SAME_GPU, &info, false);
    uint64_t tiled_modifier = policy.default_modifier;
    uint64_t modifiers[] = {0x1234, DRM_FORMAT_MOD_LINEAR, tiled_modifier};
    surface.modifiers = modifiers;
    surface.modifier_count = 3;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.modifier == tiled_modifier);
    surface.modifier_count = 2;
    surface.usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_EXPORT;
    nv_surface_plan plan;
    CHECK(nv_surface_plan_export(&policy, &surface, &plan) == 0);
    CHECK(plan.presentation.layout.modifier == DRM_FORMAT_MOD_LINEAR);
    CHECK(plan.presentation_action == NV_STORAGE_ALLOCATE);
    surface.usage = NV_SURFACE_USAGE_EXPORT;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.image_kind == NV_IMAGE_LINEAR);
    surface.modifier_count = 1;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == -ENOTSUP);
    surface.modifier_count = 0;
    surface.fourcc = DRM_FORMAT_P010;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.fourcc == DRM_FORMAT_P010 && spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(spec.layout.modifier == tiled_modifier);
    CHECK(spec.layout.planes[0].pitch == 576 && spec.layout.planes[0].padded_rows == 192);
    CHECK(spec.layout.planes[1].offset == 576 * 192);
    CHECK(!surface.presentation);
    surface.modifier_count = 1;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == -ENOTSUP);
    uint64_t linear_only = DRM_FORMAT_MOD_LINEAR;
    surface.modifiers = &linear_only;
    surface.usage = NV_SURFACE_USAGE_EXPORT;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.fourcc == DRM_FORMAT_P010 && spec.layout.image_kind == NV_IMAGE_LINEAR);
    CHECK(spec.layout.modifier == DRM_FORMAT_MOD_LINEAR);
    surface.modifiers = modifiers;
    surface.modifier_count = 0;

    /* 4:2:2 surfaces retain full chroma height in the tiled layout. */
    surface.fourcc = DRM_FORMAT_P212;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.fourcc == DRM_FORMAT_P212 && spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(spec.layout.modifier == tiled_modifier);
    CHECK(spec.layout.planes[0].pitch == 576 && spec.layout.planes[0].padded_rows == 192);
    CHECK(spec.layout.planes[1].pitch == 576 && spec.layout.planes[1].padded_rows == 192);
    CHECK(spec.layout.planes[1].offset == 576 * 192);
    CHECK(nv_presentation_chroma(&policy, &spec.layout) == DRM_FORMAT_RG1616);
    surface.fourcc = DRM_FORMAT_NV16;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.fourcc == DRM_FORMAT_NV16 && spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(spec.layout.planes[0].pitch == 320 && spec.layout.planes[0].padded_rows == 192);
    CHECK(spec.layout.planes[1].pitch == 320 && spec.layout.planes[1].padded_rows == 192);
    CHECK(spec.layout.planes[1].offset == 320 * 192);
    CHECK(nv_presentation_chroma(&policy, &spec.layout) == DRM_FORMAT_RG88);

    /* Planar 4:4:4 surfaces use generic linear presentation storage. */
    surface.fourcc = DRM_FORMAT_S416;
    surface.width = 640;
    surface.height = 360;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.placement.kind == RM_MEMORY_KIND_LOCAL && spec.placement.exportable);
    CHECK(spec.layout.fourcc == DRM_FORMAT_S416 && spec.layout.plane_count == 3);
    CHECK(spec.layout.image_kind == NV_IMAGE_LINEAR && spec.layout.modifier == DRM_FORMAT_MOD_LINEAR);
    CHECK(spec.layout.planes[0].pitch == 1280 && spec.layout.planes[0].padded_rows == 360);
    CHECK(spec.layout.planes[1].pitch == 1280 && spec.layout.planes[1].offset == 1280 * 360);
    CHECK(spec.layout.planes[2].offset == 2 * 1280 * 360);
    surface.fourcc = DRM_FORMAT_YUV444;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.fourcc == DRM_FORMAT_YUV444 && spec.layout.plane_count == 3);
    CHECK(spec.layout.image_kind == NV_IMAGE_LINEAR);
    CHECK(spec.layout.planes[0].pitch == 768 && spec.layout.planes[0].padded_rows == 360);
    CHECK(spec.layout.planes[1].offset == 768 * 360);

    /* Semiplanar 4:4:4 shares the native block-linear presentation path. */
    surface.fourcc = DRM_FORMAT_NV24;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.fourcc == DRM_FORMAT_NV24 && spec.layout.plane_count == 2);
    CHECK(spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR && spec.layout.gob_height == 1);
    CHECK(spec.layout.modifier == tiled_modifier);
    CHECK(spec.layout.planes[0].pitch == 640 && spec.layout.planes[0].padded_rows == 384);
    CHECK(spec.layout.planes[1].pitch == 1280 && spec.layout.planes[1].padded_rows == 384);
    CHECK(spec.layout.planes[1].offset == 640 * 384);
    CHECK(nv_presentation_chroma(&policy, &spec.layout) == DRM_FORMAT_RG88);
    surface.fourcc = DRM_FORMAT_P410;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.fourcc == DRM_FORMAT_P410 && spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(spec.layout.planes[0].pitch == 1280 && spec.layout.planes[0].padded_rows == 384);
    CHECK(spec.layout.planes[1].pitch == 2560 && spec.layout.planes[1].padded_rows == 384);
    CHECK(spec.layout.planes[1].offset == 1280 * 384);
    CHECK(nv_presentation_chroma(&policy, &spec.layout) == DRM_FORMAT_RG1616);
    surface.fourcc = DRM_FORMAT_P412;
    CHECK(nv_presentation_default(&policy, &surface, &spec) == 0);
    CHECK(spec.layout.fourcc == DRM_FORMAT_P412 && spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(spec.layout.planes[0].pitch == 1280 && spec.layout.planes[1].pitch == 2560);
    CHECK(nv_presentation_chroma(&policy, &spec.layout) == DRM_FORMAT_RG1616);
    pthread_mutex_unlock(&surface.lock);
    pthread_mutex_destroy(&surface.lock);
}

int32_t main(void)
{
    rm_device dev = {0};
    init_device(&dev);
    test_desc_parse(&dev.profile);
    test_import_desc(&dev);
    test_pool(&dev);
    test_policy_usage(&dev);
    test_nv12_presentation(&dev);
    pthread_mutex_destroy(&dev.rm_lock);

    if (failures) {
        fprintf(stderr, "va_surfaces: %d failure(s)\n", failures);
        return 1;
    }
    printf("va_surfaces: PASS\n");
    return 0;
}
