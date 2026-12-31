#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <class/cl003e.h>
#include <class/cl0040.h>
#include <class/cl0071.h>
#include <class/cl2080.h>
#include <class/cla06f.h>
#include <class/clca6f.h>
#include <class/clc06f.h>
#include <class/clc1b0.h>
#include <class/clc2b0.h>
#include <class/clc36f.h>
#include <class/clc3b0.h>
#include <class/clc46f.h>
#include <class/clc4b0.h>
#include <class/clc361.h>
#include <class/clc56f.h>
#include <class/clc661.h>
#include <class/clc7b0.h>
#include <class/clc86f.h>
#include <class/clb8b0.h>
#include <class/clcfb0.h>
#include <class/cl50a0.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clc3b5.h>
#include <classes/dma-copy/clc5b5.h>
#include <classes/dma-copy/clc6b5.h>
#include <classes/dma-copy/clc7b5.h>
#include <classes/dma-copy/clc8b5.h>
#include <classes/dma-copy/clc9b5.h>
#include <classes/dma-copy/clcab5.h>
#include <classes/host/clc46f.h>
#include <classes/video/clc9b0.h>
#include <ctrl/ctrl906f.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>
#include <ctrl/ctrlc36f.h>
#include <ctrl/ctrl2080/ctrl2080fb.h>

#include <drm_fourcc.h>

#include "drm/fourcc.h"
#include "drm/layout.h"
#include "nvdec/nvdec.h"
#include "nvdec/mspdec.h"
#include "nvdec/copy.h"
#include "rm/backend.h"
#include "rm/channel.h"
#include "rm/device.h"
#include "rm/memory.h"
#include "rm/profile.h"
#include "video/presentation.h"
#include "rm/semaphore.h"
#include "video/hevc.h"
#include "video/job.h"
#include "va/context.h"
#include "video/surface.h"
#include "video/submit.h"
#include "rm/transport.h"
#include "rm/video_classes.h"

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

#define CHECK_RC(expr) do { \
    int32_t check_rc_ = (expr); \
    if (check_rc_) { \
        fprintf(stderr, "FAIL %s:%d: %s -> %d\n", __FILE__, __LINE__, #expr, check_rc_); \
        return 1; \
    } \
} while (0)

typedef struct fake_abi_state {
    uint32_t handle;
    uint32_t next_va;
    uint32_t alloc_count;
    uint32_t fail_allocation;
    uint32_t free_count;
    uint32_t control_count;
    uint32_t map_cpu_count;
    enum rm_memory_kind last_map_cpu_kind;
    bool have_map_cpu_kind;
    uint32_t map_dma_count;
    uint32_t fail_map_cpu;
    uint32_t fail_map_dma;
    uint32_t unmap_dma_count;
    uint32_t invalidate_count;
    uint32_t seen_classes[64];
    uint32_t seen_count;
    NV_OS_DESC_MEMORY_ALLOCATION_PARAMS last_descriptor;
    NV_MEMORY_ALLOCATION_PARAMS last_local_params;
    bool have_local_params;
    NV_MEMORY_ALLOCATION_PARAMS last_system_params;
    bool have_system_params;
    uint64_t last_range_offset;
    uint32_t last_map_dma_flags;
    NvHandle last_dma_handle;
    NvHandle last_mem_handle;
    uint32_t stop_count;
    int32_t stop_result;
    bool have_stop;
    NVA06F_CTRL_STOP_CHANNEL_PARAMS last_stop;
    uint32_t channel_flags;
    bool have_channel_flags;
    int32_t fb_query_result;
    bool fb_zero_fb;
    uint32_t fb_ram_location;
    uint32_t fb_coherence;
} fake_abi_state;

static fake_abi_state fake;

static void fake_reset(void)
{
    fake = (fake_abi_state){0};
    fake.next_va = 0x10000000;
}

static bool fake_saw_class(uint32_t cls)
{
    for (uint32_t i = 0; i < fake.seen_count && i < 64; ++i) {
        if (fake.seen_classes[i] == cls) {
            return true;
        }
    }
    return false;
}

static int32_t fake_alloc(rm_device *dev, NvHandle parent, NvHandle *handle,
                      uint32_t cls, void *params, uint32_t size)
{
    if (!handle) {
        return -EINVAL;
    }
    if (fake.alloc_count + 1 == fake.fail_allocation) {
        return -ENOMEM;
    }
    if (cls == NV01_MEMORY_SYSTEM_OS_DESCRIPTOR) {
        if (parent != dev->device || *handle || !params ||
            size != sizeof fake.last_descriptor) {
            return -EINVAL;
        }
        memcpy(&fake.last_descriptor, params, sizeof fake.last_descriptor);
    } else if (cls == NV01_MEMORY_LOCAL_USER && params) {
        memcpy(&fake.last_local_params, params,
               sizeof fake.last_local_params);
        fake.have_local_params = true;
    } else if (cls == NV01_MEMORY_SYSTEM && params) {
        memcpy(&fake.last_system_params, params,
               sizeof fake.last_system_params);
        fake.have_system_params = true;
    } else if (params && cls == dev->profile.fifo) {
        memcpy(&fake.channel_flags, (const char *)params + 20,
               sizeof fake.channel_flags);
        fake.have_channel_flags = true;
    }
    if (fake.seen_count < 64) {
        fake.seen_classes[fake.seen_count++] = cls;
    }
    *handle = ++fake.handle;
    ++fake.alloc_count;
    return 0;
}

static int32_t fake_free(rm_device *dev, NvHandle parent, NvHandle object)
{
    (void)dev;
    (void)parent;
    (void)object;
    ++fake.free_count;
    return 0;
}

static int32_t fake_control(rm_device *dev, NvHandle object, uint32_t cmd,
                        void *params, size_t size)
{
    (void)dev;
    (void)object;
    (void)size;
    ++fake.control_count;
    if (cmd == NV906F_CTRL_GET_CLASS_ENGINEID &&
        size >= sizeof(NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS)) {
        NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS *id = params;
        id->classID = 0xabc;
        id->engineID = 0xdef;
        id->classEngineID = 0x1234;
    } else if (cmd == NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN &&
               size >= sizeof(NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS)) {
        NVC36F_CTRL_CMD_GPFIFO_GET_WORK_SUBMIT_TOKEN_PARAMS *token = params;
        token->workSubmitToken = 0x55;
    } else if (cmd == NVA06F_CTRL_CMD_STOP_CHANNEL &&
               size == sizeof fake.last_stop && params) {
        memcpy(&fake.last_stop, params, sizeof fake.last_stop);
        fake.have_stop = true;
        ++fake.stop_count;
        return fake.stop_result;
    } else if (cmd == NV2080_CTRL_CMD_FB_GET_INFO_V2 &&
               size == sizeof(NV2080_CTRL_FB_GET_INFO_V2_PARAMS) && params) {
        if (fake.fb_query_result) {
            return fake.fb_query_result;
        }
        NV2080_CTRL_FB_GET_INFO_V2_PARAMS *fb = params;
        for (uint32_t i = 0; i < fb->fbInfoListSize; ++i) {
            switch (fb->fbInfoList[i].index) {
                case NV2080_CTRL_FB_INFO_INDEX_RAM_LOCATION:
                    fb->fbInfoList[i].data = fake.fb_ram_location;
                    break;
                case NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB:
                    fb->fbInfoList[i].data = fake.fb_zero_fb ? 1 : 0;
                    break;
                case NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO:
                    fb->fbInfoList[i].data = fake.fb_coherence;
                    break;
                default:
                    break;
            }
        }
    }
    return 0;
}

static int32_t fake_map_cpu(rm_device *dev, enum rm_memory_kind kind,
                        NvHandle memory, uint64_t length,
                        rm_cpu_mapping *out)
{
    (void)dev;
    (void)kind;
    (void)memory;
    if (!out || !length) {
        return -EINVAL;
    }
    fake.last_map_cpu_kind = kind;
    fake.have_map_cpu_kind = true;
    if (fake.fail_map_cpu && fake.map_cpu_count + 1 == fake.fail_map_cpu) {
        return -ENOMEM;
    }
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t maplen = ((size_t)length + page - 1) / page * page;
    void *base = mmap(nullptr, maplen, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        return -errno;
    }
    *out = (rm_cpu_mapping){
        .ptr = base,
        .base = base,
        .maplen = maplen,
    };
    ++fake.map_cpu_count;
    return 0;
}

static int32_t fake_map_dma(rm_device *dev, NvHandle device, NvHandle dma,
                        NvHandle memory, uint64_t offset, uint64_t length,
                        uint32_t flags, uint64_t *va_out)
{
    (void)dev;
    (void)device;
    (void)offset;
    if (!va_out || !length) {
        return -EINVAL;
    }
    if (fake.fail_map_dma && fake.map_dma_count + 1 == fake.fail_map_dma) {
        return -ENOMEM;
    }
    uint64_t va = (fake.next_va + 0xfffULL) & ~0xfffULL;
    fake.next_va = (uint32_t)(va + ((length + 0xfffULL) & ~0xfffULL));
    fake.last_range_offset = *va_out;
    fake.last_map_dma_flags = flags;
    fake.last_dma_handle = dma;
    fake.last_mem_handle = memory;
    ++fake.map_dma_count;
    *va_out = va;
    return 0;
}

static int32_t fake_unmap_dma(rm_device *dev, NvHandle device, NvHandle dma,
                          NvHandle memory, uint32_t flags, uint64_t dma_offset,
                          uint64_t length)
{
    (void)dev;
    (void)device;
    (void)dma;
    (void)memory;
    (void)flags;
    (void)dma_offset;
    (void)length;
    ++fake.unmap_dma_count;
    return 0;
}

static int32_t fake_invalidate_tlb(rm_device *dev, NvHandle vaspace, bool all)
{
    (void)dev;
    (void)vaspace;
    (void)all;
    ++fake.invalidate_count;
    return 0;
}

static const rm_abi_ops fake_abi = {
    .name = "fake",
    .alloc = fake_alloc,
    .control = fake_control,
    .free = fake_free,
    .map_cpu = fake_map_cpu,
    .map_dma = fake_map_dma,
    .unmap_dma = fake_unmap_dma,
    .invalidate_tlb = fake_invalidate_tlb,
};

static void add_class(rm_capabilities *caps, uint32_t cls)
{
    caps->classes[caps->class_count++] = cls;
}

static void add_engine(rm_capabilities *caps, uint32_t engine, uint32_t cls)
{
    caps->engines[caps->engine_count++] = (rm_engine_caps){ .type = engine, .class_count = 1, .classes = { cls } };
}

static void ampere_caps(rm_capabilities *caps)
{
    *caps = (rm_capabilities){0};
    caps->architecture = 0x170;
    add_class(caps, AMPERE_CHANNEL_GPFIFO_A);
    add_class(caps, VOLTA_USERMODE_A);
    add_class(caps, NVC9B0_VIDEO_DECODER);
    add_engine(caps, NV2080_ENGINE_TYPE_NVDEC0, NVC9B0_VIDEO_DECODER);
}

static void blackwell_caps(rm_capabilities *caps)
{
    *caps = (rm_capabilities){0};
    caps->architecture = 0x190;
    add_class(caps, BLACKWELL_CHANNEL_GPFIFO_B);
    add_class(caps, HOPPER_USERMODE_A);
    add_class(caps, NVCFB0_VIDEO_DECODER);
    add_class(caps, BLACKWELL_DMA_COPY_B);
    add_engine(caps, NV2080_ENGINE_TYPE_NVDEC0, NVCFB0_VIDEO_DECODER);
    add_engine(caps, NV2080_ENGINE_TYPE_COPY0, BLACKWELL_DMA_COPY_B);
}

static void hopper_caps(rm_capabilities *caps)
{
    *caps = (rm_capabilities){0};
    caps->architecture = 0x180;
    add_class(caps, HOPPER_CHANNEL_GPFIFO_A);
    add_class(caps, HOPPER_USERMODE_A);
    add_class(caps, NVB8B0_VIDEO_DECODER);
    add_engine(caps, NV2080_ENGINE_TYPE_NVDEC0, NVB8B0_VIDEO_DECODER);
}

static void turing_caps(rm_capabilities *caps)
{
    *caps = (rm_capabilities){0};
    caps->architecture = 0x160;
    add_class(caps, TURING_CHANNEL_GPFIFO_A);
    add_class(caps, VOLTA_USERMODE_A);
    add_class(caps, NVC4B0_VIDEO_DECODER);
    add_engine(caps, NV2080_ENGINE_TYPE_NVDEC0, NVC4B0_VIDEO_DECODER);
}

static void volta_caps(rm_capabilities *caps)
{
    *caps = (rm_capabilities){0};
    caps->architecture = 0x140;
    add_class(caps, VOLTA_CHANNEL_GPFIFO_A);
    add_class(caps, VOLTA_USERMODE_A);
    add_class(caps, NVC3B0_VIDEO_DECODER);
    add_engine(caps, NV2080_ENGINE_TYPE_NVDEC0, NVC3B0_VIDEO_DECODER);
}

static void pascal_c1b0_caps(rm_capabilities *caps)
{
    *caps = (rm_capabilities){0};
    caps->architecture = 0x130;
    add_class(caps, PASCAL_CHANNEL_GPFIFO_A);
    add_class(caps, NVC1B0_VIDEO_DECODER);
    add_engine(caps, NV2080_ENGINE_TYPE_NVDEC0, NVC1B0_VIDEO_DECODER);
}

static void pascal_caps(rm_capabilities *caps)
{
    *caps = (rm_capabilities){0};
    caps->architecture = 0x130;
    add_class(caps, PASCAL_CHANNEL_GPFIFO_A);
    add_class(caps, NVC2B0_VIDEO_DECODER);
    add_class(caps, PASCAL_DMA_COPY_B);
    add_engine(caps, NV2080_ENGINE_TYPE_NVDEC0, NVC2B0_VIDEO_DECODER);
    add_engine(caps, NV2080_ENGINE_TYPE_COPY0, PASCAL_DMA_COPY_B);
}

static void kepler_caps(rm_capabilities *caps)
{
    *caps = (rm_capabilities){0};
    caps->architecture = 0xe0;
    caps->implementation = 4;
    add_class(caps, KEPLER_CHANNEL_GPFIFO_A);
    add_class(caps, GK104_MSVLD);
    add_class(caps, GK104_MSPDEC);
    add_class(caps, KEPLER_DMA_COPY_A);
    add_engine(caps, NV2080_ENGINE_TYPE_BSP, GK104_MSVLD);
    add_engine(caps, NV2080_ENGINE_TYPE_VP, GK104_MSPDEC);
    /* GK104 reports COPY1/COPY2, not COPY0. */
    add_engine(caps, NV2080_ENGINE_TYPE_COPY1, KEPLER_DMA_COPY_A);
    add_engine(caps, NV2080_ENGINE_TYPE_COPY2, KEPLER_DMA_COPY_A);
}

static int32_t select_profile(const rm_capabilities *gpu, rm_profile *profile)
{
    int32_t rc = rm_profile_select(gpu, profile);
    if (rc)
        return rc;
    nv_decode_caps caps;
    rc = rm_decode_caps_resolve(profile->decoder, nullptr, 0, &caps);
    if (!rc)
        profile->surface_formats = nv_presentation_formats(profile, &caps, false);
    return rc;
}

static void fake_device_init(rm_device *dev, const rm_profile *profile)
{
    *dev = (rm_device){0};
    dev->ctl_fd = -1;
    dev->gpu_fd = -1;
    pthread_mutex_init(&dev->rm_lock, nullptr);
    dev->driver.major = 610;
    dev->client = 0x100;
    dev->device = 0x200;
    dev->subdevice = 0x300;
    dev->backend.abi = &fake_abi;
    if (profile) {
        dev->profile = *profile;
    }
}

static nv_layout_params simple_layout_params(void)
{
    return (nv_layout_params){
        .pitch_alignment = 256,
        .row_alignment = 1,
        .plane_alignment = 256,
        .allocation_alignment = 256,
    };
}

static int32_t test_layout(void)
{
    const nv_format *nv12 = nv_format_find(DRM_FORMAT_NV12);
    CHECK(nv12 && nv12->plane_count == 2 && nv12->bit_depth == 8);
    const nv_format *p010 = nv_format_find(DRM_FORMAT_P010);
    CHECK(p010 && p010->plane_count == 2 && p010->bit_depth == 10 &&
          p010->container_bits == 16);
    const nv_format *p212 = nv_format_find(DRM_FORMAT_P212);
    CHECK(p212 && p212->plane_count == 2 && p212->bit_depth == 12 &&
          p212->container_bits == 16 && p212->planes[1].x_divisor == 2 &&
          p212->planes[1].y_divisor == 1);
    const nv_format *nv24 = nv_format_find(DRM_FORMAT_NV24);
    CHECK(nv24 && nv24->plane_count == 2 && nv24->bit_depth == 8 &&
          nv24->planes[1].channels == 2 && nv24->planes[1].x_divisor == 1 &&
          nv24->planes[1].y_divisor == 1);
    const nv_format *p410 = nv_format_find(DRM_FORMAT_P410);
    const nv_format *p412 = nv_format_find(DRM_FORMAT_P412);
    CHECK(p410 && p410->plane_count == 2 && p410->bit_depth == 10 && p410->container_bits == 16);
    CHECK(p412 && p412->plane_count == 2 && p412->bit_depth == 12 && p412->container_bits == 16);
    CHECK(nv_fourcc_for_444_decode_depth(8) == DRM_FORMAT_NV24);
    CHECK(nv_fourcc_for_444_decode_depth(10) == DRM_FORMAT_P410);
    CHECK(nv_fourcc_for_444_decode_depth(12) == DRM_FORMAT_P412);
    CHECK(nv_fourcc_for_444_surface_depth(8) == DRM_FORMAT_YUV444);
    CHECK(nv_fourcc_for_444_surface_depth(10) == DRM_FORMAT_S416);
    CHECK(nv_fourcc_for_444_surface_depth(12) == DRM_FORMAT_S416);
    CHECK(nv_format_is_444_semiplanar(DRM_FORMAT_NV24) && nv_format_is_444_planar(DRM_FORMAT_YUV444));
    CHECK(nv_format_find(0xdeadbeef) == nullptr);
    size_t format_count = 0;
    CHECK(nv_format_table(&format_count) != nullptr && format_count >= 10);

    nv_layout_params params = simple_layout_params();
    nv_layout layout = {0};
    CHECK_RC(nv_layout_build(&params, 640, 360, DRM_FORMAT_NV12, &layout));
    CHECK(layout.object_count == 1 && layout.plane_count == 2);
    CHECK(layout.planes[0].pitch == 768 && layout.planes[0].padded_rows == 360);
    CHECK(layout.planes[0].offset == 0);
    CHECK(layout.planes[1].pitch == 768 && layout.planes[1].padded_rows == 180);
    CHECK(layout.planes[1].offset == 768u * 360u);
    CHECK(layout.image_size == 768u * 360u + 768u * 180u);
    CHECK(layout.allocation_size == layout.image_size);

    CHECK(nv_layout_build(&params, 640, 360, 0xdeadbeefu, &layout) ==
          -ENOTSUP);
    CHECK(nv_layout_build(&params, 0, 360, DRM_FORMAT_NV12, &layout) ==
          -EINVAL);

    params.pitch_alignment = 64;
    params.row_alignment = 16;
    params.plane_alignment = 0x4000;
    CHECK_RC(nv_layout_build(&params, 640, 360, DRM_FORMAT_NV12, &layout));
    CHECK(layout.planes[0].pitch == 640);
    CHECK(layout.planes[0].padded_rows == 368);
    CHECK(layout.planes[1].pitch == 640);
    CHECK(layout.planes[1].padded_rows == 192);
    CHECK(layout.planes[1].offset == 0x3c000);
    CHECK(layout.image_size == 0x5a000);
    CHECK(nv_layout_valid(&layout));
    const nv_layout_params tiled = {
        .pitch_alignment = 64,
        .row_alignment = 32,
        .plane_alignment = 256,
        .allocation_alignment = 65536,
    };
    CHECK_RC(nv_layout_build(&tiled, 640, 384, DRM_FORMAT_P212, &layout));
    CHECK(layout.planes[0].pitch == 1280 && layout.planes[0].padded_rows == 384);
    CHECK(layout.planes[1].pitch == 1280 && layout.planes[1].padded_rows == 384);
    CHECK(layout.planes[1].offset == 0x78000 && layout.image_size == 0xf0000);
    CHECK(layout.allocation_size == 0xf0000);
    CHECK_RC(nv_layout_build(&tiled, 640, 384, DRM_FORMAT_NV24, &layout));
    CHECK(layout.planes[0].pitch == 640 && layout.planes[0].padded_rows == 384);
    CHECK(layout.planes[1].pitch == 1280 && layout.planes[1].padded_rows == 384);
    CHECK(layout.planes[1].offset == 245760 && layout.image_size == 737280);
    CHECK_RC(nv_layout_build(&tiled, 640, 384, DRM_FORMAT_P410, &layout));
    CHECK(layout.planes[0].pitch == 1280 && layout.planes[1].pitch == 2560);
    CHECK(layout.planes[1].offset == 491520 && layout.image_size == 1474560);
    nv_layout invalid = layout;
    invalid.image_size = invalid.allocation_size + 1;
    CHECK(!nv_layout_valid(&invalid));
    invalid = layout;
    invalid.plane_count = 0;
    CHECK(!nv_layout_valid(&invalid));
    invalid = layout;
    invalid.gob_height = 6;
    CHECK(!nv_layout_valid(&invalid));
    return 0;
}

static int32_t test_profile_and_backend(void)
{
    rm_capabilities caps = {0};
    rm_profile profile = {0};

    const nvdec_features *features = nvdec_features_for_class(NVCFB0_VIDEO_DECODER);
    CHECK(features->extended_setup && features->wide_addresses && features->scratch_4dc);
    CHECK(features->always_set_display && features->intra_top);
    CHECK(nvdec_output_layout(features, 8) == 9 && nvdec_output_layout(features, 10) == 2);
    features = nvdec_features_for_class(NVC7B0_VIDEO_DECODER);
    CHECK(features->intra_top && !features->extended_setup && !features->wide_addresses);
    CHECK(!features->scratch_4dc && !features->always_set_display);
    CHECK(nvdec_output_layout(features, 8) == 0 && nvdec_output_layout(features, 12) == 0);
    CHECK(nvdec_features_for_class(NVB8B0_VIDEO_DECODER)->intra_top);
    CHECK(!nvdec_features_for_class(NVC4B0_VIDEO_DECODER)->intra_top);

    blackwell_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == BLACKWELL_CHANNEL_GPFIFO_B);
    CHECK(profile.decoder == NVCFB0_VIDEO_DECODER);
    CHECK(profile.copy_class == BLACKWELL_DMA_COPY_B);
    CHECK(profile.copy_engine == NV2080_ENGINE_TYPE_COPY0);
    CHECK(profile.usermode == HOPPER_USERMODE_A);
    CHECK(profile.virtual_ranges);
    CHECK(!rm_profile_supports_fourcc(&profile, DRM_FORMAT_NV21));
    CHECK(!rm_profile_supports_fourcc(&profile, DRM_FORMAT_NV61));
    CHECK(!rm_profile_supports_fourcc(&profile, DRM_FORMAT_YUV420));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P212));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_S416));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_NV24));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P410));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P412));
    CHECK(profile.max_surface_width == 8192);

    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == AMPERE_CHANNEL_GPFIFO_A);
    CHECK(profile.decoder == NVC9B0_VIDEO_DECODER);
    CHECK(profile.copy_class == 0);
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_NV24));
    CHECK(!rm_profile_supports_fourcc(&profile, DRM_FORMAT_YUV444));
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == AMPERE_CHANNEL_GPFIFO_A);

    hopper_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == HOPPER_CHANNEL_GPFIFO_A);
    CHECK(profile.decoder == NVB8B0_VIDEO_DECODER);
    CHECK(profile.fifo == HOPPER_CHANNEL_GPFIFO_A);

    turing_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == TURING_CHANNEL_GPFIFO_A);
    CHECK(profile.decoder == NVC4B0_VIDEO_DECODER);
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P010));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P012));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_NV24));
    CHECK(!rm_profile_supports_fourcc(&profile, DRM_FORMAT_NV16));

    volta_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == VOLTA_CHANNEL_GPFIFO_A);
    CHECK(profile.decoder == NVC3B0_VIDEO_DECODER);
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P010));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P012));
    CHECK(!rm_profile_supports_fourcc(&profile, DRM_FORMAT_NV24));

    pascal_c1b0_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == PASCAL_CHANNEL_GPFIFO_A);
    CHECK(profile.decoder == NVC1B0_VIDEO_DECODER);

    caps = (rm_capabilities){0};
    caps.architecture = 0x170;
    add_class(&caps, AMPERE_CHANNEL_GPFIFO_A);
    add_class(&caps, VOLTA_USERMODE_A);
    add_class(&caps, NVC7B0_VIDEO_DECODER);
    add_engine(&caps, NV2080_ENGINE_TYPE_NVDEC0, NVC7B0_VIDEO_DECODER);
    CHECK_RC(select_profile(&caps, &profile));
    add_engine(&caps, NV2080_ENGINE_TYPE_COPY0, AMPERE_DMA_COPY_B);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.copy_class == AMPERE_DMA_COPY_B && profile.copy_engine == NV2080_ENGINE_TYPE_COPY0);
    CHECK(profile.decoder == NVC7B0_VIDEO_DECODER);

    pascal_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == PASCAL_CHANNEL_GPFIFO_A);
    CHECK(profile.decoder == NVC2B0_VIDEO_DECODER);
    CHECK(profile.copy_class == PASCAL_DMA_COPY_B);
    CHECK(profile.copy_engine == NV2080_ENGINE_TYPE_COPY0);
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_NV12));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P010));
    CHECK(rm_profile_supports_fourcc(&profile, DRM_FORMAT_P012));
    CHECK_RC(select_profile(&caps, &profile));

    CHECK(nv_copy_class_supported(KEPLER_DMA_COPY_A));
    kepler_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == KEPLER_CHANNEL_GPFIFO_A);
    CHECK(profile.decoder == GK104_MSVLD);
    CHECK(profile.reconstruction_class == GK104_MSPDEC);
    CHECK(profile.reconstruction_engine == NV2080_ENGINE_TYPE_VP);
    CHECK(profile.copy_class == KEPLER_DMA_COPY_A);
    CHECK(profile.copy_engine == NV2080_ENGINE_TYPE_COPY1);
    CHECK(!profile.virtual_ranges);
    CHECK(profile.max_surface_width == 4096);
    /* The copy class is optional for the Kepler decode profile. */
    caps.engine_count = 2;
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.copy_class == 0 && profile.copy_engine == 0);
    caps.implementation = 3;
    CHECK_RC(select_profile(&caps, &profile));
    caps.engines[1].classes[0] = GK104_MSVLD;
    CHECK(rm_profile_select(&caps, &profile) == -ENOTSUP);

    /* A global class or a class on the wrong engine cannot satisfy a match. */
    ampere_caps(&caps);
    caps.architecture = 0xffff;
    caps.engines[0].type = NV2080_ENGINE_TYPE_NVDEC2;
    add_engine(&caps, NV2080_ENGINE_TYPE_COPY0, NVCFB0_VIDEO_DECODER);
    add_engine(&caps, NV2080_ENGINE_TYPE_COPY7, PASCAL_DMA_COPY_B);
    add_engine(&caps, NV2080_ENGINE_TYPE_COPY4, PASCAL_DMA_COPY_B);
    caps.engines[3].classes[1] = BLACKWELL_DMA_COPY_B;
    caps.engines[3].class_count = 2;
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.architecture == 0xffff);
    CHECK(profile.engine == NV2080_ENGINE_TYPE_NVDEC2 && profile.decoder == NVC9B0_VIDEO_DECODER);
    CHECK(profile.copy_engine == NV2080_ENGINE_TYPE_COPY4 && profile.copy_class == BLACKWELL_DMA_COPY_B);
    caps.engines[3].class_count = 1;
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.copy_engine == NV2080_ENGINE_TYPE_COPY4 && profile.copy_class == PASCAL_DMA_COPY_B);
    /* FIFO preference is independent of the video class and requires USERMODE. */
    add_class(&caps, BLACKWELL_CHANNEL_GPFIFO_B);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == AMPERE_CHANNEL_GPFIFO_A);
    add_class(&caps, HOPPER_USERMODE_A);
    CHECK_RC(select_profile(&caps, &profile));
    CHECK(profile.fifo == BLACKWELL_CHANNEL_GPFIFO_B && profile.decoder == NVC9B0_VIDEO_DECODER);
    caps.engines[0].classes[0] = PASCAL_DMA_COPY_B;
    CHECK(rm_profile_select(&caps, &profile) == -ENOTSUP);

    ampere_caps(&caps);
    caps.engine_count = 0;
    CHECK(rm_profile_select(&caps, &profile) == -ENOTSUP);

    const rm_abi_ops *abi470 = rm_abi_select(470);
    const rm_abi_ops *abi580 = rm_abi_select(595);
    const rm_abi_ops *abi610 = rm_abi_select(620);
    CHECK(abi470 && abi580 && abi610);
    CHECK(rm_abi_select(555) == nullptr);
    CHECK(rm_abi_select(580) == abi580 && rm_abi_select(590) == abi580);
    CHECK(rm_abi_select(610) == abi610 && rm_abi_select(615) == abi610);

    const rm_channel_ops *ops;
    ops = rm_channel_ops_select(KEPLER_CHANNEL_GPFIFO_A);
    CHECK(ops && !ops->doorbell && !ops->use_virtual_range &&
          ops->host_semaphore == NV_SEM_METHOD_C06F &&
          ops->decoder_watchdog == 0x13ffffff &&
          ops->reconstruction_watchdog == 0x0effffff);
    ops = rm_channel_ops_select(PASCAL_CHANNEL_GPFIFO_A);
    CHECK(ops && !ops->doorbell && ops->use_virtual_range &&
          ops->host_semaphore == NV_SEM_METHOD_C06F &&
          ops->virtual_range_bytes == 0x1500 &&
          ops->virtual_range_alignment == 0x2000);
    ops = rm_channel_ops_select(VOLTA_CHANNEL_GPFIFO_A);
    CHECK(ops && ops->doorbell && ops->use_virtual_range &&
          ops->host_semaphore == NV_SEM_METHOD_CA6F);
    ops = rm_channel_ops_select(TURING_CHANNEL_GPFIFO_A);
    CHECK(ops && ops->doorbell && ops->use_virtual_range &&
          ops->host_semaphore == NV_SEM_METHOD_CA6F);
    ops = rm_channel_ops_select(AMPERE_CHANNEL_GPFIFO_A);
    CHECK(ops && ops->doorbell && ops->use_virtual_range &&
          ops->host_semaphore == NV_SEM_METHOD_CA6F);
    ops = rm_channel_ops_select(HOPPER_CHANNEL_GPFIFO_A);
    CHECK(ops && ops->doorbell && ops->use_virtual_range &&
          ops->host_semaphore == NV_SEM_METHOD_CA6F);
    ops = rm_channel_ops_select(BLACKWELL_CHANNEL_GPFIFO_B);
    CHECK(ops && ops->doorbell && ops->use_virtual_range &&
          ops->host_semaphore == NV_SEM_METHOD_CA6F);
    CHECK(rm_channel_ops_select(0) == nullptr);

    blackwell_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_backend backend = {0};
    CHECK_RC(rm_backend_select(610, &profile, &backend));
    CHECK(backend.abi == abi610 && backend.channel != nullptr);
    CHECK(rm_backend_select(555, &profile, &backend) == -ENOTSUP);

    rm_inventory inventory = {0};
    rm_card_info card = {0};
    card.raw.valid = true;
    card.gpu_id = 0x12345678;
    card.minor_number = 1;
    card.pci.domain = 0;
    card.pci.bus = 2;
    card.pci.slot = 3;
    card.pci.function = 1;
    inventory.driver.major = 610;
    inventory.count = 1;
    inventory.cards[0] = card;
    rm_device *opened = nullptr;
    CHECK(rm_open(nullptr, &inventory, &card) == -EINVAL);
    CHECK(rm_open(&opened, &inventory, nullptr) == -EINVAL);
    card.raw.valid = false;
    CHECK(rm_open(&opened, &inventory, &card) == -EINVAL);
    card.raw.valid = true;
    inventory.count = 0;
    CHECK(rm_open(&opened, &inventory, &card) == -ENOENT);
    inventory.count = 1;
    inventory.cards[0] = card;
    inventory.driver.major = 555;
    CHECK(rm_open(&opened, &inventory, &card) == -ENOTSUP);
    CHECK(opened == nullptr);
    return 0;
}

static uint32_t pb_inc(uint32_t subch, uint32_t method, uint32_t count)
{
    return (NVC46F_DMA_INCR_OPCODE_VALUE << 29) |
           ((uint32_t)count << 16) |
           ((uint32_t)subch << 13) |
           (method >> 2);
}

static int32_t test_encoders(void)
{
    uint32_t words[64];
    nv_cmd_writer writer = {0};
    const uint64_t address = 0x0000001234567800ULL;

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(channel_encode_set_object(nullptr, &writer, 2, 0x1234));
    CHECK(writer.count == 2);
    CHECK(words[0] == pb_inc(2, NVCA6F_SET_OBJECT, 1));
    CHECK(words[1] == 0x1234);

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(channel_encode_semaphore(nullptr, &writer, 0,
                                      NV_SEM_METHOD_C06F, NV_SEM_RELEASE,
                                      address, 99));
    CHECK(writer.count == 5);
    CHECK(words[0] == pb_inc(0, NVC06F_SEMAPHOREA, 4));
    CHECK(words[1] == (uint32_t)(address >> 32));
    CHECK(words[2] == (uint32_t)address);
    CHECK(words[3] == 99);
    CHECK(words[4] == (DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _RELEASE) |
                       DRF_DEF(C06F, _SEMAPHORED, _RELEASE_SIZE, _4BYTE) |
                       DRF_DEF(C06F, _SEMAPHORED, _RELEASE_WFI, _DIS)));

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(channel_encode_semaphore(nullptr, &writer, 0,
                                      NV_SEM_METHOD_C06F, NV_SEM_ACQUIRE,
                                      address, 7));
    CHECK(writer.count == 5);
    CHECK(words[4] == (DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _ACQ_GEQ) |
                       DRF_DEF(C06F, _SEMAPHORED, _ACQUIRE_SWITCH, _ENABLED)));

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(channel_encode_semaphore(nullptr, &writer, 2,
                                      NV_SEM_METHOD_CA6F, NV_SEM_ACQUIRE,
                                      address, 5));
    CHECK(writer.count == 6);
    CHECK(words[0] == pb_inc(2, NVCA6F_SEM_ADDR_LO, 5));
    CHECK(words[1] == (uint32_t)address);
    CHECK(words[2] == (uint32_t)(address >> 32));
    CHECK(words[3] == 5 && words[4] == 0);
    CHECK(words[5] == (DRF_DEF(C56F, _SEM_EXECUTE, _OPERATION, _ACQ_CIRC_GEQ) |
                       DRF_DEF(C56F, _SEM_EXECUTE, _ACQUIRE_SWITCH_TSG, _EN)));

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(channel_encode_semaphore(nullptr, &writer, 2,
                                      NV_SEM_METHOD_VIDEO, NV_SEM_RELEASE,
                                      address, 3));
    CHECK(writer.count == 6);
    CHECK(words[0] == pb_inc(2, NVC9B0_SEMAPHORE_A, 3));
    CHECK(words[1] == (uint32_t)(address >> 32));
    CHECK(words[2] == (uint32_t)address && words[3] == 3);
    CHECK(words[4] == pb_inc(2, NVC9B0_SEMAPHORE_D, 1));
    CHECK(words[5] == (DRF_DEF(C9B0, _SEMAPHORE_D, _OPERATION, _RELEASE) |
                       DRF_DEF(C9B0, _SEMAPHORE_D, _STRUCTURE_SIZE, _FOUR)));
    CHECK(channel_encode_semaphore(nullptr, &writer, 2, NV_SEM_METHOD_VIDEO,
                                   NV_SEM_ACQUIRE, address, 3) == -ENOTSUP);

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(channel_encode_semaphore(nullptr, &writer, 4,
                                      NV_SEM_METHOD_VIDEO_EXECUTE,
                                      NV_SEM_RELEASE, address, 9));
    CHECK(writer.count == 6);
    CHECK(words[4] == pb_inc(4, NVC9B0_EXECUTE, 1));
    CHECK(words[5] == 1);

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK(channel_encode_semaphore(nullptr, &writer, 0, NV_SEM_METHOD_CA6F,
                                   NV_SEM_RELEASE, address | 2, 1) == -EINVAL);
    CHECK(channel_encode_semaphore(nullptr, &writer, 8, NV_SEM_METHOD_CA6F,
                                   NV_SEM_RELEASE, address, 1) == -EINVAL);
    const uint32_t value = 1;
    CHECK(channel_write_packet(&writer, 0, 0x3, &value, 1) == -EINVAL);
    CHECK(channel_write_packet(&writer, 0, 0x100, &value, 0) == -EINVAL);
    uint32_t tiny[2];
    channel_writer_init(&writer, tiny, 2);
    CHECK(channel_encode_set_object(nullptr, &writer, 0, 0x1) == 0);
    CHECK(channel_write_packet(&writer, 0, 0x100, &value, 1) == -ENOSPC);

    /* NVDEC address methods use one word on C7B0 and two on CFB0. */
    uint64_t setup_va = 0x1200ab000ULL;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nvdec_address(&writer, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, setup_va, false));
    CHECK(writer.count == 2);
    CHECK(words[0] == pb_inc(2, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, 1));
    CHECK(words[1] == (uint32_t)(setup_va >> 8));
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nvdec_address(&writer, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, setup_va, true));
    CHECK(writer.count == 3);
    CHECK(words[0] == ((NVC46F_DMA_NONINCR_OPCODE_VALUE << 29) |
                       (2u << 16) | (2u << 13) |
                       (NVC9B0_SET_DRV_PIC_SETUP_OFFSET >> 2)));
    CHECK(words[1] == (uint32_t)(setup_va >> 8) && !words[2]);
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nvdec_address(&writer, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, setup_va + (1ULL << 40), true));
    CHECK(words[1] == (uint32_t)(setup_va >> 8) && words[2] == 1);
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK(nvdec_address(&writer, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, setup_va | 1, true) == -EINVAL);
    CHECK(nvdec_address(&writer, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, 1ULL << 40, false) == -EOVERFLOW);
    channel_writer_init(&writer, tiny, 2);
    CHECK(nvdec_address(&writer, NVC9B0_SET_DRV_PIC_SETUP_OFFSET, setup_va, true) == -ENOSPC);
    return 0;
}

static nv_layout copy_test_layout(enum nv_image_kind kind, uint32_t width, uint32_t height, uint32_t pitch, uint32_t y_rows, uint32_t uv_rows, uint32_t uv_offset) {
    nv_layout layout = {
        .width = width,
        .height = height,
        .fourcc = DRM_FORMAT_NV12,
        .plane_count = 2,
        .object_count = 1,
        .planes = {
            { .pitch = pitch, .padded_rows = y_rows },
            { .pitch = pitch, .padded_rows = uv_rows, .offset = uv_offset },
        },
        .image_kind = kind,
        .gob_height = kind == NV_IMAGE_BLOCK_LINEAR ? 1 : 0,
        .modifier = kind == NV_IMAGE_BLOCK_LINEAR ? DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 2, 6, 1) : DRM_FORMAT_MOD_LINEAR,
        .image_size = uv_offset + (uint64_t)pitch * uv_rows,
        .allocation_size = 0x60000,
    };
    return layout;
}

static int32_t test_copy_image_view(void)
{
    rm_profile pascal = {
        .decoder = NVC2B0_VIDEO_DECODER,
        .copy_class = PASCAL_DMA_COPY_B,
        .copy_engine = NV2080_ENGINE_TYPE_COPY0,
        .surface_formats = nv_format_bit(DRM_FORMAT_NV12),
    };
    rm_profile blackwell = {
        .decoder = NVCFB0_VIDEO_DECODER,
        .copy_class = BLACKWELL_DMA_COPY_B,
        .copy_engine = NV2080_ENGINE_TYPE_COPY0,
        .surface_formats = nv_format_bit(DRM_FORMAT_NV12),
    };
    rm_profile kepler = {
        .decoder = GK104_MSVLD,
        .copy_class = KEPLER_DMA_COPY_A,
        .copy_engine = NV2080_ENGINE_TYPE_COPY1,
        .reconstruction_class = GK104_MSPDEC,
        .presentation_class = GF100_MSPPP,
        .surface_formats = nv_format_bit(DRM_FORMAT_NV12),
    };
    rm_profile none = { .surface_formats = nv_format_bit(DRM_FORMAT_NV12) };
    CHECK(nv_copy_class_supported(KEPLER_DMA_COPY_A));
    CHECK(nv_copy_class_supported(AMPERE_DMA_COPY_B));
    CHECK(nv_copy_class_supported(PASCAL_DMA_COPY_B));
    CHECK(nv_copy_class_supported(BLACKWELL_DMA_COPY_B));
    CHECK(!nv_copy_class_supported(0));

    nv_layout src_layout = copy_test_layout(NV_IMAGE_BLOCK_LINEAR, 640, 360, 640, 384, 192, 640 * 384);
    nv_layout dst_layout = copy_test_layout(NV_IMAGE_LINEAR, 320, 180, 384, 192, 96, 384 * 192);
    nv_image_view src = { .va = 0x10000000, .size = src_layout.allocation_size, .layout = &src_layout };
    nv_image_view dst = { .va = 0x20000000, .size = dst_layout.allocation_size, .layout = &dst_layout };
    nv_rect rect = { .x = 64, .y = 32, .width = 320, .height = 180 };
    nv_copy_region region = { .src = &src, .dst = &dst, .rect = rect };
    uint32_t words[256];
    nv_cmd_writer writer;

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0x123456780ULL, 9, true));
    CHECK(writer.count == 44);
    CHECK(words[0] == pb_inc(4, NVC1B5_SET_SRC_BLOCK_SIZE, 5));
    CHECK(DRF_VAL(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, words[1]) == 1);
    CHECK(DRF_VAL(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, words[1]) == 1);
    CHECK(words[2] == 640 && words[3] == 384 && words[4] == 1 && words[5] == 0);
    CHECK(words[6] == pb_inc(4, NVC1B5_SRC_ORIGIN_X, 2));
    CHECK(words[7] == 64 && words[8] == 32);
    CHECK(words[9] == pb_inc(4, NVC1B5_OFFSET_IN_UPPER, 8));
    CHECK(words[10] == 0 && words[11] == 0x10000000);
    CHECK(words[12] == 0 && words[13] == 0x20000000);
    CHECK(words[14] == 640 && words[15] == 384 && words[16] == 320 && words[17] == 180);
    CHECK(words[18] == pb_inc(4, NVC1B5_LAUNCH_DMA, 1));
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, words[19]) ==
          NVC1B5_LAUNCH_DMA_SRC_MEMORY_LAYOUT_BLOCKLINEAR);
    CHECK(words[20] == pb_inc(4, NVC1B5_SET_SRC_BLOCK_SIZE, 5));
    CHECK(words[21] == words[1] && words[22] == 640 && words[23] == 192 &&
          words[24] == 1 && words[25] == 0);
    CHECK(words[26] == pb_inc(4, NVC1B5_SRC_ORIGIN_X, 2));
    CHECK(words[27] == 64 && words[28] == 16);
    CHECK(words[29] == pb_inc(4, NVC1B5_OFFSET_IN_UPPER, 8));
    CHECK(words[30] == 0 && words[31] == 0x10000000 + 640 * 384);
    CHECK(words[32] == 0 && words[33] == 0x20000000 + 384 * 192);
    CHECK(words[34] == 640 && words[35] == 384 && words[36] == 320 && words[37] == 90);
    CHECK(words[38] == pb_inc(4, NVC1B5_SET_SEMAPHORE_A, 3));
    CHECK(words[39] == 1 && words[40] == 0x23456780u && words[41] == 9);
    CHECK(words[42] == pb_inc(4, NVC1B5_LAUNCH_DMA, 1));
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, words[43]) == 1);

    const uint32_t compatible[] = {
        VOLTA_DMA_COPY_A, TURING_DMA_COPY_A, AMPERE_DMA_COPY_A,
        AMPERE_DMA_COPY_B, HOPPER_DMA_COPY_A, BLACKWELL_DMA_COPY_A,
    };
    for (size_t i = 0; i < sizeof compatible / sizeof *compatible; ++i) {
        rm_profile profile = pascal;
        profile.copy_class = compatible[i];
        uint32_t actual[256];
        channel_writer_init(&writer, actual, sizeof actual / sizeof *actual);
        CHECK_RC(nv_copy_encode_regions(&profile, &writer, &region, 1, 0x123456780ULL, 9, true));
        CHECK(writer.count == 44);
        CHECK(memcmp(actual, words, writer.count * sizeof *words) == 0);
    }

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nv_copy_encode_regions(&blackwell, &writer, &region, 1, 0, 1, true));
    CHECK(DRF_VAL(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, words[1]) == 1);
    CHECK(DRF_VAL(CAB5, _SET_SRC_BLOCK_SIZE, _KIND_BPP, words[21]) == 2);

    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nv_copy_encode_regions(&kepler, &writer, &region, 1, 0, 1, true));
    CHECK(words[0] == pb_inc(4, NVC1B5_SET_SRC_BLOCK_SIZE, 6));
    CHECK(words[6] == (64u | (32u << 16)));
    CHECK(words[18] == pb_inc(4, NVC1B5_SET_SRC_BLOCK_SIZE, 6));
    CHECK(words[24] == (64u | (16u << 16)));

    /* Linear source uses base-pointer offsets; there is no block setup. */
    src_layout = copy_test_layout(NV_IMAGE_LINEAR, 640, 360, 640, 384, 192, 640 * 384);
    dst_layout = copy_test_layout(NV_IMAGE_LINEAR, 320, 180, 384, 192, 96, 384 * 192);
    src.layout = &src_layout;
    dst.layout = &dst_layout;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0, 1, true));
    CHECK(writer.count == 26);
    CHECK(words[0] == pb_inc(4, NVC1B5_OFFSET_IN_UPPER, 8));
    CHECK(words[1] == 0 && words[2] == 0x10000000 + 32 * 640 + 64);
    CHECK(words[3] == 0 && words[4] == 0x20000000);
    CHECK(words[5] == 640 && words[6] == 384 && words[7] == 320 && words[8] == 180);
    CHECK(words[12] == 0 && words[13] == 0x10000000 + 640 * 384 + 16 * 640 + 64);
    CHECK(words[14] == 0 && words[15] == 0x20000000 + 384 * 192);
    CHECK(words[16] == 640 && words[17] == 384 && words[18] == 320 && words[19] == 90);

    /* A plane mask copies only the selected component and still releases
     * the completion semaphore after the last selected plane. */
    src_layout = copy_test_layout(NV_IMAGE_BLOCK_LINEAR, 640, 360, 640, 384, 192, 640 * 384);
    dst_layout = copy_test_layout(NV_IMAGE_LINEAR, 320, 180, 384, 192, 96, 384 * 192);
    src.layout = &src_layout;
    dst.layout = &dst_layout;
    region.rect = rect;
    region.planes = 1;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0x123456780ULL, 9, true));
    CHECK(writer.count == 24);
    CHECK(words[18] == pb_inc(4, NVC1B5_SET_SEMAPHORE_A, 3));
    CHECK(words[19] == 1 && words[20] == 0x23456780u && words[21] == 9);
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, words[23]) == 1);
    region.planes = 4;
    CHECK(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0, 1, true) == -EINVAL);
    region.planes = 0;
    CHECK_RC(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0, 1, true));

    /* Component remapping can write a constant zero without a source read. */
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nv_copy_encode_memset(&pascal, &writer, 0x123456780ULL, 0x400, 0x234567840ULL, 7, true));
    CHECK(writer.count == 15);
    CHECK(words[0] == pb_inc(4, NVC1B5_SET_REMAP_CONST_B, 1) && words[1] == 0);
    CHECK(words[2] == pb_inc(4, NVC1B5_SET_REMAP_COMPONENTS, 1));
    CHECK(words[3] == (DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _DST_X, _CONST_B) |
                       DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _ONE) |
                       DRF_DEF(C1B5, _SET_REMAP_COMPONENTS, _NUM_DST_COMPONENTS, _ONE)));
    CHECK(words[4] == pb_inc(4, NVC1B5_OFFSET_OUT_UPPER, 2));
    CHECK(words[5] == 1 && words[6] == 0x23456780u);
    CHECK(words[7] == pb_inc(4, NVC1B5_LINE_LENGTH_IN, 1) && words[8] == 0x400);
    CHECK(words[9] == pb_inc(4, NVC1B5_SET_SEMAPHORE_A, 3));
    CHECK(words[10] == 2 && words[11] == 0x34567840u && words[12] == 7);
    CHECK(words[13] == pb_inc(4, NVC1B5_LAUNCH_DMA, 1));
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, words[14]) ==
          NVC1B5_LAUNCH_DMA_DATA_TRANSFER_TYPE_NON_PIPELINED);
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _REMAP_ENABLE, words[14]) == 1);
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, words[14]) == 0);
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE, words[14]) ==
          NVC1B5_LAUNCH_DMA_SEMAPHORE_TYPE_RELEASE_ONE_WORD_SEMAPHORE);
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, words[14]) ==
          NVC1B5_LAUNCH_DMA_SRC_MEMORY_LAYOUT_PITCH);
    CHECK(DRF_VAL(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, words[14]) ==
          NVC1B5_LAUNCH_DMA_DST_MEMORY_LAYOUT_PITCH);
    CHECK(nv_copy_encode_memset(&none, &writer, 0x1000, 0x100, 0, 1, true) == -ENOTSUP);
    CHECK(nv_copy_encode_memset(&pascal, &writer, 0x1000, 0, 0, 1, true) == -EINVAL);
    CHECK(nv_copy_encode_memset(&pascal, &writer, 1ull << 40, 1, 0, 1, true) == -EOVERFLOW);

    /* Border validation. */
    nv_rect bad = rect;
    bad.x = 3;
    region.rect = bad;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0, 1, true) == -EINVAL);
    bad = rect;
    bad.width = 321;
    region.rect = bad;
    CHECK(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0, 1, true) == -EINVAL);
    bad = rect;
    bad.x = 400;
    region.rect = bad;
    CHECK(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0, 1, true) == -EINVAL);
    region.rect = rect;
    CHECK(nv_copy_encode_regions(&none, &writer, &region, 1, 0, 1, true) == -ENOTSUP);
    dst_layout.image_kind = NV_IMAGE_MSPDEC_FIELDS;
    CHECK(nv_copy_encode_regions(&pascal, &writer, &region, 1, 0, 1, true) == -EINVAL);
    return 0;
}
static int32_t test_shared_memory(void)
{
    fake_reset();
    rm_device dev = {0};
    rm_profile profile = {0};
    fake_device_init(&dev, &profile);

    rm_memory *memory = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_SHARED, 0x10000, 0, 0, &memory));
    CHECK(fake.alloc_count == 1 && memory->object.handle == fake.handle);
    CHECK(memory->object.cls == NV01_MEMORY_SYSTEM_OS_DESCRIPTOR);
    CHECK(memory->shared && fake.last_descriptor.descriptor == memory->shared);
    CHECK(fake.last_descriptor.descriptorType == NVOS32_DESCRIPTOR_TYPE_VIRTUAL_ADDRESS);
    CHECK(fake.last_descriptor.limit == 0xffff);
    CHECK(fake.last_descriptor.flags == NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED);
    rm_memory_unref(memory);
    CHECK(fake.free_count == 1);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_memory_and_semaphore(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);

    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    CHECK(dev.va_space && dev.va_space->object.handle != 0);
    CHECK(rm_va_space_create(nullptr, &dev.va_space) == -EINVAL);

    rm_memory *memory = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_LOCAL, 0x2000, 0x1000,
                             RM_MEMORY_IMAGE | RM_MEMORY_BLOCK_LINEAR |
                             RM_MEMORY_WRITE_COMBINE, &memory));
    CHECK(memory && memory->kind == RM_MEMORY_KIND_LOCAL && memory->size == 0x2000);
    CHECK(!memory->system_backed);
    CHECK(memory->refs == 1 && memory->object.handle != 0);
    CHECK(fake.have_local_params &&
          fake.last_local_params.type == NVOS32_TYPE_IMAGE);
    CHECK((fake.last_local_params.flags &
          NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED) != 0);
    CHECK(DRF_VAL(OS32, _ATTR, _FORMAT, fake.last_local_params.attr) ==
          NVOS32_ATTR_FORMAT_BLOCK_LINEAR);
    rm_memory *mapped = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_LOCAL, 0x2000, 0x1000,
                             RM_MEMORY_IMAGE | RM_MEMORY_MAP_REQUIRED, &mapped));
    CHECK((fake.last_local_params.flags &
          NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED) == 0);
    rm_memory_unref(mapped);

    rm_cpu_mapping cpu = {0};
    CHECK_RC(rm_memory_cpu_map(memory, 16, 32, &cpu));
    CHECK(cpu.ptr && cpu.base && cpu.maplen >= 0x2000);
    CHECK((char *)cpu.ptr == (char *)cpu.base + 16);
    memset(cpu.ptr, 0xab, 32);
    CHECK(((uint8_t *)cpu.ptr)[0] == 0xab);
    rm_memory_cpu_unmap(memory, &cpu);
    CHECK(cpu.base == nullptr && cpu.ptr == nullptr);
    CHECK(rm_memory_cpu_map(memory, 0x2000, 1, &cpu) == -EINVAL);

    rm_gpu_mapping map = {0};
    CHECK_RC(rm_memory_gpu_map(&dev, (rm_region){
                                  .memory = memory, .offset = 0, .size = 0x1000,
                              }, 0, &map));
    CHECK(map.va != 0 && map.space == dev.va_space && !map.tlb_pending);
    CHECK(fake.map_dma_count >= 1);
    rm_memory_gpu_unmap(&dev, &map);
    CHECK(fake.unmap_dma_count == 1);

    rm_gpu_mapping deferred = {0};
    CHECK_RC(rm_memory_gpu_map(&dev, (rm_region){
                                  .memory = memory, .offset = 0, .size = 0x1000,
                              }, RM_GPU_MAP_DEFER_TLB, &deferred));
    CHECK(deferred.tlb_pending && dev.va_space->tlb_needs_flush);
    uint32_t invalidates = fake.invalidate_count;
    CHECK_RC(rm_tlb_invalidate_if_pending(&dev));
    CHECK(fake.invalidate_count == invalidates + 1);
    CHECK(!deferred.tlb_pending && !dev.va_space->tlb_needs_flush);
    CHECK_RC(rm_tlb_invalidate_if_pending(&dev));
    CHECK(fake.invalidate_count == invalidates + 1);
    rm_memory_gpu_unmap(&dev, &deferred);

    uint32_t memory_frees = fake.free_count;
    CHECK_RC(rm_memory_ref(memory));
    CHECK(memory->refs == 2);
    rm_memory_unref(memory);
    CHECK(memory->refs == 1);
    CHECK(fake.free_count == memory_frees);
    rm_memory_unref(memory);
    CHECK(fake.free_count == memory_frees + 1);

    rm_memory *sysmem = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_SYSTEM, 0x1000, 0,
                             RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED,
                             &sysmem));
    CHECK(sysmem->kind == RM_MEMORY_KIND_SYSTEM &&
          sysmem->system_backed &&
          sysmem->object.cls == NV01_MEMORY_SYSTEM);
    CHECK(fake.have_system_params &&
          DRF_VAL(OS32, _ATTR, _LOCATION, fake.last_system_params.attr) ==
          NVOS32_ATTR_LOCATION_PCI &&
          DRF_VAL(OS32, _ATTR, _PHYSICALITY, fake.last_system_params.attr) ==
          NVOS32_ATTR_PHYSICALITY_NONCONTIGUOUS &&
          DRF_VAL(OS32, _ATTR, _COHERENCY, fake.last_system_params.attr) ==
          NVOS32_ATTR_COHERENCY_CACHED);
    rm_cpu_mapping sysview = {0};
    CHECK_RC(rm_memory_cpu_map(sysmem, 32, 16, &sysview));
    CHECK((char *)sysview.ptr == (char *)sysview.base + 32);
    memset(sysview.ptr, 0x77, 16);
    CHECK(((uint8_t *)sysview.ptr)[0] == 0x77);
    rm_memory_cpu_unmap(sysmem, &sysview);
    CHECK(sysview.ptr == nullptr && sysview.base == nullptr);
    uint32_t sysfrees = fake.free_count;
    rm_memory_unref(sysmem);
    CHECK(fake.free_count == sysfrees + 1);

    rm_va_range range = {0};
    CHECK_RC(rm_va_range_alloc(&dev, &range, 0x1500, 0x2000, 0x70757368u, true));
    CHECK(range.owns_object && range.object.cls == NV50_MEMORY_VIRTUAL);
    uint32_t frees = fake.free_count;
    rm_va_range_free(&range);
    CHECK(fake.free_count == frees + 1);
    rm_profile no_virtual = profile;
    no_virtual.virtual_ranges = false;
    dev.profile = no_virtual;
    CHECK_RC(rm_va_range_alloc(&dev, &range, 0x1500, 0x2000, 0, true));
    CHECK(!range.owns_object &&
          range.object.handle == dev.va_space->object.handle);
    rm_va_range_free(&range);
    dev.profile = profile;

    rm_error_context *error = nullptr;
    CHECK_RC(rm_error_context_create(&dev, &error));
    CHECK(error && error->memory && error->dma.handle != 0 &&
          error->va != 0 && error->cpu.ptr != nullptr);
    memset(error->cpu.ptr, 0x5a, 0xb0);
    rm_error_context_destroy(error);

    rm_semaphore *semaphore = nullptr;
    CHECK_RC(rm_semaphore_create(&semaphore, &dev, 16));
    CHECK(semaphore != nullptr);
    uint32_t value = 99;
    CHECK_RC(rm_semaphore_read(semaphore, 0, &value));
    CHECK(value == 0);
    CHECK_RC(rm_semaphore_write(semaphore, 3, 7));
    CHECK_RC(rm_semaphore_read(semaphore, 3, &value));
    CHECK(value == 7);
    CHECK_RC(rm_semaphore_wait(semaphore, 3, 7, 5));
    CHECK(rm_semaphore_wait(semaphore, 4, 1, 5) == -ETIMEDOUT);
    bool complete = false;
    CHECK_RC(rm_semaphore_complete(semaphore, 3, 7, &complete));
    CHECK(complete);
    CHECK_RC(rm_semaphore_complete(semaphore, 4, 1, &complete));
    CHECK(!complete);
    nv_fence fence = {0}, copy = {0}, pending = {0};
    CHECK(!nv_fence_valid(&fence));
    CHECK_RC(nv_fence_assign(&fence, semaphore, 3, 7));
    CHECK(nv_fence_valid(&fence));
    CHECK_RC(nv_fence_complete(&fence, &complete));
    CHECK(complete);
    CHECK_RC(nv_fence_copy(&copy, &fence));
    CHECK(nv_fence_valid(&copy));
    CHECK_RC(nv_fence_assign(&pending, semaphore, 4, 1));
    CHECK_RC(nv_fence_wait(&fence, 0));
    CHECK(nv_fence_wait(&pending, 0) == -ETIMEDOUT);
    uint64_t fence_address = 0;
    CHECK_RC(nv_fence_address(&fence, &fence_address));
    CHECK(fence_address != 0);
    nv_fence_clear(&pending);
    nv_fence_clear(&copy);
    nv_fence_clear(&fence);
    CHECK(!nv_fence_valid(&fence));
    CHECK(rm_semaphore_read(semaphore, 16, &value) == -EINVAL);
    CHECK(rm_semaphore_write(semaphore, 16, 1) == -EINVAL);
    uint64_t address = 0;
    CHECK_RC(rm_semaphore_address(semaphore, 3, &address));
    CHECK(address != 0);
    CHECK(rm_semaphore_address(semaphore, 16, &address) == -EINVAL);
    uint32_t before = fake.free_count;
    CHECK_RC(rm_semaphore_ref(semaphore));
    rm_semaphore_unref(semaphore);
    CHECK(fake.free_count == before);
    rm_semaphore_destroy(semaphore);

    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_unified_memory(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);

    bool unified = true;
    bool coherent = true;
    fake.fb_zero_fb = true;
    fake.fb_coherence = NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO_FULLY_COHERENT;
    CHECK_RC(rm_query_memory_architecture(&dev, &unified, &coherent));
    CHECK(unified && coherent);

    fake.fb_zero_fb = false;
    fake.fb_ram_location = NV2080_CTRL_FB_INFO_RAM_LOCATION_SYS_SHARED;
    fake.fb_coherence = NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO_NON_FULLY_COHERENT;
    CHECK_RC(rm_query_memory_architecture(&dev, &unified, &coherent));
    CHECK(unified && !coherent);

    fake.fb_ram_location = NV2080_CTRL_FB_INFO_RAM_LOCATION_GPU_DEDICATED;
    CHECK_RC(rm_query_memory_architecture(&dev, &unified, &coherent));
    CHECK(!unified && !coherent);

    fake.fb_query_result = -EIO;
    CHECK(rm_query_memory_architecture(&dev, &unified, &coherent) == -EIO);
    CHECK(!unified && !coherent);
    fake.fb_query_result = 0;

    dev.unified_memory = true;
    rm_memory *local = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_LOCAL, 0x2000, 0x1000,
                             RM_MEMORY_IMAGE | RM_MEMORY_BLOCK_LINEAR |
                             RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK |
                             RM_MEMORY_PERSISTENT, &local));
    CHECK(local && local->kind == RM_MEMORY_KIND_LOCAL &&
          local->system_backed && local->object.cls == NV01_MEMORY_SYSTEM);
    CHECK(fake.have_system_params);
    const NV_MEMORY_ALLOCATION_PARAMS *p = &fake.last_system_params;
    CHECK(p->owner == dev.client && p->type == NVOS32_TYPE_IMAGE);
    CHECK((p->flags & NVOS32_ALLOC_FLAGS_PERSISTENT_VIDMEM) == 0);
    CHECK((p->flags & NVOS32_ALLOC_FLAGS_IGNORE_BANK_PLACEMENT) != 0);
    CHECK((p->flags & NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED) != 0);
    CHECK(DRF_VAL(OS32, _ATTR, _LOCATION, p->attr) == NVOS32_ATTR_LOCATION_PCI);
    CHECK(DRF_VAL(OS32, _ATTR, _PAGE_SIZE, p->attr) == NVOS32_ATTR_PAGE_SIZE_BIG);
    CHECK(DRF_VAL(OS32, _ATTR, _DEPTH, p->attr) == NVOS32_ATTR_DEPTH_UNKNOWN);
    CHECK(DRF_VAL(OS32, _ATTR, _FORMAT, p->attr) == NVOS32_ATTR_FORMAT_BLOCK_LINEAR);
    CHECK(DRF_VAL(OS32, _ATTR, _PHYSICALITY, p->attr) == NVOS32_ATTR_PHYSICALITY_CONTIGUOUS);
    CHECK(DRF_VAL(OS32, _ATTR2, _ZBC, p->attr2) == NVOS32_ATTR2_ZBC_PREFER_NO_ZBC);
    CHECK(DRF_VAL(OS32, _ATTR2, _GPU_CACHEABLE, p->attr2) == NVOS32_ATTR2_GPU_CACHEABLE_YES);

    rm_cpu_mapping cpu = {0};
    CHECK_RC(rm_memory_cpu_map(local, 0, 16, &cpu));
    CHECK(fake.have_map_cpu_kind && fake.last_map_cpu_kind == RM_MEMORY_KIND_SYSTEM);
    rm_memory_cpu_unmap(local, &cpu);
    rm_memory_unref(local);

    rm_memory *scratch = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_LOCAL, 0x1000, 0x200,
                             RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK,
                             &scratch));
    CHECK(scratch && scratch->kind == RM_MEMORY_KIND_LOCAL &&
          scratch->system_backed);
    p = &fake.last_system_params;
    CHECK(p->type == NVOS32_TYPE_DMA && p->attr2 == 0);
    CHECK(DRF_VAL(OS32, _ATTR, _PAGE_SIZE, p->attr) == NVOS32_ATTR_PAGE_SIZE_4KB);
    CHECK(DRF_VAL(OS32, _ATTR, _FORMAT, p->attr) == NVOS32_ATTR_FORMAT_PITCH);
    CHECK(DRF_VAL(OS32, _ATTR, _PHYSICALITY, p->attr) == NVOS32_ATTR_PHYSICALITY_CONTIGUOUS);
    rm_memory_unref(scratch);

    CHECK(nv_surface_import_placement_kind(&dev, RM_MEMORY_KIND_SYSTEM,
                                           NV_IMAGE_BLOCK_LINEAR) ==
          RM_MEMORY_KIND_LOCAL);
    CHECK(nv_surface_import_placement_kind(&dev, RM_MEMORY_KIND_SYSTEM,
                                           NV_IMAGE_LINEAR) ==
          RM_MEMORY_KIND_SYSTEM);
    dev.unified_memory = false;
    CHECK(nv_surface_import_placement_kind(&dev, RM_MEMORY_KIND_SYSTEM,
                                           NV_IMAGE_BLOCK_LINEAR) ==
          RM_MEMORY_KIND_SYSTEM);
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_LOCAL, 0x1000, 0x1000, 0,
                             &local));
    CHECK(local && !local->system_backed &&
          local->object.cls == NV01_MEMORY_LOCAL_USER);
    rm_memory_unref(local);

    dev.unified_memory = true;
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    nv_layout layout = {0};
    CHECK_RC(nv_layout_build(nv_layout_default_params(), 640, 360,
                             DRM_FORMAT_NV12, &layout));
    nv_surface_alloc req = {
        .layout = layout,
        .placement = {
            .kind = RM_MEMORY_KIND_LOCAL,
            .alignment = NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT,
            .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_BLOCK_LINEAR,
        },
    };
    nv_surface_storage *storage = nullptr;
    CHECK_RC(surface_storage_alloc(&dev, &req, &storage));
    CHECK(storage && storage->objects[0].memory->system_backed);
    CHECK((fake.last_map_dma_flags & RM_GPU_MAP_COHERENT) != 0);
    surface_storage_unref(storage);

    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t prepare_and_commit(const nv_presentation_policy *policy, const nv_decoder *dec,
                              const nv_picture *pic, nv_bindings *bindings)
{
    nv_picture_update update;
    int32_t rc = nv_prepare_picture_locked(policy, dec, pic, bindings, &update);
    if (!rc) {
        nv_finish_picture_locked(&update, true);
    }
    return rc;
}

static int32_t prepare_export(const nv_presentation_policy *policy, nv_surface *surface)
{
    nv_surface_plan plan;
    int32_t rc = nv_surface_plan_export(policy, surface, &plan);
    if (rc) {
        return rc;
    }
    nv_surface_update update;
    rc = nv_surface_stage_locked(surface, &plan, &update);
    if (!rc) {
        nv_surface_finish_locked(&update, true);
    }
    return rc;
}

static int32_t test_surface(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));

    uint32_t allocations = fake.alloc_count;
    nv_surface *surface = nullptr;
    nv_surface_desc desc = {
        .width = 640,
        .height = 360,
        .fourcc = DRM_FORMAT_NV12,
        .usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE,
    };
    CHECK_RC(surface_create(&dev, &desc, &surface));
    CHECK(surface && surface->generation == 1 && surface->refs == 1);
    CHECK(surface->width == desc.width && surface->height == desc.height);
    CHECK(surface->fourcc == desc.fourcc && surface->usage == desc.usage);
    CHECK(!surface->modifier_count);
    CHECK(surface->decode == nullptr && surface->presentation == nullptr);
    CHECK(fake.alloc_count == allocations);

    nv_layout layout = {0};
    CHECK_RC(nv_layout_build(nv_layout_default_params(), desc.width,
                             desc.height, desc.fourcc, &layout));
    layout.modifier = 0x1234;
    nv_surface_alloc req = {
        .layout = layout,
        .placement = {
            .kind = RM_MEMORY_KIND_LOCAL,
            .alignment = NV_LAYOUT_DEFAULT_ALLOCATION_ALIGNMENT,
            .memory_flags = RM_MEMORY_IMAGE | RM_MEMORY_WRITE_COMBINE,
            .exportable = true,
            .cpu_map = true,
        },
    };
    pthread_mutex_lock(&surface->lock);
    CHECK_RC(surface_storage_alloc(&dev, &req, &surface->decode));
    nv_surface_storage *decode = surface->decode;
    CHECK(decode && decode->objects[0].memory && decode->objects[0].gpu.region.size == layout.allocation_size);
    CHECK(decode->objects[0].gpu.va && decode->cpu.ptr);
    CHECK(decode->spec.layout.modifier == layout.modifier && decode->spec.placement.exportable);
    CHECK(surface->presentation == nullptr);
    CHECK(fake.alloc_count == allocations + 1);
    CHECK((fake.last_local_params.flags &
          NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED) == 0);
    CHECK(fake.have_local_params &&
          fake.last_local_params.type == NVOS32_TYPE_IMAGE);
    memset(decode->cpu.ptr, 0x33, 64);

    uint32_t maps = fake.map_dma_count;
    CHECK(surface_spec_matches(&decode->spec, &req));
    CHECK(surface->decode == decode && decode->refs == 1);
    CHECK(fake.alloc_count == allocations + 1 && fake.map_dma_count == maps);
    nv_surface_alloc other = req;
    other.layout.allocation_size += 0x1000;
    CHECK(!surface_spec_matches(&decode->spec, &other));
    other = req;
    other.placement.kind = RM_MEMORY_KIND_SYSTEM;
    CHECK(!surface_spec_matches(&decode->spec, &other));
    other = req;
    other.layout.modifier = 0x9999;
    CHECK(!surface_spec_matches(&decode->spec, &other));
    other = req;
    other.layout.planes[1].offset += 256;
    CHECK(!surface_spec_matches(&decode->spec, &other));
    CHECK(decode->spec.layout.planes[1].offset == layout.planes[1].offset);

    other.placement.cpu_map = false;
    CHECK_RC(surface_storage_alloc(&dev, &other, &surface->presentation));
    CHECK(surface->presentation != decode && surface->decode == decode);
    CHECK(surface->presentation->objects[0].gpu.va && surface->presentation->objects[0].gpu.va != decode->objects[0].gpu.va);
    CHECK(!surface->presentation->cpu.ptr);
    CHECK((fake.last_local_params.flags &
          NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED) != 0);
    pthread_mutex_unlock(&surface->lock);

    uint32_t unmaps = fake.unmap_dma_count;
    uint32_t invalidates = fake.invalidate_count;
    uint32_t frees = fake.free_count;
    surface_ref(surface);
    surface_unref(surface);
    CHECK(fake.unmap_dma_count == unmaps);
    surface_unref(surface);
    CHECK(fake.unmap_dma_count == unmaps + 2);
    CHECK(fake.invalidate_count == invalidates + 1);
    CHECK(fake.free_count == frees + 2);

    pascal_caps(&caps);
    CHECK_RC(select_profile(&caps, &dev.profile));
    nv_presentation_policy policy;
    nv_drm_device_info info = { .gpu_id = dev.card.gpu_id };
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_SAME_GPU, &info, false);
    nv_decoder dec = {
        .dev = &dev,
        .ops = nv_decoder_select(NV_DECODE_CODEC_MPEG2, &dev.profile, false),
    };
    CHECK(dec.ops);
    for (int32_t first = 0; first < 3; ++first) {
        allocations = fake.alloc_count;
        maps = fake.map_dma_count;
        frees = fake.free_count;
        unmaps = fake.unmap_dma_count;
        CHECK_RC(surface_create(&dev, &desc, &surface));
        pthread_mutex_lock(&surface->lock);
        nv_picture pic = { .coded = { desc.width, desc.height }, .target = surface };
        nv_bindings bindings;
        if (first == 0) {
            CHECK_RC(prepare_export(&policy, surface));
        } else if (first == 1) {
            /* Simulate a completed reconstruction awaiting first export. */
            CHECK_RC(nv_presentation_default(&policy, surface, &req));
            CHECK_RC(surface_storage_alloc(&dev, &req, &surface->decode));
            nv_surface_plan plan;
            CHECK_RC(nv_surface_plan_export(&policy, surface, &plan));
            CHECK(plan.presentation_action == NV_STORAGE_SHARE);
            CHECK_RC(prepare_export(&policy, surface));
        }
        CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
        CHECK_RC(prepare_export(&policy, surface));
        CHECK(surface->decode == surface->presentation && surface->decode->refs == 2);
        CHECK(fake.alloc_count == allocations + 1 && fake.map_dma_count == maps + 1);
        CHECK(fake.have_local_params &&
              DRF_VAL(OS32, _ATTR, _FORMAT, fake.last_local_params.attr) ==
              NVOS32_ATTR_FORMAT_BLOCK_LINEAR);
        nv_surface_storage *held = surface->decode;
        surface_storage_ref(held);
        int32_t fd = held->objects[0].prime_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        CHECK(fd >= 0);
        pthread_mutex_unlock(&surface->lock);
        surface_unref(surface);
        CHECK(held->refs == 1 && fcntl(fd, F_GETFD) >= 0);
        CHECK(fake.free_count == frees && fake.unmap_dma_count == unmaps);
        surface_storage_unref(held);
        CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
        CHECK(fake.free_count == frees + 1 && fake.unmap_dma_count == unmaps + 1);
    }
    desc.fourcc = DRM_FORMAT_P010;
    CHECK_RC(surface_create(&dev, &desc, &surface));
    surface_unref(surface);
    desc.fourcc = DRM_FORMAT_P012;
    CHECK_RC(surface_create(&dev, &desc, &surface));
    surface_unref(surface);
    desc.fourcc = DRM_FORMAT_P210;
    CHECK(surface_create(&dev, &desc, &surface) == -ENOTSUP);
    desc.fourcc = DRM_FORMAT_NV12;
    desc.width = 9000;
    CHECK(surface_create(&dev, &desc, &surface) == -ERANGE);
    desc.width = 640;

    nv_surface_alloc invalid_req = req;
    invalid_req.layout.image_size = invalid_req.layout.allocation_size + 1;
    nv_surface_storage *invalid_storage = nullptr;
    CHECK(surface_storage_alloc(&dev, &invalid_req, &invalid_storage) ==
          -EINVAL);
    CHECK(invalid_storage == nullptr);

    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_decode_plans(void)
{
    fake_reset();
    rm_capabilities caps;
    pascal_caps(&caps);
    rm_profile profile;
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev;
    fake_device_init(&dev, &profile);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    nv_decoder dec = {
        .dev = &dev,
        .ops = nv_decoder_select(NV_DECODE_CODEC_MPEG2, &dev.profile, false),
    };
    CHECK(dec.ops);
    nv_surface_desc desc = {
        .width = 704, .height = 448, .fourcc = DRM_FORMAT_NV12,
        .usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_EXPORT,
    };
    nv_picture pic = { .coded = { 640, 360 } };
    nv_presentation_policy policy;
    nv_drm_device_info info = { .gpu_id = dev.card.gpu_id };
    dec.drm_info = info;
    dec.have_drm_info = true;
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_SAME_GPU, &info, false);
    nv_bindings bindings;
    nv_decode_plan plan;
    nv_surface_alloc tiled;
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(nv_presentation_default(&policy, pic.target, &tiled));
    nv_surface_plan export_plan;
    nv_picture_plan picture_plan;
    CHECK_RC(nv_surface_plan_export(&policy, pic.target, &export_plan));
    nv_surface_update cancelled;
    CHECK_RC(nv_surface_stage_locked(pic.target, &export_plan, &cancelled));
    CHECK(cancelled.presentation && !pic.target->presentation && !cancelled.decode);
    nv_surface_finish_locked(&cancelled, false);
    CHECK(!pic.target->presentation && !pic.target->decode);
    nv_surface_alloc bad = tiled;
    bad.layout.modifier ^= 1; /* one GOB instead of two */
    CHECK(dec.ops->plan(&dec, &pic, &bad, nullptr, &plan) == -ENOTSUP);
    bad = tiled;
    bad.layout.planes[1].offset += 256;
    CHECK(dec.ops->plan(&dec, &pic, &bad, nullptr, &plan) == -ENOTSUP);
    CHECK(!dec.ops->reference_compatible(pic.coded, &tiled, pic.coded, &bad));
    nv_surface_storage larger = { .spec = tiled };
    nv_surface view = {
        .width = 672, .height = 416, .fourcc = desc.fourcc, .usage = desc.usage,
        .decode = &larger, .lock = PTHREAD_MUTEX_INITIALIZER,
    };
    pthread_mutex_lock(&view.lock);
    CHECK_RC(nv_surface_plan_export(&policy, &view, &export_plan));
    CHECK(export_plan.presentation_action == NV_STORAGE_SHARE);
    CHECK(export_plan.presentation.layout.width == 672 && export_plan.presentation.layout.height == 416);
    view.presentation = &larger;
    CHECK_RC(nv_surface_plan_export(&policy, &view, &export_plan));
    CHECK(export_plan.presentation_action == NV_STORAGE_KEEP);
    CHECK(export_plan.presentation.layout.width == 672 && export_plan.presentation.layout.height == 416);
    CHECK(larger.spec.layout.width == 704 && larger.spec.layout.height == 448);
    view.width = 705;
    CHECK(nv_surface_plan_export(&policy, &view, &export_plan) == -ENOTSUP);
    pthread_mutex_unlock(&view.lock);
    pthread_mutex_destroy(&view.lock);
    uint32_t allocations = fake.alloc_count;
    nv_surface_storage wrong = { .spec = bad };
    nv_surface ref = {
        .decode = &wrong, .coded_width = pic.coded.width, .coded_height = pic.coded.height,
        .lock = PTHREAD_MUTEX_INITIALIZER,
    };
    pthread_mutex_lock(&ref.lock);
    pic.refs[0] = &ref;
    CHECK(prepare_and_commit(&policy, &dec, &pic, &bindings) == -EINVAL);
    CHECK(!pic.target->decode && !pic.target->presentation && fake.alloc_count == allocations);
    /* Different logical sizes can share the same physical plane geometry. */
    wrong.spec = tiled;
    wrong.spec.layout.width = 672;
    wrong.spec.layout.height = 416;
    CHECK(surface_spec_matches(&tiled, &wrong.spec));
    CHECK(!surface_spec_matches(&wrong.spec, &tiled));
    CHECK_RC(nv_surface_plan_decode(&policy, &dec, &pic, &picture_plan));
    wrong.spec.layout.planes[0].pitch += 64;
    CHECK(nv_surface_plan_decode(&policy, &dec, &pic, &picture_plan) == -EINVAL);
    wrong.spec.layout.planes[0].pitch -= 64;
    wrong.spec.layout.width = pic.coded.width - 1;
    CHECK(nv_surface_plan_decode(&policy, &dec, &pic, &picture_plan) == -EINVAL);
    wrong.spec.layout.width = pic.coded.width;
    wrong.spec.layout.height = pic.coded.height - 1;
    CHECK(nv_surface_plan_decode(&policy, &dec, &pic, &picture_plan) == -EINVAL);
    pic.refs[0] = nullptr;
    pthread_mutex_unlock(&ref.lock);
    pthread_mutex_destroy(&ref.lock);
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.output == NV_OUTPUT_DIRECT && !bindings.display.size &&
          bindings.presentation.va == bindings.target.va);
    CHECK(pic.target->decode == pic.target->presentation && fake.alloc_count == allocations + 1);
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);
    pic.target = nullptr;

    /* A linear-only modifier list falls back to a copy destination rather
     * than rejecting the surface. */
    uint64_t linear_only[] = { DRM_FORMAT_MOD_LINEAR };
    nv_surface_desc linear_desc = desc;
    linear_desc.modifiers = linear_only;
    linear_desc.modifier_count = 1;
    CHECK_RC(surface_create(&dev, &linear_desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(nv_surface_plan_decode(&policy, &dec, &pic, &picture_plan));
    CHECK(picture_plan.output == NV_OUTPUT_COPY);
    CHECK(picture_plan.target.presentation.layout.modifier == DRM_FORMAT_MOD_LINEAR);
    CHECK(picture_plan.target.presentation.layout.image_kind == NV_IMAGE_LINEAR);
    CHECK(picture_plan.target.presentation.placement.kind == RM_MEMORY_KIND_LOCAL);
    CHECK(picture_plan.target.reconstruction.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(!picture_plan.target.reconstruction.placement.exportable);
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);
    pic.target = nullptr;

    /* Modern NVDEC accepts a range of block-linear GOB heights, so a client
     * modifier list with a taller block can share decode and presentation. */
    uint64_t h2_modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, info.sector_layout, info.page_kind_generation,
                                                                 info.generic_page_kind, 2);
    uint64_t h2_modifiers[] = { h2_modifier };
    nv_surface_desc h2_desc = desc;
    h2_desc.modifiers = h2_modifiers;
    h2_desc.modifier_count = 1;
    CHECK_RC(surface_create(&dev, &h2_desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(nv_surface_plan_decode(&policy, &dec, &pic, &picture_plan));
    CHECK(picture_plan.output == NV_OUTPUT_DIRECT);
    CHECK(picture_plan.target.presentation.layout.gob_height == 2);
    CHECK(picture_plan.target.presentation.layout.modifier == h2_modifier);
    CHECK(picture_plan.target.decode_action == NV_STORAGE_SHARE);
    /* A reference with a different block height forces a private
     * reconstruction and copy into the taller presentation layout. */
    nv_surface_storage h1_storage = { .spec = tiled };
    nv_surface h1_ref = {
        .decode = &h1_storage, .coded_width = pic.coded.width, .coded_height = pic.coded.height,
    };
    pic.refs[0] = &h1_ref;
    CHECK_RC(nv_surface_plan_decode(&policy, &dec, &pic, &picture_plan));
    CHECK(picture_plan.output == NV_OUTPUT_COPY);
    CHECK(picture_plan.target.presentation.layout.gob_height == 2);
    CHECK(picture_plan.target.reconstruction.layout.gob_height == 1);
    CHECK(picture_plan.target.reconstruction.layout.modifier == tiled.layout.modifier);
    pic.refs[0] = nullptr;
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);
    pic.target = nullptr;

    /* Different logical sizes with the same padded presentation geometry
     * share reference geometry through the copy path. */
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_OTHER_NVIDIA, nullptr, false);
    nv_surface_desc mixed_desc = desc;
    mixed_desc.width = 672;
    mixed_desc.height = 416;
    CHECK_RC(surface_create(&dev, &mixed_desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(prepare_export(&policy, pic.target));
    nv_surface_storage *mixed_presentation = pic.target->presentation;
    nv_surface mixed_ref = {
        .decode = &h1_storage, .coded_width = pic.coded.width, .coded_height = pic.coded.height,
    };
    pic.refs[0] = &mixed_ref;
    CHECK_RC(nv_surface_plan_decode(&policy, &dec, &pic, &picture_plan));
    CHECK(picture_plan.output == NV_OUTPUT_COPY);
    CHECK(picture_plan.target.reconstruction.layout.height == mixed_desc.height);
    CHECK(nv_layout_same_geometry(&picture_plan.target.reconstruction.layout, &mixed_presentation->spec.layout));
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.target.coded.width == pic.coded.width && bindings.target.coded.height == pic.coded.height);
    CHECK(bindings.presentation.coded.width == pic.coded.width && bindings.presentation.coded.height == pic.coded.height);
    CHECK(bindings.refs[0].coded.width == mixed_ref.coded_width && bindings.refs[0].coded.height == mixed_ref.coded_height);
    CHECK(!bindings.refs[1].coded.width && !bindings.refs[1].coded.height);
    pic.refs[0] = nullptr;
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);
    pic.target = nullptr;
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_SAME_GPU, &info, false);

    /* Simulate a two-output decoder with two client-owned surfaces. */
    const nv_decoder_ops *single = dec.ops;
    nv_decoder_ops dual = *single;
    dual.plan = nvdec_plan_display_nv12;
    dec.ops = &dual;
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    CHECK_RC(surface_create(&dev, &desc, &pic.display_target));
    pthread_mutex_lock(&pic.target->lock);
    pthread_mutex_lock(&pic.display_target->lock);
    uint32_t before = fake.free_count;
    fake.fail_allocation = fake.alloc_count + 2;
    CHECK(prepare_and_commit(&policy, &dec, &pic, &bindings) == -ENOMEM);
    CHECK(fake.free_count == before + 1 && !pic.target->decode && !pic.target->presentation);
    CHECK(!pic.display_target->presentation && !pic.display_target->display);
    fake.fail_allocation = 0;
    CHECK_RC(prepare_export(&policy, pic.display_target));
    nv_surface_storage *visible = pic.display_target->presentation;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.target.va == bindings.clean_presentation.va);
    CHECK(bindings.display.va == bindings.presentation.va && bindings.display.va != bindings.target.va);
    CHECK(pic.target->decode == pic.target->presentation && !pic.target->display);
    CHECK(pic.display_target->display == visible && !pic.display_target->decode && visible->refs == 2);
    allocations = fake.alloc_count;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(fake.alloc_count == allocations);
    pic.refs[0] = pic.display_target;
    CHECK(prepare_and_commit(&policy, &dec, &pic, &bindings) == -EINVAL);
    pic.refs[0] = nullptr;
    nv_surface *display_target = pic.display_target;
    pic.display_target = nullptr;
    /* A single client target keeps references private while sharing display
     * and presentation. Switching back drops the obsolete display slot. */
    nv_surface_storage *clean = pic.target->presentation;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(pic.target->decode != clean && pic.target->display == clean && clean->refs == 2);
    CHECK(bindings.display.va == bindings.presentation.va && bindings.target.va != bindings.display.va);
    CHECK_RC(prepare_export(&policy, pic.target));
    CHECK(pic.target->presentation == clean);
    dec.ops = single;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(!pic.target->display && pic.target->decode == clean && clean->refs == 2);
    pthread_mutex_unlock(&display_target->lock);
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(display_target);
    surface_unref(pic.target);

    /* A linear consumer needs a third image. Roll back a failed display
     * allocation without replacing the pre-exported presentation. */
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_OTHER_NVIDIA, nullptr, false);
    dec.ops = &dual;
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(prepare_export(&policy, pic.target));
    visible = pic.target->presentation;
    fake.fail_allocation = fake.alloc_count + 2;
    CHECK(prepare_and_commit(&policy, &dec, &pic, &bindings) == -ENOMEM);
    CHECK(!pic.target->display && !pic.target->decode && pic.target->presentation == visible);
    fake.fail_allocation = 0;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.output == NV_OUTPUT_COPY && bindings.display.va != bindings.target.va);
    CHECK(bindings.display.va != bindings.presentation.va && bindings.presentation.va != bindings.target.va);
    CHECK(pic.target->display->spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(pic.target->presentation == visible && visible->spec.layout.image_kind == NV_IMAGE_LINEAR);
    allocations = fake.alloc_count;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(fake.alloc_count == allocations);
    /* C1B5 must read the transformed image, and signal completion
     * only after both copies when two linear targets are requested. */
    uint32_t words[256];
    nv_cmd_writer writer;
    nv_copy_region regions[2];
    uint32_t region_count = 0;
    CHECK(bindings.clean_output != NV_OUTPUT_COPY && bindings.output == NV_OUTPUT_COPY);
    regions[region_count++] = (nv_copy_region){
        .src = &bindings.display,
        .dst = &bindings.presentation,
        .rect = { .width = bindings.display.layout->width, .height = bindings.display.layout->height },
    };
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nv_copy_encode_regions(&dev.profile, &writer, regions, region_count, 0x1000, 1, true));
    CHECK(writer.count == 44);
    CHECK(words[0] == pb_inc(4, NVC1B5_SET_SRC_BLOCK_SIZE, 5));
    CHECK(words[9] == pb_inc(4, NVC1B5_OFFSET_IN_UPPER, 8));
    CHECK(words[11] == (uint32_t)bindings.display.va);
    CHECK(words[13] == (uint32_t)bindings.presentation.va);

    CHECK_RC(surface_create(&dev, &desc, &pic.display_target));
    pthread_mutex_lock(&pic.display_target->lock);
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.clean_output == NV_OUTPUT_COPY && bindings.output == NV_OUTPUT_COPY);
    CHECK(!pic.target->display && !pic.display_target->decode);
    region_count = 0;
    regions[region_count++] = (nv_copy_region){
        .src = &bindings.target,
        .dst = &bindings.clean_presentation,
        .rect = { .width = bindings.target.layout->width, .height = bindings.target.layout->height },
    };
    regions[region_count++] = (nv_copy_region){
        .src = &bindings.display,
        .dst = &bindings.presentation,
        .rect = { .width = bindings.display.layout->width, .height = bindings.display.layout->height },
    };
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(nv_copy_encode_regions(&dev.profile, &writer, regions, region_count, 0x1000, 2, true));
    CHECK(writer.count == 84);
    CHECK(words[0] == pb_inc(4, NVC1B5_SET_SRC_BLOCK_SIZE, 5));
    CHECK(words[9] == pb_inc(4, NVC1B5_OFFSET_IN_UPPER, 8));
    CHECK(words[11] == (uint32_t)bindings.target.va);
    CHECK(words[13] == (uint32_t)bindings.clean_presentation.va);
    CHECK(words[38] == pb_inc(4, NVC1B5_LAUNCH_DMA, 1));
    CHECK(words[49] == pb_inc(4, NVC1B5_OFFSET_IN_UPPER, 8));
    CHECK(words[51] == (uint32_t)bindings.display.va);
    CHECK(words[53] == (uint32_t)bindings.presentation.va);
    CHECK(words[78] == pb_inc(4, NVC1B5_SET_SEMAPHORE_A, 3) && words[81] == 2);
    CHECK(words[82] == pb_inc(4, NVC1B5_LAUNCH_DMA, 1));
    pthread_mutex_unlock(&pic.display_target->lock);
    surface_unref(pic.display_target);
    pic.display_target = nullptr;
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);
    dec.ops = single;

    /* Two export objects still form one contiguous decoder address range. */
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_SAME_GPU, &info, true);
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    nv_surface_alloc split;
    CHECK_RC(nv_presentation_default(&policy, pic.target, &split));
    CHECK(split.placement.split_planes && !surface_spec_matches(&tiled, &split));
    uint32_t split_frees = fake.free_count;
    uint32_t split_unmaps = fake.unmap_dma_count;
    fake.fail_allocation = fake.alloc_count + 3; /* UV after reservation and luma */
    CHECK(prepare_export(&policy, pic.target) == -ENOMEM);
    CHECK(!pic.target->presentation && fake.free_count == split_frees + 2);
    CHECK(fake.unmap_dma_count == split_unmaps + 1);
    fake.fail_allocation = 0;
    CHECK_RC(prepare_export(&policy, pic.target));
    nv_surface_storage *pair = pic.target->presentation;
    uint64_t uv = tiled.layout.planes[1].offset;
    CHECK(pair->range.owns_object && fake.last_range_offset == uv);
    CHECK(pair->objects[0].gpu.region.size == uv);
    CHECK(pair->objects[1].gpu.va == pair->objects[0].gpu.va + uv);
    CHECK(!(pair->objects[0].memory->size & 0xffff));
    CHECK(!(pair->objects[1].memory->size & 0xffff));
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(pic.target->decode == pair && bindings.output == NV_OUTPUT_DIRECT);
    CHECK(bindings.target.layout->planes[1].offset == uv);
    CHECK(bindings.target.size == tiled.layout.allocation_size);
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);
    CHECK(fake.free_count == split_frees + 5 && fake.unmap_dma_count == split_unmaps + 3);

    /* Same decoder, different destination. Reject an unavailable conversion
     * before touching the target, then bind a private block-linear image. */
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_OTHER_NVIDIA, nullptr, true);
    CHECK(!policy.split_planes);
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    dev.profile.copy_class = 0;
    allocations = fake.alloc_count;
    CHECK(prepare_and_commit(&policy, &dec, &pic, &bindings) == -ENOTSUP);
    CHECK(!pic.target->decode && !pic.target->presentation && fake.alloc_count == allocations);
    dev.profile.copy_class = PASCAL_DMA_COPY_B;
    uint32_t frees = fake.free_count;
    fake.fail_allocation = fake.alloc_count + 2;
    CHECK(prepare_and_commit(&policy, &dec, &pic, &bindings) == -ENOMEM);
    CHECK(fake.free_count == frees + 1 && !pic.target->decode && !pic.target->presentation);
    fake.fail_allocation = 0;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.output == NV_OUTPUT_COPY && bindings.presentation.va != bindings.target.va);
    CHECK(pic.target->decode->spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(!pic.target->decode->spec.placement.exportable);
    CHECK(nv_layout_same_geometry(bindings.target.layout, bindings.presentation.layout));
    nv_surface_alloc linear = pic.target->presentation->spec;
    linear.placement.kind = RM_MEMORY_KIND_LOCAL;
    CHECK_RC(dec.ops->plan(&dec, &pic, &linear, nullptr, &plan));
    CHECK(plan.output == NV_OUTPUT_COPY);
    CHECK(plan.reconstruction.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(!plan.reconstruction.placement.exportable);
    CHECK(nv_layout_same_geometry(&plan.reconstruction.layout, &linear.layout));
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);

    /* Other NVIDIA GPUs share the block-linear modifier. Local VRAM cannot
     * cross this pair, so presentation uses RM system memory while the copy
     * engine rewrites the private reconstruction in block-linear layout. */
    nv_drm_device_info other_info = { .gpu_id = 2, .generic_page_kind = 6, .sector_layout = 1 };
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_OTHER_NVIDIA, &other_info, false);
    CHECK(policy.default_modifier != DRM_FORMAT_MOD_LINEAR);
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.output == NV_OUTPUT_COPY && bindings.presentation.va != bindings.target.va);
    CHECK(pic.target->presentation && pic.target->presentation->spec.placement.kind == RM_MEMORY_KIND_SYSTEM);
    CHECK(!(pic.target->presentation->spec.placement.memory_flags & RM_MEMORY_BLOCK_LINEAR));
    CHECK(pic.target->presentation->spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(pic.target->presentation->spec.layout.modifier == policy.default_modifier);
    CHECK(pic.target->decode->spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(!pic.target->decode->spec.placement.exportable);
    CHECK(nv_layout_same_geometry(bindings.target.layout, bindings.presentation.layout));
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);

    nv_presentation_init(&policy, &dev, NV_PRESENTATION_FOREIGN, nullptr, false);
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(prepare_export(&policy, pic.target));
    nv_surface_storage *published = pic.target->presentation;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.output == NV_OUTPUT_COPY && pic.target->presentation == published);
    CHECK(published->objects[0].memory->shared && bindings.presentation.va == published->objects[0].gpu.va);
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);

    /* A padded presentation stays published across private layout changes. */
    kepler_caps(&caps);
    add_engine(&caps, NV2080_ENGINE_TYPE_PPP, GF100_MSPPP);
    add_class(&caps, GF100_MSPPP);
    CHECK_RC(select_profile(&caps, &dev.profile));
    dec.ops = nv_decoder_select(NV_DECODE_CODEC_MPEG2, &dev.profile, false);
    CHECK(dec.ops);
    const nv_presentation_mode consumers[] = { NV_PRESENTATION_FOREIGN, NV_PRESENTATION_OTHER_NVIDIA };
    for (uint32_t i = 0; i < sizeof consumers / sizeof *consumers; ++i) {
        nv_presentation_init(&policy, &dev, consumers[i], nullptr, false);
        CHECK_RC(surface_create(&dev, &desc, &pic.target));
        pthread_mutex_lock(&pic.target->lock);
        CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
        CHECK(bindings.output == NV_OUTPUT_MSPPP && bindings.presentation.va != bindings.target.va);
        CHECK(pic.target->presentation->spec.placement.kind == (consumers[i] == NV_PRESENTATION_FOREIGN ?
              RM_MEMORY_KIND_SHARED : RM_MEMORY_KIND_SYSTEM));
        pthread_mutex_unlock(&pic.target->lock);
        surface_unref(pic.target);
    }
    /* The same block-linear system-memory path is produced directly by MSPPP. */
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_OTHER_NVIDIA, &other_info, false);
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.output == NV_OUTPUT_MSPPP && bindings.presentation.va != bindings.target.va);
    CHECK(pic.target->presentation->spec.placement.kind == RM_MEMORY_KIND_SYSTEM);
    CHECK(!(pic.target->presentation->spec.placement.memory_flags & RM_MEMORY_BLOCK_LINEAR));
    CHECK(pic.target->presentation->spec.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(pic.target->presentation->spec.layout.modifier == policy.default_modifier);
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_SAME_GPU, &info, false);
    CHECK_RC(surface_create(&dev, &desc, &pic.target));
    pthread_mutex_lock(&pic.target->lock);
    CHECK_RC(dec.ops->plan(&dec, &pic, &tiled, nullptr, &plan));
    CHECK(plan.output == NV_OUTPUT_MSPPP);
    CHECK(plan.reconstruction.layout.image_kind == NV_IMAGE_MSPDEC_FIELDS && !plan.reconstruction.placement.exportable);
    nv_surface_alloc bad_tiled = tiled;
    bad_tiled.layout.modifier ^= 1;
    CHECK(dec.ops->plan(&dec, &pic, &bad_tiled, nullptr, &plan) == -ENOTSUP);
    bad_tiled = tiled;
    bad_tiled.layout.planes[1].offset += 256;
    CHECK(dec.ops->plan(&dec, &pic, &bad_tiled, nullptr, &plan) == -ENOTSUP);
    CHECK_RC(prepare_export(&policy, pic.target));
    published = pic.target->presentation;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(bindings.output == NV_OUTPUT_MSPPP && bindings.presentation.va != bindings.target.va);
    CHECK(pic.target->decode->spec.layout.image_kind == NV_IMAGE_MSPDEC_FIELDS);
    CHECK(bindings.target.layout->planes[1].offset == 704 * 384);
    CHECK(bindings.target.layout->planes[1].padded_rows == 192);
    CHECK(bindings.presentation.layout->planes[1].offset == 704 * 448);
    pic.target->writer_id = 42;
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(pic.target->writer_id == 42);
    pic.coded.height = 320;
    nv_picture_update update;
    nv_surface_storage *original = pic.target->decode;
    CHECK_RC(nv_prepare_picture_locked(&policy, &dec, &pic, &bindings, &update));
    CHECK(update.target.decode != original && update.target.presentation == published);
    nv_finish_picture_locked(&update, false);
    CHECK(pic.target->writer_id == 42 && pic.target->decode == original);
    CHECK(pic.target->presentation == published);
    CHECK_RC(prepare_and_commit(&policy, &dec, &pic, &bindings));
    CHECK(!pic.target->writer_id && pic.target->presentation == published);
    CHECK(bindings.target.layout->planes[1].offset == 704 * 320);
    CHECK(pic.target->decode != published && pic.target->decode->refs == 1 && published->refs == 1);
    /* An unpresented private image needs a converter before first export. */
    pic.target->presentation = nullptr;
    surface_storage_unref(published);
    CHECK(prepare_export(&policy, pic.target) == -ENOTSUP);
    CHECK(!pic.target->presentation);
    pthread_mutex_unlock(&pic.target->lock);
    surface_unref(pic.target);
    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_444_plans(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    blackwell_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    nv_decoder dec = {
        .dev = &dev,
        .ops = nv_decoder_select(NV_DECODE_CODEC_HEVC, &dev.profile, false),
    };
    CHECK(dec.ops);
    nv_drm_device_info info = { .gpu_id = dev.card.gpu_id };
    dec.drm_info = info;
    dec.have_drm_info = true;
    nv_presentation_policy policy;
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_SAME_GPU, &info, false);
    CHECK(policy.default_modifier != DRM_FORMAT_MOD_LINEAR);

    const struct {
        uint32_t semiplanar;
        uint32_t planar;
        uint8_t depth;
    } formats[] = {
        { DRM_FORMAT_NV24, DRM_FORMAT_YUV444, 8 },
        { DRM_FORMAT_P410, DRM_FORMAT_S416, 10 },
        { DRM_FORMAT_P412, DRM_FORMAT_S416, 12 },
    };
    for (uint32_t i = 0; i < sizeof formats / sizeof *formats; ++i) {
        nv_surface_desc desc = {
            .width = 640,
            .height = 360,
            .fourcc = formats[i].semiplanar,
            .usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE | NV_SURFACE_USAGE_EXPORT,
        };
        nv_picture_hevc pic = {0};
        pic.base.coded = (nv_dimensions){ 640, 360 };
        pic.chroma_format_idc = 3;
        pic.bit_depth = formats[i].depth;

        /* A matching semiplanar surface decodes directly into presentation. */
        nv_surface *surface = nullptr;
        CHECK_RC(surface_create(&dev, &desc, &surface));
        pic.base.target = surface;
        pthread_mutex_lock(&surface->lock);
        nv_picture_plan plan;
        CHECK_RC(nv_surface_plan_decode(&policy, &dec, &pic.base, &plan));
        CHECK(plan.output == NV_OUTPUT_DIRECT && plan.target.decode_action == NV_STORAGE_SHARE);
        CHECK(plan.target.reconstruction.layout.fourcc == formats[i].semiplanar);
        CHECK(plan.target.reconstruction.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
        nv_bindings bindings;
        nv_picture_update update;
        CHECK_RC(nv_prepare_picture_locked(&policy, &dec, &pic.base, &bindings, &update));
        CHECK(bindings.output == NV_OUTPUT_DIRECT);
        CHECK(bindings.presentation.va == bindings.target.va);
        CHECK(bindings.target.layout->fourcc == formats[i].semiplanar);
        CHECK(bindings.target.layout->planes[0].pitch * 2u ==
              bindings.target.layout->planes[1].pitch);
        nv_finish_picture_locked(&update, true);
        CHECK(surface->decode == surface->presentation && surface->decode->refs == 2);
        CHECK_RC(prepare_export(&policy, surface));
        pthread_mutex_unlock(&surface->lock);
        surface_unref(surface);

        /* The planar VA surface keeps a private semiplanar reconstruction. */
        desc.fourcc = formats[i].planar;
        CHECK_RC(surface_create(&dev, &desc, &surface));
        pic.base.target = surface;
        pthread_mutex_lock(&surface->lock);
        CHECK_RC(nv_surface_plan_decode(&policy, &dec, &pic.base, &plan));
        CHECK(plan.output == NV_OUTPUT_COPY);
        CHECK(plan.target.reconstruction.layout.fourcc == formats[i].semiplanar);
        CHECK(plan.target.reconstruction.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
        CHECK(plan.target.presentation.layout.fourcc == formats[i].planar);
        CHECK(plan.target.presentation.layout.image_kind == NV_IMAGE_LINEAR);
        CHECK(plan.target.decode_action == NV_STORAGE_ALLOCATE);
        pthread_mutex_unlock(&surface->lock);
        surface_unref(surface);
    }

    /* Odd heights still share reference geometry between planar and native
     * semiplanar 4:4:4 surfaces. */
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_SAME_GPU, &info, false);
    nv_surface_desc odd_desc = {
        .width = 640,
        .height = 258,
        .fourcc = DRM_FORMAT_YUV444,
        .usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_REFERENCE | NV_SURFACE_USAGE_EXPORT,
    };
    nv_picture_hevc odd = {0};
    odd.base.coded = (nv_dimensions){ 640, 258 };
    odd.chroma_format_idc = 3;
    odd.bit_depth = 8;
    nv_surface *planar_odd = nullptr, *semiplanar_odd = nullptr;
    CHECK_RC(surface_create(&dev, &odd_desc, &planar_odd));
    odd.base.target = planar_odd;
    pthread_mutex_lock(&planar_odd->lock);
    nv_picture_plan planar_plan;
    CHECK_RC(nv_surface_plan_decode(&policy, &dec, &odd.base, &planar_plan));
    CHECK(planar_plan.target.reconstruction.layout.planes[0].padded_rows == 320);
    CHECK(planar_plan.target.reconstruction.layout.height == 258);
    pthread_mutex_unlock(&planar_odd->lock);
    odd_desc.fourcc = DRM_FORMAT_NV24;
    CHECK_RC(surface_create(&dev, &odd_desc, &semiplanar_odd));
    odd.base.target = semiplanar_odd;
    pthread_mutex_lock(&semiplanar_odd->lock);
    nv_picture_plan semiplanar_plan;
    CHECK_RC(nv_surface_plan_decode(&policy, &dec, &odd.base, &semiplanar_plan));
    CHECK(semiplanar_plan.output == NV_OUTPUT_DIRECT);
    CHECK(!nv_layout_same_geometry(&planar_plan.target.presentation.layout, &planar_plan.target.reconstruction.layout));
    CHECK(nv_layout_same_geometry(&planar_plan.target.reconstruction.layout, &semiplanar_plan.target.reconstruction.layout));
    odd.base.refs[0] = planar_odd;
    planar_odd->coded_width = odd.base.coded.width;
    planar_odd->coded_height = odd.base.coded.height;
    CHECK(dec.ops->reference_compatible(odd.base.coded, &semiplanar_plan.target.reconstruction, odd.base.coded,
                                        &planar_plan.target.reconstruction));
    pthread_mutex_unlock(&semiplanar_odd->lock);
    surface_unref(semiplanar_odd);
    surface_unref(planar_odd);

    /* Linear semiplanar presentation uses the copy fallback, not direct decode. */
    nv_presentation_init(&policy, &dev, NV_PRESENTATION_FOREIGN, nullptr, false);
    nv_surface_desc linear_desc = {
        .width = 640,
        .height = 360,
        .fourcc = DRM_FORMAT_NV24,
        .usage = NV_SURFACE_USAGE_DECODE | NV_SURFACE_USAGE_EXPORT,
    };
    nv_picture_hevc pic = {0};
    pic.base.coded = (nv_dimensions){ 640, 360 };
    pic.chroma_format_idc = 3;
    pic.bit_depth = 8;
    nv_surface *surface = nullptr;
    CHECK_RC(surface_create(&dev, &linear_desc, &surface));
    pic.base.target = surface;
    pthread_mutex_lock(&surface->lock);
    nv_picture_plan plan;
    CHECK_RC(nv_surface_plan_decode(&policy, &dec, &pic.base, &plan));
    CHECK(plan.output == NV_OUTPUT_COPY);
    CHECK(plan.target.reconstruction.layout.fourcc == DRM_FORMAT_NV24);
    CHECK(plan.target.reconstruction.layout.image_kind == NV_IMAGE_BLOCK_LINEAR);
    CHECK(plan.target.presentation.layout.fourcc == DRM_FORMAT_NV24);
    CHECK(plan.target.presentation.layout.image_kind == NV_IMAGE_LINEAR);
    pthread_mutex_unlock(&surface->lock);
    surface_unref(surface);

    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_decoder_reserve(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    nv_decoder dec = { .dev = &dev };

    nv_decoder_input *first = nv_input_pool_acquire(&dec.input_pool, &dev, 0x2000);
    CHECK(first && first->memory && first->cpu.ptr && first->gpu.va);
    CHECK(first->size == 0x10000);
    memset(first->cpu.ptr, 0x5a, 0x2000);
    nv_decoder_input *second = nv_input_pool_acquire(&dec.input_pool, &dev, 0x2000);
    CHECK(second && second != first && second->gpu.va != first->gpu.va);

    /* Released inputs are reused without remapping or clearing their contents. */
    nv_decoder_input_release(first);
    CHECK(dec.input_pool.idle == first);
    uint32_t maps = fake.map_dma_count;
    nv_decoder_input *reused = nv_input_pool_acquire(&dec.input_pool, &dev, 0x2000);
    CHECK(reused == first && fake.map_dma_count == maps);
    CHECK(((uint8_t *)reused->cpu.ptr)[0] == 0x5a);

    /* A failed growth leaves existing idle mappings intact. */
    nv_decoder_input_release(reused);
    fake.fail_allocation = fake.alloc_count + 1;
    CHECK(nv_input_pool_acquire(&dec.input_pool, &dev, 0x20000) == nullptr);
    fake.fail_allocation = 0;
    CHECK(dec.input_pool.idle == first);
    CHECK(nv_input_pool_acquire(&dec.input_pool, &dev, 0x2000) == first);
    nv_decoder_input_release(first);

    fake.fail_map_cpu = fake.map_cpu_count + 1;
    CHECK(nv_input_pool_acquire(&dec.input_pool, &dev, 0x20000) == nullptr);
    fake.fail_map_cpu = 0;
    CHECK(dec.input_pool.idle == first);
    fake.fail_map_dma = fake.map_dma_count + 1;
    CHECK(nv_input_pool_acquire(&dec.input_pool, &dev, 0x20000) == nullptr);
    fake.fail_map_dma = 0;
    CHECK(dec.input_pool.idle == first);

    nv_decoder_input *large = nv_input_pool_acquire(&dec.input_pool, &dev, 0x20000);
    CHECK(large && large->size == 0x20000 && large != first);
    nv_decoder_input_release(large);
    nv_decoder_input_release(second);

    CHECK_RC(nv_decoder_reserve_aux(&dec, 0x4000));
    CHECK(dec.aux && dec.aux->gpu.va && dec.aux->size == 0x10000);
    nv_decoder_aux *old_aux = dec.aux;
    uint32_t frees, unmaps;

    fake.fail_allocation = fake.alloc_count + 1;
    CHECK(nv_decoder_reserve_aux(&dec, 0x20000) == -ENOMEM);
    fake.fail_allocation = 0;
    CHECK(dec.aux == old_aux && dec.aux->gpu.va && dec.aux->size == 0x10000);

    frees = fake.free_count;
    fake.fail_map_dma = fake.map_dma_count + 1;
    CHECK(nv_decoder_reserve_aux(&dec, 0x20000) == -ENOMEM);
    fake.fail_map_dma = 0;
    CHECK(dec.aux == old_aux && fake.free_count == frees + 1);

    unmaps = fake.unmap_dma_count;
    CHECK_RC(nv_decoder_reserve_aux(&dec, 0x20000));
    CHECK(dec.aux != old_aux && dec.aux->gpu.va && dec.aux->size == 0x20000);
    CHECK(fake.unmap_dma_count == unmaps + 1);

    /* A job pin keeps the old aux allocation alive across growth. */
    nv_job *aux_job = nv_job_create();
    CHECK(aux_job);
    nv_decoder_aux_pin(&dec, aux_job);
    nv_decoder_aux *pinned = dec.aux;
    CHECK(aux_job->aux == pinned);
    CHECK(!nv_decoder_state_tail(&dec));
    nv_decoder_state_tail_set(&dec, aux_job);
    CHECK(nv_decoder_state_tail(&dec) == aux_job);
    unmaps = fake.unmap_dma_count;
    CHECK_RC(nv_decoder_reserve_aux(&dec, 0x40000));
    CHECK(dec.aux != pinned && dec.aux->size == 0x40000);
    CHECK(pinned->gpu.va && fake.unmap_dma_count == unmaps);
    nv_decoder_state_tail_clear(&dec, aux_job);
    CHECK(!nv_decoder_state_tail(&dec));
    nv_job_unref(aux_job);
    CHECK(fake.unmap_dma_count == unmaps + 1);

    nv_surface ref = {0};
    nv_picture pic = { .coded = { 320, 240 } };
    CHECK(!nv_decoder_aux_growth_blocked(&dec, &pic, 0x80000));
    CHECK(!nv_decoder_aux_growth_blocked(&dec, &pic, 0x40000));
    pic.part = NV_SECOND_FIELD;
    CHECK(nv_decoder_aux_growth_blocked(&dec, &pic, 0x80000));
    CHECK(!nv_decoder_aux_growth_blocked(&dec, &pic, 0x40000));
    pic.part = NV_FRAME;
    pic.refs[7] = &ref;
    CHECK(nv_decoder_aux_growth_blocked(&dec, &pic, 0x80000));
    CHECK(!nv_decoder_aux_growth_blocked(&dec, &pic, 0x40000));

    nv_decoder_release(&dec);
    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_mapping_moves(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));

    /* Moving a decoder's mappings must keep the VA-space list linked. */
    nv_decoder dec = { .dev = &dev };
    nv_decoder_input *input = nv_input_pool_acquire(&dec.input_pool, &dev, 0x2000);
    CHECK(input);
    CHECK_RC(nv_decoder_reserve_aux(&dec, 0x2000));
    rm_memory *live_memory = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_LOCAL, 0x1000, 0x1000,
                             0, &live_memory));
    rm_gpu_mapping live = {0};
    CHECK_RC(rm_memory_gpu_map(&dev, (rm_region){
                                  .memory = live_memory, .offset = 0,
                                  .size = 0x1000,
                              }, 0, &live));
    CHECK(dev.va_space->mappings == &live);

    uint32_t unmaps = fake.unmap_dma_count;
    nv_decoder_input_release(input);
    nv_decoder_release(&dec);
    CHECK(dev.va_space->mappings == &live);
    CHECK(!live.prev && !live.next);
    rm_memory_gpu_unmap(&dev, &live);
    CHECK(!dev.va_space->mappings);
    CHECK(fake.unmap_dma_count == unmaps + 3);
    rm_memory_unref(live_memory);

    /* Detaching and quarantining move both decoder mappings intact. */
    nv_decoder held = { .dev = &dev };
    nv_decoder_input *held_input = nv_input_pool_acquire(&held.input_pool, &dev, 0x2000);
    CHECK(held_input);
    CHECK_RC(nv_decoder_reserve_aux(&held, 0x2000));
    nv_decoder_guard first = {0};
    nv_decoder_guard second = {0};
    nv_decoder_detach(&held, &first);
    nv_decoder_input_detach(held_input, &first.gpu, &first.cpu, &first.memory);
    CHECK(!held.aux && first.aux && first.aux->gpu.va && first.gpu.va && first.memory);
    CHECK(dev.va_space->mappings == &first.aux->gpu);
    CHECK(first.aux->gpu.next == &first.gpu && first.gpu.prev == &first.aux->gpu);

    nv_decoder_guard_move(&second, &first);
    CHECK(!first.dev && !first.aux && !first.gpu.va);
    CHECK(second.dev == &dev);
    CHECK(dev.va_space->mappings == &second.aux->gpu);
    CHECK(second.aux->gpu.next == &second.gpu && second.gpu.prev == &second.aux->gpu);
    unmaps = fake.unmap_dma_count;
    nv_decoder_guard_release(&second);
    CHECK(!dev.va_space->mappings);
    CHECK(fake.unmap_dma_count == unmaps + 2);

    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_abandoned_cleanup(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    rm_memory *memory = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_LOCAL, 0x1000, 0x1000,
                             0, &memory));
    rm_gpu_mapping map = {0};
    CHECK_RC(rm_memory_gpu_map(&dev, (rm_region){
                                  .memory = memory, .offset = 0, .size = 0x1000,
                              }, 0, &map));
    rm_semaphore *semaphore = nullptr;
    CHECK_RC(rm_semaphore_create(&semaphore, &dev, 4));

    rm_disconnect(&dev);
    CHECK(dev.abandoned && dev.client == 0 && dev.va_space == nullptr);
    uint32_t frees = fake.free_count;
    uint32_t unmaps = fake.unmap_dma_count;
    rm_memory_gpu_unmap(&dev, &map);
    CHECK(map.va == 0);
    rm_semaphore_destroy(semaphore);
    rm_memory_unref(memory);
    CHECK(fake.free_count == frees && fake.unmap_dma_count == unmaps);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_decoder_cancel(void)
{
    static const nv_decoder_ops fake_ops = {
        .name = "fake",
        .close = nv_decoder_release,
    };
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    dev.backend.channel = rm_channel_ops_select(AMPERE_CHANNEL_GPFIFO_A);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    CHECK_RC(rm_error_context_create(&dev, &dev.error));
    nv_channel_desc desc = { .engine_type = NV2080_ENGINE_TYPE_NVDEC0 };
    nv_channel *ch = nullptr;
    CHECK_RC(channel_create(&ch, &dev, &desc));
    rm_semaphore *done = nullptr;
    CHECK_RC(rm_semaphore_create(&done, &dev, 1));
    nv_decoder dec = {
        .ops = &fake_ops,
        .dev = &dev,
        .opened = true,
        .channel = ch,
        .done = done,
    };
    nv_channel *queued[] = { ch };
    CHECK(nv_decoder_cancel(&dec, queued, 1));
    CHECK(dec.failed && !dec.opened && !dec.quarantined);
    CHECK(!dec.channel && !dec.done);
    CHECK(fake.have_stop && fake.last_stop.bImmediate == NV_TRUE);
    rm_error_context_destroy(dev.error);
    rm_va_space_destroy(dev.va_space);

    /* A failed stop keeps the channel and semaphore alive for quarantine. */
    fake_reset();
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    CHECK_RC(rm_error_context_create(&dev, &dev.error));
    ch = nullptr;
    done = nullptr;
    CHECK_RC(channel_create(&ch, &dev, &desc));
    CHECK_RC(rm_semaphore_create(&done, &dev, 1));
    dec = (nv_decoder){
        .ops = &fake_ops,
        .dev = &dev,
        .opened = true,
        .channel = ch,
        .done = done,
    };
    fake.stop_result = -EIO;
    queued[0] = ch;
    CHECK(!nv_decoder_cancel(&dec, queued, 1));
    CHECK(dec.failed && dec.opened && dec.quarantined);
    CHECK(!dec.channel && !dec.done);
    CHECK(dec.guard.channel == ch && dec.guard.done == done);
    rm_disconnect(&dev);
    uint32_t frees = fake.free_count;
    uint32_t unmaps = fake.unmap_dma_count;
    nv_decoder_guard_release(&dec.guard);
    CHECK(fake.free_count == frees && fake.unmap_dma_count == unmaps);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_channel(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    dev.backend.channel = rm_channel_ops_select(AMPERE_CHANNEL_GPFIFO_A);
    CHECK(dev.backend.channel != nullptr);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    CHECK_RC(rm_error_context_create(&dev, &dev.error));

    nv_channel_desc desc = { .engine_type = NV2080_ENGINE_TYPE_NVDEC0 };
    nv_channel *ch = nullptr;
    CHECK_RC(channel_create(&ch, &dev, &desc));
    CHECK(ch && ch->object.handle != 0 && ch->usermode.handle != 0);
    CHECK(fake.have_channel_flags && (fake.channel_flags & (1u << 27)));
    CHECK(ch->userd_memory && ch->userd_owned && ch->userd_mapped);
    CHECK(ch->gpput != nullptr && ch->doorbell != nullptr && ch->token == 0x55);
    CHECK(ch->pb_va != 0 && ch->ring_va == ch->pb_va + 0x1000);
    CHECK(fake_saw_class(NV50_MEMORY_VIRTUAL));
    CHECK(fake_saw_class(VOLTA_USERMODE_A));
    CHECK(fake_saw_class(AMPERE_CHANNEL_GPFIFO_A));
    CHECK(fake_saw_class(NV01_MEMORY_LOCAL_USER));

    uint32_t words[] = { 0x12345678u, 0xabcdef01u };
    CHECK_RC(channel_submit(ch, words, 2));
    CHECK(ch->put == 1 && *ch->gpput == 1);
    CHECK(ch->doorbell[0] == 0x55);
    uint32_t *slot = (uint32_t *)((char *)ch->pb_cpu.ptr + 0x2000);
    CHECK(slot[0] == words[0] && slot[1] == words[1]);
    uint32_t *ring = (uint32_t *)((char *)ch->pb_cpu.ptr + 0x1000);
    CHECK(ring[0] == ((uint32_t)(ch->pb_va + 0x2000) & ~3u));
    CHECK((ring[1] >> 10) == 2);
    CHECK(channel_submit(ch, nullptr, 0) == -EINVAL);
    uint32_t too_many[129] = {0};
    CHECK(channel_submit(ch, too_many, 129) == -EINVAL);

    rm_semaphore *semaphore = nullptr;
    CHECK_RC(rm_semaphore_create(&semaphore, &dev, 8));
    uint64_t sem_va = 0;
    CHECK_RC(rm_semaphore_address(semaphore, 2, &sem_va));
    CHECK_RC(channel_signal(ch, 0, NV_SEM_METHOD_CA6F, semaphore, 2, 5));
    CHECK(ch->put == 2 && *ch->gpput == 2);
    slot = (uint32_t *)((char *)ch->pb_cpu.ptr + 0x2200);
    CHECK(slot[0] == pb_inc(0, NVCA6F_SEM_ADDR_LO, 5));
    CHECK(slot[1] == (uint32_t)sem_va &&
          slot[2] == (uint32_t)(sem_va >> 32) &&
          slot[3] == 5 && slot[4] == 0);
    CHECK(slot[5] == DRF_DEF(CA6F, _SEM_EXECUTE, _OPERATION, _RELEASE));
    CHECK_RC(channel_submit_with_release(ch, words, 2, 2,
                                         NV_SEM_METHOD_VIDEO,
                                         semaphore, 3, 8));
    CHECK(ch->put == 3);

    rm_memory *dummy = nullptr;
    CHECK_RC(rm_memory_alloc(&dev, RM_MEMORY_KIND_LOCAL, 0x1000, 0x1000, 0,
                             &dummy));
    rm_gpu_mapping deferred = {0};
    CHECK_RC(rm_memory_gpu_map(&dev, (rm_region){
                                  .memory = dummy, .offset = 0, .size = 0x1000,
                              }, RM_GPU_MAP_DEFER_TLB, &deferred));
    CHECK(dev.va_space->tlb_needs_flush);
    uint32_t invalidates = fake.invalidate_count;
    CHECK_RC(channel_submit(ch, words, 2));
    CHECK(fake.invalidate_count == invalidates + 1);
    CHECK(!dev.va_space->tlb_needs_flush && !deferred.tlb_pending);
    rm_memory_gpu_unmap(&dev, &deferred);
    rm_memory_unref(dummy);
    invalidates = fake.invalidate_count;
    CHECK_RC(channel_invalidate_tlb(ch, 0, 0));
    CHECK(fake.invalidate_count == invalidates + 1);

    CHECK(channel_stop(nullptr, true) == -EINVAL);
    fake.stop_result = -EIO;
    CHECK(channel_stop(ch, true) == -EIO);
    CHECK(fake.stop_count == 1 && fake.have_stop &&
          fake.last_stop.bImmediate == NV_TRUE);
    fake.stop_result = 0;
    CHECK_RC(channel_stop(ch, false));
    CHECK(fake.stop_count == 2 && fake.last_stop.bImmediate == NV_FALSE);

    nv_engine engine = {0};
    uint32_t before_put = ch->put;
    CHECK_RC(channel_set_engine(ch, 2, NVC9B0_VIDEO_DECODER, nullptr, 0,
                                &engine));
    CHECK(engine.valid && engine.class_id == 0xabc &&
          engine.engine_id == 0xdef && engine.class_engine_id == 0x1234);
    CHECK(engine.subch == 2 && ch->engines[2].valid);
    CHECK(ch->put == before_put + 1);
    slot = (uint32_t *)((char *)ch->pb_cpu.ptr + 0x2000 +
                        (size_t)before_put * 0x200);
    CHECK(slot[0] == pb_inc(2, NVCA6F_SET_OBJECT, 1));
    CHECK(slot[1] == 0x1234);

    uint32_t frees = fake.free_count;
    CHECK_RC(channel_destroy(ch));
    CHECK(fake.free_count > frees);
    rm_semaphore_destroy(semaphore);
    rm_error_context_destroy(dev.error);
    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);

    /* Non-doorbell Pascal path uses the legacy channel layout and maps the
     * FIFO object itself as USERD. */
    fake_reset();
    pascal_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    dev = (rm_device){0};
    fake_device_init(&dev, &profile);
    dev.driver.major = 580;
    dev.backend.channel = rm_channel_ops_select(PASCAL_CHANNEL_GPFIFO_A);
    CHECK(dev.backend.channel != nullptr);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    CHECK_RC(rm_error_context_create(&dev, &dev.error));
    nv_channel_desc pdesc = {0};
    ch = nullptr;
    CHECK_RC(channel_create(&ch, &dev, &pdesc));
    CHECK(ch->object.handle != 0 && ch->usermode.handle == 0);
    CHECK(fake.have_channel_flags && (fake.channel_flags & (1u << 27)));
    CHECK(!ch->userd_owned && ch->userd_mapped && ch->gpput != nullptr);
    CHECK(ch->doorbell == nullptr);
    CHECK(fake_saw_class(PASCAL_CHANNEL_GPFIFO_A));
    CHECK_RC(channel_submit(ch, words, 2));
    CHECK(ch->put == 1 && *ch->gpput == 1);
    CHECK_RC(channel_destroy(ch));
    rm_error_context_destroy(dev.error);
    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static int32_t test_channel_ring(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    dev.backend.channel = rm_channel_ops_select(AMPERE_CHANNEL_GPFIFO_A);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    CHECK_RC(rm_error_context_create(&dev, &dev.error));
    nv_channel_desc desc = { .engine_type = NV2080_ENGINE_TYPE_NVDEC0 };
    nv_channel *ch = nullptr;
    CHECK_RC(channel_create(&ch, &dev, &desc));
    rm_semaphore *sem = nullptr;
    CHECK_RC(rm_semaphore_create(&sem, &dev, 1));
    uint32_t words[] = { 0x12345678u, 0xabcdef01u };

    /* Fence-less setup entries are reclaimed once a following fenced entry
     * completes. */
    for (uint32_t i = 0; i < 3; ++i) {
        CHECK_RC(channel_submit(ch, words, 2));
    }
    CHECK_RC(channel_submit_with_point(ch, words, 2, sem, 0, 1));
    CHECK(ch->pending == 4 && ch->ring_get == 0 && ch->put == 4);
    channel_reap(ch);
    CHECK(ch->pending == 4);
    CHECK_RC(rm_semaphore_write(sem, 0, 1));
    channel_reap(ch);
    CHECK(ch->pending == 0 && ch->ring_get == 4 && ch->put == 4);

    /* Fill the ring with pending entries and verify backpressure. */
    uint32_t entries = ch->ring_entries;
    for (uint32_t i = 0; i + 1 < entries; ++i) {
        CHECK_RC(channel_submit_with_point(ch, words, 2, sem, 0, i + 2));
    }
    CHECK(ch->pending == entries - 1);
    uint32_t put = ch->put;
    nv_channel_reservation reservation = {0};
    CHECK(channel_reserve(ch, &reservation) == -EAGAIN);
    CHECK(!reservation.active);
    CHECK(channel_submit_with_point(ch, words, 2, sem, 0, entries + 1) == -EAGAIN);
    CHECK(ch->put == put && ch->pending == entries - 1);

    /* Completing one entry frees one slot. */
    CHECK_RC(rm_semaphore_write(sem, 0, 2));
    channel_reap(ch);
    CHECK(ch->pending == entries - 2 && ch->ring_get == (4 + 1) % entries);
    CHECK_RC(channel_reserve(ch, &reservation));
    CHECK(reservation.active && ch->reserved == 1);
    CHECK_RC(channel_submit_reserved_with_point(ch, &reservation, words, 2, sem, 0, entries + 1));
    CHECK(!reservation.active);
    CHECK(ch->pending == entries - 1 && ch->reserved == 0 && ch->put == (put + 1) % entries);

    /* Completing all entries drains the ring, including reserved capacity. */
    CHECK_RC(rm_semaphore_write(sem, 0, entries + 1));
    channel_reap(ch);
    CHECK(ch->pending == 0 && ch->ring_get == ch->put);
    CHECK_RC(channel_reserve(ch, &reservation));
    channel_reservation_cancel(&reservation);
    CHECK(!reservation.active && ch->reserved == 0);
    CHECK(channel_reserve_wait(ch, &reservation, 0) == 0);
    channel_reservation_cancel(&reservation);

    CHECK_RC(channel_destroy(ch));
    rm_semaphore_destroy(sem);
    rm_error_context_destroy(dev.error);
    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

typedef struct storage_race {
    nv_job_registry *registry;
    nv_job *job;
    pthread_barrier_t *start;
    int32_t result;
} storage_race;

static void *reserve_concurrently(void *data)
{
    storage_race *race = data;
    pthread_barrier_wait(race->start);
    race->result = nv_job_reserve_storage(race->registry, race->job, nullptr);
    return nullptr;
}

/* Two contexts read each other's destination. Only one can
 * reserve the pair, even when collected in opposite order. */
static int32_t check_competing_submissions(nv_job_registry *registry)
{
    nv_surface_storage storage[2] = { { .refs = 1 }, { .refs = 1 } };
    nv_va_context contexts[2] = {0};
    storage_race race[2];
    pthread_t threads[2];
    pthread_barrier_t start;
    CHECK_RC(pthread_barrier_init(&start, nullptr, 2));
    for (uint32_t i = 0; i < 2; ++i) {
        nv_job *job = nv_job_create();
        CHECK(job);
        job->ctx = &contexts[i];
        CHECK_RC(nv_job_add_storage(job, &storage[i], NV_DECODE_WRITE));
        CHECK_RC(nv_job_add_storage(job, &storage[1 - i], NV_DECODE_READ));
        race[i] = (storage_race){ .registry = registry, .job = job, .start = &start };
        CHECK_RC(pthread_create(&threads[i], nullptr, reserve_concurrently, &race[i]));
    }
    CHECK_RC(pthread_join(threads[0], nullptr));
    CHECK_RC(pthread_join(threads[1], nullptr));
    CHECK_RC(pthread_barrier_destroy(&start));
    uint32_t winner = race[0].result == 0 ? 0 : 1;
    CHECK(race[winner].result == 0 && race[1 - winner].result == -EBUSY);
    for (uint32_t i = 0; i < 2; ++i) {
        CHECK(storage[i].accesses && storage[i].accesses->job == race[winner].job);
        CHECK(!storage[i].accesses->next);
    }
    nv_job_unref(race[winner].job);
    CHECK_RC(nv_job_reserve_storage(registry, race[1 - winner].job, nullptr));
    nv_job_unref(race[1 - winner].job);
    CHECK(!storage[0].accesses && !storage[1].accesses);
    return 0;
}

static int32_t check_storage_access(nv_job_registry *registry, rm_semaphore *sem)
{
    /* Storage reservations compare pinned contexts, independent of public IDs. */
    nv_va_context a = {0}, b = {0}, c = {0};
    nv_surface_storage shared = { .refs = 1 };
    nv_job *reader_a = nv_job_create(), *reader_b = nv_job_create(), *writer = nv_job_create();
    CHECK(reader_a && reader_b && writer);
    reader_a->ctx = &a;
    reader_b->ctx = &b;
    writer->ctx = &c;
    CHECK(!nv_job_add_storage(reader_a, &shared, NV_DECODE_READ));
    CHECK(!nv_job_add_storage(reader_b, &shared, NV_DECODE_READ));
    CHECK(!nv_job_add_storage(writer, &shared, NV_DECODE_READ));
    CHECK(!nv_job_add_storage(writer, &shared, NV_DECODE_WRITE));
    CHECK(shared.refs == 4 && writer->storage_count == 1);
    CHECK(!nv_job_reserve_storage(registry, reader_a, nullptr));
    CHECK(!nv_job_reserve_storage(registry, reader_b, nullptr));
    CHECK(nv_job_reserve_storage(registry, writer, nullptr) == -EBUSY);
    nv_job_release_storage(reader_a);
    CHECK(nv_job_reserve_storage(registry, writer, nullptr) == -EBUSY);
    nv_job_release_storage(reader_b);
    CHECK(!nv_job_reserve_storage(registry, writer, nullptr));
    CHECK(nv_job_reserve_storage(registry, reader_a, nullptr) == -EBUSY);
    CHECK(!nv_job_add_storage(reader_b, &shared, NV_PRESENT_WRITE));
    CHECK(nv_job_reserve_storage(registry, reader_b, nullptr) == -EBUSY);
    nv_job_release_storage(writer);

    /* Decode FIFO ordering covers subsequent reads and writes. Presentation
     * reads on another engine still block an overwrite without completion. */
    writer->ctx = &a;
    CHECK(!nv_job_reserve_storage(registry, reader_a, nullptr));
    CHECK(!nv_job_reserve_storage(registry, writer, nullptr));
    nv_job_release_storage(writer);
    nv_job_release_storage(reader_a);
    CHECK_RC(nv_job_add_storage(reader_a, &shared, NV_DECODE_WRITE | NV_PRESENT_READ));
    CHECK_RC(nv_fence_assign(&reader_a->completion, sem, 1, 4));
    CHECK(!nv_job_reserve_storage(registry, reader_a, nullptr));
    nv_job *blocker = nullptr;
    CHECK(nv_job_reserve_storage(registry, writer, &blocker) == -EAGAIN);
    CHECK(blocker == reader_a && !writer->storage_registry);
    CHECK_RC(rm_semaphore_write(sem, 1, 4));
    CHECK_RC(nv_fence_wait(&blocker->completion, 0));
    nv_job_unref(blocker);
    CHECK_RC(nv_job_reserve_storage(registry, writer, nullptr));
    nv_job_release_storage(reader_a);
    /* Abandon an unregistered submission with the reservation still held. */
    nv_job_unref(writer);
    nv_job_unref(reader_b);
    nv_job_unref(reader_a);
    CHECK(shared.refs == 1 && !shared.accesses);
    return 0;
}

static int32_t test_surface_fences_and_jobs(void)
{
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    rm_semaphore *sem = nullptr;
    CHECK_RC(rm_semaphore_create(&sem, &dev, 2));

    nv_fence decode = {0}, presentation = {0};
    CHECK_RC(nv_fence_assign(&decode, sem, 0, 3));
    CHECK_RC(nv_fence_assign(&presentation, sem, 1, 4));
    nv_surface_storage dec = {0}, disp = {0}, pres = {0};
    nv_surface surface = {
        .decode = &dec,
        .display = &disp,
        .presentation = &pres,
        .lock = PTHREAD_MUTEX_INITIALIZER,
    };
    surface_set_write_fences(&surface, &decode, &decode, &presentation);
    CHECK(dec.last_write.slot == 0 && dec.last_write.value == 3);
    CHECK(disp.last_write.slot == 0 && disp.last_write.value == 3);
    CHECK(pres.last_write.slot == 1 && pres.last_write.value == 4);

    /* When presentation aliases decode, the last writer's fence wins. */
    nv_fence_clear(&disp.last_write);
    surface.display = nullptr;
    surface.presentation = &dec;
    surface_set_write_fences(&surface, &decode, nullptr, &presentation);
    CHECK(dec.last_write.slot == 1 && dec.last_write.value == 4);
    CHECK(!nv_fence_valid(&disp.last_write));
    nv_fence_clear(&dec.last_write);
    nv_fence_clear(&disp.last_write);
    nv_fence_clear(&pres.last_write);
    nv_fence_clear(&decode);
    nv_fence_clear(&presentation);
    pthread_mutex_destroy(&surface.lock);

    nv_job_registry registry = {0};
    nv_job_registry_init(&registry);
    CHECK_RC(check_storage_access(&registry, sem));
    CHECK_RC(check_competing_submissions(&registry));
    rm_semaphore_destroy(sem);
    nv_job *job = nv_job_create();
    CHECK(job != nullptr);
    uint64_t id = nv_job_registry_add(&registry, job);
    CHECK(id != 0 && job->id == id);
    nv_job *got = nv_job_registry_get(&registry, id);
    CHECK(got == job);
    CHECK(nv_job_registry_remove(&registry, job));
    CHECK(!nv_job_registry_remove(&registry, job));
    CHECK(nv_job_registry_get(&registry, id) == nullptr);
    nv_job_unref(got);
    nv_job_unref(job);
    nv_job_registry_fini(&registry);
    rm_error_context_destroy(dev.error);
    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

static uint32_t batch_value(const nv_cmd_writer *writer, uint32_t method)
{
    size_t i = 0;
    while (i < writer->count) {
        uint32_t header = writer->words[i];
        CHECK((header >> 29) == NVC46F_DMA_INCR_OPCODE_VALUE);
        uint32_t count = (header >> 16) & 0x1fffu;
        uint32_t packet_method = (header & 0x1fffu) << 2;
        CHECK(i + 1 + count <= writer->count);
        if (packet_method == method && count >= 1)
            return writer->words[i + 1];
        i += 1 + count;
    }
    return 0;
}

static int32_t test_mspdec_batches(void)
{
    /* Reconstruction and presentation wait on the previous stage's completion
     * slot on the GPU; parsing starts immediately. */
    fake_reset();
    rm_capabilities caps = {0};
    rm_profile profile = {0};
    ampere_caps(&caps);
    CHECK_RC(select_profile(&caps, &profile));
    rm_device dev = {0};
    fake_device_init(&dev, &profile);
    CHECK_RC(rm_va_space_create(&dev, &dev.va_space));
    rm_semaphore *done = nullptr;
    CHECK_RC(rm_semaphore_create(&done, &dev, 3));
    uint64_t slots[2] = {0};
    CHECK_RC(rm_semaphore_address(done, 0, &slots[0]));
    CHECK_RC(rm_semaphore_address(done, 1, &slots[1]));

    const rm_channel_ops ops = {
        .decoder_watchdog = 0x13ffffff,
        .reconstruction_watchdog = 0x0effffff,
    };
    nv_channel parse_ch = { .ops = &ops };
    nv_channel recon_ch = { .ops = &ops };
    nv_channel present_ch = { .ops = &ops };
    nv_decoder dec = {
        .channel = &parse_ch,
        .reconstruct = &recon_ch,
        .present = &present_ch,
        .done = done,
        .sequence = 5,
    };
    nv_decoder_input input = {
        .gpu = { .va = 0x10000000, .region = { .size = 0x10000 } },
        .size = 0x10000,
    };
    nv_layout target = {
        .width = 640, .height = 360, .plane_count = 2,
        .planes = {
            { .pitch = 704, .padded_rows = 384 },
            { .pitch = 704, .padded_rows = 192, .offset = 0x6c000 },
        },
    };
    nv_layout presentation = {
        .plane_count = 2,
        .planes = {
            { .pitch = 704 },
            { .pitch = 704, .offset = 0x70000 },
        },
        .allocation_size = 0x10000,
    };
    nv_bindings bindings = {
        .target = { .va = 0x20000000, .layout = &target },
        .presentation = { .va = 0x30000000, .layout = &presentation },
    };
    mspdec_config config = {
        .application = 1, .parse_control = 0,
        .params = 0, .stream = 0x100, .comm = 0x200,
        .vp = 0x1000, .inter = 0x2000, .ring = 0x3000,
        .status = 0x4000, .bucket = 0x5000,
        .temp = 0x10010000,
        .presentation_app = 3,
    };
    mspdec_job job = {0};
    CHECK_RC(mspdec_begin(&dec, &bindings, &config, &input, &job));
    const mspdec_batch *batches[] = { &job.parse, &job.reconstruct, &job.present };
    for (size_t b = 0; b < sizeof batches / sizeof *batches; ++b) {
        CHECK(!batches[b]->error);
        CHECK(batches[b]->writer.count);
        const uint32_t *words = batches[b]->writer.words;
        size_t i = 0;
        if (b > 0) {
            CHECK(words[0] == pb_inc(0, NVC06F_SEMAPHOREA, 4));
            CHECK(words[1] == (uint32_t)(slots[b - 1] >> 32));
            CHECK(words[2] == (uint32_t)slots[b - 1]);
            CHECK(words[3] == dec.sequence + 1);
            CHECK(words[4] == (DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _ACQ_GEQ) |
                               DRF_DEF(C06F, _SEMAPHORED, _ACQUIRE_SWITCH,
                                       _ENABLED)));
            i += 5;
        }
        while (i < batches[b]->writer.count) {
            uint32_t header = words[i];
            CHECK((header >> 29) == NVC46F_DMA_INCR_OPCODE_VALUE);
            uint32_t count = (header >> 16) & 0x1fffu;
            uint32_t subch = (header >> 13) & 7u;
            uint32_t method = (header & 0x1fffu) << 2;
            CHECK(subch == 4);
            CHECK(method != NVC06F_SEMAPHOREA);
            CHECK(i + 1 + count <= batches[b]->writer.count);
            i += 1 + count;
        }
        CHECK(i == batches[b]->writer.count);
    }
    CHECK(batch_value(&job.present.writer, MSPPP_OUTPUT_LAYOUT) == 0x2c2c1000);
    CHECK(batch_value(&job.present.writer, MSPPP_INPUT_LAYOUT) == 0x2c2c172c);
    CHECK(batch_value(&job.present.writer, MSPPP_OUT_Y_TOP) == 0x300000);
    CHECK(batch_value(&job.present.writer, MSPPP_OUT_Y_BOTTOM) == 0x300360);
    CHECK(batch_value(&job.present.writer, MSPPP_OUT_UV_TOP) == 0x300700);
    CHECK(batch_value(&job.present.writer, MSPPP_OUT_UV_BOTTOM) == 0x300808);

    presentation.modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, 1);
    mspdec_job tiled_job = {0};
    CHECK_RC(mspdec_begin(&dec, &bindings, &config, &input, &tiled_job));
    CHECK(batch_value(&tiled_job.present.writer, MSPPP_OUTPUT_LAYOUT) == 0x2c2c1400);
    CHECK(batch_value(&tiled_job.present.writer, MSPPP_OUT_Y_TOP) == 0x300000);
    CHECK(batch_value(&tiled_job.present.writer, MSPPP_OUT_Y_BOTTOM) == 0x300000);
    CHECK(batch_value(&tiled_job.present.writer, MSPPP_OUT_UV_TOP) == 0x300700);
    CHECK(batch_value(&tiled_job.present.writer, MSPPP_OUT_UV_BOTTOM) == 0x300700);
    CHECK(batch_value(&job.reconstruct.writer, MSPDEC_BUCKET) == 0x10005000 >> 8);

    mspdec_config absolute_config = config;
    absolute_config.bucket_address = 0x40000000;
    mspdec_job absolute_job = {0};
    CHECK_RC(mspdec_begin(&dec, &bindings, &absolute_config, &input, &absolute_job));
    CHECK(batch_value(&absolute_job.reconstruct.writer, MSPDEC_BUCKET) == 0x40000000 >> 8);
    rm_semaphore_destroy(done);
    rm_va_space_destroy(dev.va_space);
    pthread_mutex_destroy(&dev.rm_lock);
    return 0;
}

int32_t main(void)
{
    int32_t rc = 0;
    rc |= test_layout();
    rc |= test_profile_and_backend();
    rc |= test_encoders();
    rc |= test_copy_image_view();
    rc |= test_shared_memory();
    rc |= test_memory_and_semaphore();
    rc |= test_unified_memory();
    rc |= test_surface();
    rc |= test_decode_plans();
    rc |= test_444_plans();
    rc |= test_decoder_reserve();
    rc |= test_mapping_moves();
    rc |= test_abandoned_cleanup();
    rc |= test_decoder_cancel();
    rc |= test_mspdec_batches();
    rc |= test_channel();
    rc |= test_channel_ring();
    rc |= test_surface_fences_and_jobs();
    if (!rc) {
        puts("rm_layers: PASS");
    }
    return rc ? 1 : 0;
}
