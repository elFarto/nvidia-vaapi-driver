#define _GNU_SOURCE 1

#include "../vabackend.h"
#include "../backend-common.h"
#include "direct-private.h"
#include <stdlib.h>
#include <string.h>
#include <drm_fourcc.h>

static bool directAllowImportedGpuCopyWholeFrame(void) {
    return isTruthyEnv(getenv("NVD_EXPERIMENTAL_ALLOW_IMPORTED_GPU_COPY_DIRECT_ENCODE"));
}

static bool directEnableExperimentalWholeFrameCudaBufferNv12(void) {
    return isTruthyEnv(getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAPTR_NV12"));
}

static const char *directExperimentalWholeFrameCudaArrayRowsMode(void) {
    const char *value =
        getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAARRAY_NV12_WHOLE_FRAME_ROWS_MODE");
    if (value == NULL || value[0] == '\0') {
        return "tight";
    }
    return value;
}

static uint32_t directResolveWholeFrameCudaArrayRows(const BackingImage *img) {
    if (img == NULL || img->strides[0] <= 0) {
        return 0;
    }

    const uint32_t chromaRows = (img->height + 1u) / 2u;
    const uint32_t tightRows = img->height + chromaRows;
    const char *mode = directExperimentalWholeFrameCudaArrayRowsMode();

    if (strcmp(mode, "offset1") == 0 && img->offsets[1] > 0) {
        const uint32_t pitch = (uint32_t) img->strides[0];
        const uint32_t lumaRowsToChroma =
            ((uint32_t) img->offsets[1] + pitch - 1u) / pitch;
        const uint32_t rows = lumaRowsToChroma + chromaRows;
        LOG(
            "direct encode whole-frame rows mode=offset1 tight_rows=%u resolved_rows=%u "
            "height=%u chroma_rows=%u offset1=%d pitch=%u",
            tightRows,
            rows,
            img->height,
            chromaRows,
            img->offsets[1],
            pitch
        );
        return rows;
    }

    if (strcmp(mode, "tight") != 0) {
        LOG(
            "direct encode whole-frame rows unknown mode=%s using tight_rows=%u",
            mode,
            tightRows
        );
    }
    return tightRows;
}

static const char *directExperimentalWholeFrameCudaArrayWidthMode(void) {
    const char *value =
        getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAARRAY_NV12_WHOLE_FRAME_WIDTH_MODE");
    if (value == NULL || value[0] == '\0') {
        return "stride";
    }
    return value;
}

static const char *directExperimentalWholeFrameCudaArrayOffsetMode(void) {
    const char *value =
        getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAARRAY_NV12_WHOLE_FRAME_OFFSET_MODE");
    if (value == NULL || value[0] == '\0') {
        return "zero";
    }
    return value;
}

static uint32_t directResolveWholeFrameCudaArrayWidth(const BackingImage *img) {
    if (img == NULL || img->strides[0] <= 0) {
        return 0;
    }

    const uint32_t strideWidth = (uint32_t) img->strides[0];
    const char *mode = directExperimentalWholeFrameCudaArrayWidthMode();

    if (strcmp(mode, "visible") == 0) {
        if (img->width > 0 && (uint32_t) img->width <= strideWidth) {
            LOG(
                "direct encode whole-frame width mode=visible stride_width=%u resolved_width=%u",
                strideWidth,
                (uint32_t) img->width
            );
            return (uint32_t) img->width;
        }
        LOG(
            "direct encode whole-frame width mode=visible invalid visible_width=%d stride_width=%u; using stride_width",
            img->width,
            strideWidth
        );
        return strideWidth;
    }

    if (strcmp(mode, "stride") != 0) {
        LOG(
            "direct encode whole-frame width unknown mode=%s using stride_width=%u",
            mode,
            strideWidth
        );
    }
    return strideWidth;
}

static uint32_t directResolveWholeFrameCudaArrayOffset(const BackingImage *img) {
    if (img == NULL || img->strides[0] <= 0) {
        return 0;
    }

    const char *mode = directExperimentalWholeFrameCudaArrayOffsetMode();
    if (strcmp(mode, "chroma_remainder") == 0) {
        const uint32_t pitch = (uint32_t) img->strides[0];
        const uint32_t remainder = ((uint32_t) img->offsets[1]) % pitch;
        LOG(
            "direct encode whole-frame offset mode=chroma_remainder offset1=%d pitch=%u resolved_offset=%u",
            img->offsets[1],
            pitch,
            remainder
        );
        return remainder;
    }

    if (strcmp(mode, "zero") != 0) {
        LOG(
            "direct encode whole-frame offset unknown mode=%s using offset=0",
            mode
        );
    }
    return 0;
}

void directReleaseWholeFrameNv12CudaArray(
    NVDriver *drv,
    BackingImage *img,
    const char *reason
) {
    if (drv == NULL || img == NULL) {
        return;
    }

    if (img->directEncodeWholeFrameArray != NULL) {
        CHECK_CUDA_RESULT(drv->cu->cuArrayDestroy(img->directEncodeWholeFrameArray));
        img->directEncodeWholeFrameArray = NULL;
    }
    if (img->directEncodeTightCudaArray != NULL) {
        CHECK_CUDA_RESULT(drv->cu->cuArrayDestroy(img->directEncodeTightCudaArray));
        img->directEncodeTightCudaArray = NULL;
    }
    img->directEncodeWholeFrameCudaImage.mappedBuffer = 0;
    img->directEncodeWholeFrameCudaImage.mappedBufferSize = 0;

    if (img->directEncodeWholeFrameCudaImage.mipmapArray != NULL) {
        CHECK_CUDA_RESULT(
            drv->cu->cuMipmappedArrayDestroy(
                img->directEncodeWholeFrameCudaImage.mipmapArray));
        img->directEncodeWholeFrameCudaImage.mipmapArray = NULL;
    }

    if (img->directEncodeWholeFrameCudaImage.extMem != NULL) {
        CHECK_CUDA_RESULT(
            drv->cu->cuDestroyExternalMemory(
                img->directEncodeWholeFrameCudaImage.extMem));
        img->directEncodeWholeFrameCudaImage.extMem = NULL;
        directReleaseCudaImportedFd(
            &img->directEncodeWholeFrameCudaImage,
            reason != NULL ? reason : "release_direct_encode_whole_frame_array");
    }

    img->directEncodeWholeFramePitch = 0;
    img->directEncodeWholeFrameRows = 0;
    img->directEncodeTightCudaArrayPitch = 0;
    img->directEncodeTightCudaArrayRows = 0;

    if (img->directEncodeTightCudaBuffer != 0) {
        CHECK_CUDA_RESULT(drv->cu->cuMemFree(img->directEncodeTightCudaBuffer));
        img->directEncodeTightCudaBuffer = 0;
    }
    img->directEncodeTightCudaBufferSize = 0;
    img->directEncodeTightCudaBufferPitch = 0;
    img->directEncodeTightCudaBufferRows = 0;
}

bool directEnsureWholeFrameNv12CudaArray(NVDriver *drv, BackingImage *img) {
    if (drv == NULL || img == NULL) {
        return false;
    }
    if (img->directEncodeWholeFrameArray != NULL) {
        return true;
    }
    if (img->format != NV_FORMAT_NV12) {
        LOG(
            "direct encode whole-frame reject reason=format_not_nv12 format=%d",
            img->format
        );
        return false;
    }
    if (img->importedGpuCopy && !directAllowImportedGpuCopyWholeFrame()) {
        LOG("direct encode whole-frame reject reason=imported_gpu_copy_backing");
        return false;
    }
    if (img->importedGpuCopy) {
        LOG(
            "direct encode whole-frame allowing imported_gpu_copy_backing via "
            "NVD_EXPERIMENTAL_ALLOW_IMPORTED_GPU_COPY_DIRECT_ENCODE"
        );
    }
    if (img->fds[0] < 0 || img->fds[1] < 0) {
        LOG(
            "direct encode whole-frame reject reason=missing_plane_fds fd0=%d fd1=%d",
            img->fds[0],
            img->fds[1]
        );
        return false;
    }
    if (img->offsets[0] != 0) {
        LOG(
            "direct encode whole-frame reject reason=luma_offset_nonzero offset0=%d",
            img->offsets[0]
        );
        return false;
    }
    if (img->strides[0] == 0 ||
        img->strides[1] == 0 ||
        img->strides[0] != img->strides[1]) {
        LOG(
            "direct encode whole-frame reject reason=pitch_mismatch stride0=%d stride1=%d",
            img->strides[0],
            img->strides[1]
        );
        return false;
    }

    const uint32_t wholeFrameRows = directResolveWholeFrameCudaArrayRows(img);
    const uint32_t wholeFrameWidth = directResolveWholeFrameCudaArrayWidth(img);
    const uint32_t wholeFrameOffset = directResolveWholeFrameCudaArrayOffset(img);
    int importFd = convertDmabufFdToNvFd(
        img->fds[0],
        drv->driverContext.drmFd,
        drv->driverContext.nvctlFd,
        drv->driverContext.driverMajorVersion
    );
    if (importFd < 0) {
        LOG(
            "direct encode whole-frame reject reason=nvkms_conversion_failed retained_fd=%d",
            img->fds[0]
        );
        return false;
    }

    NVDriverImage importImage = {
        .nvFd = importFd,
        .drmFd = img->fds[0],
        .useDmaBufHandle = false,
        .width = wholeFrameWidth,
        .height = wholeFrameRows,
        .mods = img->mods[0],
        .memorySize = img->size[0],
        .offset = wholeFrameOffset,
        .pitch = (uint32_t) img->strides[0],
        .fourcc = DRM_FORMAT_R8,
    };

    if (!import_to_cuda(
            drv,
            &importImage,
            8,
            1,
            &img->directEncodeWholeFrameCudaImage,
            &img->directEncodeWholeFrameArray)) {
        if (importImage.nvFd != 0) {
            directCloseImportedPlaneFd(
                importImage.nvFd,
                "direct_encode_whole_frame_import_failed");
        }
        directReleaseWholeFrameNv12CudaArray(
            drv,
            img,
            "direct_encode_whole_frame_import_rollback");
        LOG(
            "direct encode whole-frame reject reason=import_failed width=%u stride=%d rows=%u import_offset=%u size0=%u modifier0=0x%llx modifier1=0x%llx offset1=%d",
            wholeFrameWidth,
            img->strides[0],
            wholeFrameRows,
            wholeFrameOffset,
            img->size[0],
            (unsigned long long) img->mods[0],
            (unsigned long long) img->mods[1],
            img->offsets[1]
        );
        return false;
    }

    img->directEncodeWholeFramePitch = (uint32_t) img->strides[0];
    img->directEncodeWholeFrameRows = wholeFrameRows;
    LOG(
        "direct encode whole-frame ready array=%p width=%u pitch=%u rows=%u import_offset=%u fd0=%d fd1=%d modifier0=0x%llx modifier1=0x%llx offset1=%d",
        (void *) img->directEncodeWholeFrameArray,
        wholeFrameWidth,
        img->directEncodeWholeFramePitch,
        img->directEncodeWholeFrameRows,
        wholeFrameOffset,
        img->fds[0],
        img->fds[1],
        (unsigned long long) img->mods[0],
        (unsigned long long) img->mods[1],
        img->offsets[1]
    );
    return true;
}

bool directEnsureWholeFrameNv12CudaBuffer(NVDriver *drv, BackingImage *img) {
    if (drv == NULL || img == NULL) {
        return false;
    }
    if (!directEnableExperimentalWholeFrameCudaBufferNv12()) {
        LOG("direct encode whole-frame buffer reject reason=feature_disabled");
        return false;
    }
    if (img->directEncodeWholeFrameCudaImage.mappedBuffer != 0) {
        return true;
    }
    if (img->format != NV_FORMAT_NV12) {
        LOG(
            "direct encode whole-frame buffer reject reason=format_not_nv12 format=%d",
            img->format
        );
        return false;
    }
    if (img->importedGpuCopy && !directAllowImportedGpuCopyWholeFrame()) {
        LOG("direct encode whole-frame buffer reject reason=imported_gpu_copy_backing");
        return false;
    }
    if (img->importedGpuCopy) {
        LOG(
            "direct encode whole-frame buffer allowing imported_gpu_copy_backing via "
            "NVD_EXPERIMENTAL_ALLOW_IMPORTED_GPU_COPY_DIRECT_ENCODE"
        );
    }
    if (img->fds[0] < 0 || img->fds[1] < 0) {
        LOG(
            "direct encode whole-frame buffer reject reason=missing_plane_fds fd0=%d fd1=%d",
            img->fds[0],
            img->fds[1]
        );
        return false;
    }
    if (img->offsets[0] != 0) {
        LOG(
            "direct encode whole-frame buffer reject reason=luma_offset_nonzero offset0=%d",
            img->offsets[0]
        );
        return false;
    }
    if (img->strides[0] == 0 ||
        img->strides[1] == 0 ||
        img->strides[0] != img->strides[1]) {
        LOG(
            "direct encode whole-frame buffer reject reason=pitch_mismatch stride0=%d stride1=%d",
            img->strides[0],
            img->strides[1]
        );
        return false;
    }

    const uint32_t chromaRows = (img->height + 1u) / 2u;
    const uint32_t wholeFrameRows = img->height + chromaRows;
    int importFd = convertDmabufFdToNvFd(
        img->fds[0],
        drv->driverContext.drmFd,
        drv->driverContext.nvctlFd,
        drv->driverContext.driverMajorVersion
    );
    if (importFd < 0) {
        LOG(
            "direct encode whole-frame buffer reject reason=nvkms_conversion_failed retained_fd=%d",
            img->fds[0]
        );
        return false;
    }

    NVDriverImage importImage = {
        .nvFd = importFd,
        .drmFd = img->fds[0],
        .useDmaBufHandle = false,
        .width = (uint32_t) img->strides[0],
        .height = wholeFrameRows,
        .mods = img->mods[0],
        .memorySize = img->size[0],
        .offset = 0,
        .pitch = (uint32_t) img->strides[0],
        .fourcc = DRM_FORMAT_R8,
    };

    if (!import_to_cuda_buffer(
            drv,
            &importImage,
            &img->directEncodeWholeFrameCudaImage)) {
        if (importImage.nvFd != 0) {
            directCloseImportedPlaneFd(
                importImage.nvFd,
                "direct_encode_whole_frame_buffer_import_failed");
        }
        directReleaseWholeFrameNv12CudaArray(
            drv,
            img,
            "direct_encode_whole_frame_buffer_import_rollback");
        LOG(
            "direct encode whole-frame buffer reject reason=import_failed stride=%d rows=%u size0=%u modifier0=0x%llx modifier1=0x%llx offset1=%d",
            img->strides[0],
            wholeFrameRows,
            img->size[0],
            (unsigned long long) img->mods[0],
            (unsigned long long) img->mods[1],
            img->offsets[1]
        );
        return false;
    }

    img->directEncodeWholeFramePitch = (uint32_t) img->strides[0];
    img->directEncodeWholeFrameRows = wholeFrameRows;
    LOG(
        "direct encode whole-frame buffer ready ptr=%p size=%llu pitch=%u rows=%u fd0=%d fd1=%d modifier0=0x%llx modifier1=0x%llx offset1=%d",
        (void *) img->directEncodeWholeFrameCudaImage.mappedBuffer,
        (unsigned long long) img->directEncodeWholeFrameCudaImage.mappedBufferSize,
        img->directEncodeWholeFramePitch,
        img->directEncodeWholeFrameRows,
        img->fds[0],
        img->fds[1],
        (unsigned long long) img->mods[0],
        (unsigned long long) img->mods[1],
        img->offsets[1]
    );
    return true;
}
