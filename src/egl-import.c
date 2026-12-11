#include "vabackend.h"
#include "backend-common.h"
#include <stdio.h>
#include <ffnvcodec/dynlink_loader.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif

#include <drm.h>
#include <drm_fourcc.h>
#include <stdint.h>
#include <sys/mman.h>
#include <errno.h>
#include <string.h>

#ifndef VA_FOURCC_NV16
#define VA_FOURCC_NV16 0x3631564e
#endif


#include "egl-import.h"

static PFNEGLQUERYDMABUFMODIFIERSEXTPROC eglQueryDmaBufModifiersEXT;

typedef CUresult CUDAAPI tcuGraphicsEGLRegisterImage(
    CUgraphicsResource *pCudaResource,
    EGLImage image,
    unsigned int flags
);
typedef CUresult CUDAAPI tcuGraphicsResourceGetMappedEglFrame(
    CUeglFrame *pEglFrame,
    CUgraphicsResource resource,
    unsigned int index,
    unsigned int mipLevel
);

static tcuGraphicsEGLRegisterImage *cuGraphicsEGLRegisterImageDyn;
static tcuGraphicsResourceGetMappedEglFrame *cuGraphicsResourceGetMappedEglFrameDyn;
static bool cuEglInteropSymbolsLoaded;
static bool eglModifierCacheValid;
static EGLDisplay eglModifierCachedDisplay = EGL_NO_DISPLAY;
static uint32_t eglModifierCachedFourcc;
static uint64_t eglModifierCachedModifier;
static bool eglModifierCachedSupported;
static bool eglModifierCachedQueryWorked;

static void eglWatchCallerOwnedDescriptorFds(
    const VADRMPRIMESurfaceDescriptor *desc,
    const char *reason
) {
    if (desc == NULL) {
        return;
    }

    const uint32_t objectCount =
        desc->num_objects <= ARRAY_SIZE(desc->objects)
            ? desc->num_objects
            : ARRAY_SIZE(desc->objects);
    for (uint32_t i = 0; i < objectCount; i++) {
        backendWatchCallerOwnedFd(desc->objects[i].fd, reason);
    }
}

static void eglUnwatchCallerOwnedDescriptorFds(
    const VADRMPRIMESurfaceDescriptor *desc,
    const char *reason
) {
    if (desc == NULL) {
        return;
    }

    const uint32_t objectCount =
        desc->num_objects <= ARRAY_SIZE(desc->objects)
            ? desc->num_objects
            : ARRAY_SIZE(desc->objects);
    for (uint32_t i = 0; i < objectCount; i++) {
        backendUnwatchCallerOwnedFd(desc->objects[i].fd, reason);
    }
}

static int egl_convertDmabufFdToNvFd(NVDriver *drv, int dmaBufFd) {
    if (drv == NULL) {
        return -1;
    }
    return convertDmabufFdToNvFd(
        dmaBufFd,
        drv->drmFd,
        -1,
        drv->driverContext.driverMajorVersion
    );
}

static bool egl_loadCudaEglInteropSymbols(NVDriver *drv) {
    if (cuEglInteropSymbolsLoaded) {
        return cuGraphicsEGLRegisterImageDyn != NULL &&
               cuGraphicsResourceGetMappedEglFrameDyn != NULL;
    }
    cuEglInteropSymbolsLoaded = true;

    if (drv == NULL || drv->cu == NULL || drv->cu->lib == NULL) {
        return false;
    }

    cuGraphicsEGLRegisterImageDyn =
        (tcuGraphicsEGLRegisterImage *)FFNV_SYM_FUNC(
            drv->cu->lib,
            "cuGraphicsEGLRegisterImage"
        );
    cuGraphicsResourceGetMappedEglFrameDyn =
        (tcuGraphicsResourceGetMappedEglFrame *)FFNV_SYM_FUNC(
            drv->cu->lib,
            "cuGraphicsResourceGetMappedEglFrame"
        );

    if (cuGraphicsEGLRegisterImageDyn == NULL ||
        cuGraphicsResourceGetMappedEglFrameDyn == NULL) {
        LOG(
            "CUDA EGL interop symbols unavailable register=%p mappedFrame=%p",
            (void *)cuGraphicsEGLRegisterImageDyn,
            (void *)cuGraphicsResourceGetMappedEglFrameDyn
        );
        return false;
    }
    return true;
}

static bool egl_isDmabufModifierSupported(
    EGLDisplay display,
    uint32_t fourcc,
    uint64_t modifier,
    bool *queryWorked
) {
    if (queryWorked != NULL) {
        *queryWorked = false;
    }
    if (eglQueryDmaBufModifiersEXT == NULL || display == EGL_NO_DISPLAY) {
        return false;
    }

    if (eglModifierCacheValid &&
        eglModifierCachedDisplay == display &&
        eglModifierCachedFourcc == fourcc &&
        eglModifierCachedModifier == modifier) {
        if (queryWorked != NULL) {
            *queryWorked = eglModifierCachedQueryWorked;
        }
        return eglModifierCachedSupported;
    }

    EGLint numModifiers = 0;
    if (!eglQueryDmaBufModifiersEXT(
            display,
            (EGLint)fourcc,
            0,
            NULL,
            NULL,
            &numModifiers)) {
        const EGLint err = eglGetError();
        LOG(
            "eglQueryDmaBufModifiersEXT(count) failed fourcc=0x%x err=0x%x",
            fourcc,
            err
        );
        eglModifierCacheValid = true;
        eglModifierCachedDisplay = display;
        eglModifierCachedFourcc = fourcc;
        eglModifierCachedModifier = modifier;
        eglModifierCachedSupported = false;
        eglModifierCachedQueryWorked = false;
        return false;
    }
    if (numModifiers <= 0) {
        eglModifierCacheValid = true;
        eglModifierCachedDisplay = display;
        eglModifierCachedFourcc = fourcc;
        eglModifierCachedModifier = modifier;
        eglModifierCachedSupported = false;
        eglModifierCachedQueryWorked = true;
        if (queryWorked != NULL) {
            *queryWorked = true;
        }
        return false;
    }

    EGLuint64KHR *modifiers = calloc((size_t)numModifiers, sizeof(*modifiers));
    EGLBoolean *externalOnly = calloc((size_t)numModifiers, sizeof(*externalOnly));
    if (modifiers == NULL || externalOnly == NULL) {
        free(modifiers);
        free(externalOnly);
        eglModifierCacheValid = true;
        eglModifierCachedDisplay = display;
        eglModifierCachedFourcc = fourcc;
        eglModifierCachedModifier = modifier;
        eglModifierCachedSupported = false;
        eglModifierCachedQueryWorked = false;
        return false;
    }

    EGLint fetchedModifiers = 0;
    bool listQueryWorked = false;
    bool supported = false;
    if (!eglQueryDmaBufModifiersEXT(
            display,
            (EGLint)fourcc,
            numModifiers,
            modifiers,
            externalOnly,
            &fetchedModifiers)) {
        const EGLint err = eglGetError();
        LOG(
            "eglQueryDmaBufModifiersEXT(list) failed fourcc=0x%x err=0x%x",
            fourcc,
            err
        );
        fetchedModifiers = 0;
    } else {
        listQueryWorked = true;
        const EGLint count = fetchedModifiers < numModifiers ? fetchedModifiers : numModifiers;
        for (EGLint i = 0; i < count; i++) {
            if ((uint64_t)modifiers[i] == modifier) {
                supported = true;
                break;
            }
        }
    }

    free(modifiers);
    free(externalOnly);

    eglModifierCacheValid = true;
    eglModifierCachedDisplay = display;
    eglModifierCachedFourcc = fourcc;
    eglModifierCachedModifier = modifier;
    eglModifierCachedSupported = supported;
    eglModifierCachedQueryWorked = listQueryWorked;
    if (queryWorked != NULL) {
        *queryWorked = eglModifierCachedQueryWorked;
    }
    return supported;
}

static bool egl_allocateStandaloneCudaArraysForSurface(NVDriver *drv, const NVSurface *surface, BackingImage *img, int *bpp) {
    CUarray yArray = NULL;
    CUarray uvArray = NULL;
    CUarray_format cuFormat;
    int bytesPerPixel;

    if (surface->rtFormat == VA_RT_FORMAT_RGB32) {
        cuFormat = CU_AD_FORMAT_UNSIGNED_INT8;
        bytesPerPixel = 4;
        img->format = NV_FORMAT_ARGB;

        CUDA_ARRAY3D_DESCRIPTOR argbDesc = {
            .Width = surface->width,
            .Height = surface->height,
            .Depth = 0,
            .NumChannels = 4,
            .Flags = 0,
            .Format = cuFormat
        };
        if (CHECK_CUDA_RESULT(drv->cu->cuArray3DCreate(&yArray, &argbDesc))) {
            return false;
        }

        img->arrays[0] = yArray;
        img->image = EGL_NO_IMAGE;
        *bpp = bytesPerPixel;
        return true;
    } else if (surface->format == cudaVideoSurfaceFormat_NV12) {
        cuFormat = CU_AD_FORMAT_UNSIGNED_INT8;
        bytesPerPixel = 1;
        img->format = NV_FORMAT_NV12;
#if NVENCAPI_MAJOR_VERSION >= 13
    } else if (surface->format == cudaVideoSurfaceFormat_NV16) {
        cuFormat = CU_AD_FORMAT_UNSIGNED_INT8;
        bytesPerPixel = 1;
        img->format = NV_FORMAT_NV16;
#endif
    } else if (surface->format == cudaVideoSurfaceFormat_P016) {
        cuFormat = CU_AD_FORMAT_UNSIGNED_INT16;
        bytesPerPixel = 2;
        switch (surface->bitDepth) {
            case 10:
                img->format = NV_FORMAT_P010;
                break;
            case 12:
                img->format = NV_FORMAT_P012;
                break;
            default:
                img->format = NV_FORMAT_P016;
                break;
        }
#if NVENCAPI_MAJOR_VERSION >= 13
    } else if (surface->format == cudaVideoSurfaceFormat_P216) {
        cuFormat = CU_AD_FORMAT_UNSIGNED_INT16;
        bytesPerPixel = 2;
        img->format = NV_FORMAT_P210;
#endif
    } else {
        LOG(
            "unsupported surface format=%d bitDepth=%u",
            surface->format,
            surface->bitDepth
        );
        return false;
    }

    CUDA_ARRAY3D_DESCRIPTOR yDesc = {
        .Width = surface->width,
        .Height = surface->height,
        .Depth = 0,
        .NumChannels = 1,
        .Flags = 0,
        .Format = cuFormat
    };
    const bool chroma422 = surface->chromaFormat == cudaVideoChromaFormat_422;
    CUDA_ARRAY3D_DESCRIPTOR uvDesc = {
        .Width = surface->width >> 1,
        .Height = chroma422 ? surface->height : (surface->height >> 1),
        .Depth = 0,
        .NumChannels = 2,
        .Flags = 0,
        .Format = cuFormat
    };

    if (CHECK_CUDA_RESULT(drv->cu->cuArray3DCreate(&yArray, &yDesc))) {
        return false;
    }
    if (CHECK_CUDA_RESULT(drv->cu->cuArray3DCreate(&uvArray, &uvDesc))) {
        drv->cu->cuArrayDestroy(yArray);
        return false;
    }

    img->arrays[0] = yArray;
    img->arrays[1] = uvArray;
    img->image = EGL_NO_IMAGE;
    *bpp = bytesPerPixel;
    return true;
}

static bool egl_copyMappedDmabufPlaneToArray(
    NVDriver *drv,
    int fd,
    uint32_t objectSize,
    uint32_t offset,
    uint32_t pitch,
    uint32_t widthInBytes,
    uint32_t height,
    CUarray dstArray
) {
    if (fd < 0 || dstArray == NULL || pitch == 0 || height == 0 || widthInBytes == 0) {
        return false;
    }
    if (pitch < widthInBytes) {
        LOG(
            "invalid plane pitch=%u widthInBytes=%u",
            pitch,
            widthInBytes
        );
        return false;
    }

    uint64_t requiredSize = (uint64_t)offset + ((uint64_t)pitch * height);
    uint64_t mapSize = objectSize;
    if (mapSize < requiredSize) {
        mapSize = requiredSize;
    }
    if (mapSize == 0 || mapSize > SIZE_MAX) {
        return false;
    }

    const int importFd = dup(fd);
    if (importFd < 0) {
        return false;
    }

    struct stat fdStat;
    if (fstat(importFd, &fdStat) == 0 && fdStat.st_size > 0) {
        const uint64_t fdSize = (uint64_t)fdStat.st_size;
        if (fdSize < requiredSize) {
            backendCloseTrackedNvKmsFd(importFd, "egl_copy_mapped_short_fd");
            return false;
        }
        if (mapSize > fdSize) {
            mapSize = fdSize;
        }
    }

    void *mapped = mmap(NULL, (size_t)mapSize, PROT_READ, MAP_SHARED, importFd, 0);
    backendCloseTrackedNvKmsFd(importFd, "egl_copy_mapped_complete");
    if (mapped == MAP_FAILED) {
        return false;
    }

    CUDA_MEMCPY2D copy = {
        .srcMemoryType = CU_MEMORYTYPE_HOST,
        .srcHost = ((const uint8_t *)mapped) + offset,
        .srcPitch = pitch,
        .dstMemoryType = CU_MEMORYTYPE_ARRAY,
        .dstArray = dstArray,
        .WidthInBytes = widthInBytes,
        .Height = height
    };
    CUresult copyResult = drv->cu->cuMemcpy2D(&copy);
    munmap(mapped, (size_t)mapSize);
    if (copyResult != CUDA_SUCCESS) {
        const char *errStr = "unknown";
        drv->cu->cuGetErrorString(copyResult, &errStr);
        LOG(
            "plane copy failed cuerr=%d (%s)",
            copyResult,
            errStr
        );
        return false;
    }
    return true;
}

static bool egl_copyMappedEglFramePlaneToArray(
    NVDriver *drv,
    const CUeglFrame *eglFrame,
    uint32_t planeIndex,
    uint32_t widthInBytes,
    uint32_t height,
    CUarray dstArray
) {
    CUDA_MEMCPY2D copy = {
        .dstMemoryType = CU_MEMORYTYPE_ARRAY,
        .dstArray = dstArray,
        .WidthInBytes = widthInBytes,
        .Height = height
    };

    if (eglFrame->frameType == CU_EGL_FRAME_TYPE_ARRAY) {
        copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        copy.srcArray = eglFrame->frame.pArray[planeIndex];
    } else if (eglFrame->frameType == CU_EGL_FRAME_TYPE_PITCH) {
        copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        copy.srcDevice = (CUdeviceptr)(uintptr_t)eglFrame->frame.pPitch[planeIndex];
        copy.srcPitch = eglFrame->pitch;
    } else {
        LOG(
            "unsupported CUeglFrame type=%u",
            eglFrame->frameType
        );
        return false;
    }

    CUresult copyResult = drv->cu->cuMemcpy2D(&copy);
    if (copyResult != CUDA_SUCCESS) {
        const char *errStr = "unknown";
        drv->cu->cuGetErrorString(copyResult, &errStr);
        LOG(
            "EGLImage CUDA copy failed plane=%u cuerr=%d (%s)",
            planeIndex,
            copyResult,
            errStr
        );
        return false;
    }
    return true;
}

static bool egl_copyExternalSurfaceToArraysViaEglImage(
    NVDriver *drv,
    const VADRMPRIMESurfaceDescriptor *desc,
    const uint32_t *planeObjectIndex,
    const uint32_t *planeOffsets,
    const uint32_t *planePitches,
    uint32_t widthInBytes,
    const uint32_t *planeHeights,
    CUarray *dstArrays
) {
    if (drv == NULL || desc == NULL || dstArrays == NULL) {
        return false;
    }
    if (!egl_loadCudaEglInteropSymbols(drv)) {
        return false;
    }
    if (drv->cu->cuGraphicsUnregisterResource == NULL) {
        LOG("cuGraphicsUnregisterResource is unavailable");
        return false;
    }

    const char *eglExt = eglQueryString(drv->eglDisplay, EGL_EXTENSIONS);
    const bool hasModifierExt =
        eglExt != NULL && strstr(eglExt, "EGL_EXT_image_dma_buf_import_modifiers") != NULL;
    const EGLAttrib planeFdAttrs[2] = {
        EGL_DMA_BUF_PLANE0_FD_EXT,
        EGL_DMA_BUF_PLANE1_FD_EXT
    };
    const EGLAttrib planeOffsetAttrs[2] = {
        EGL_DMA_BUF_PLANE0_OFFSET_EXT,
        EGL_DMA_BUF_PLANE1_OFFSET_EXT
    };
    const EGLAttrib planePitchAttrs[2] = {
        EGL_DMA_BUF_PLANE0_PITCH_EXT,
        EGL_DMA_BUF_PLANE1_PITCH_EXT
    };
    const EGLAttrib planeModifierLoAttrs[2] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
        EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT
    };
    const EGLAttrib planeModifierHiAttrs[2] = {
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
        EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT
    };

    EGLImage eglImage = EGL_NO_IMAGE;
    CUgraphicsResource resource = NULL;
    bool copyOk = false;
    bool tryWithModifiers = hasModifierExt;

    if (tryWithModifiers) {
        bool shouldSkipModifierAttempt = false;
        for (uint32_t plane = 0; plane < 2; plane++) {
            const uint32_t objectIndex = planeObjectIndex[plane];
            const uint64_t modifier = desc->objects[objectIndex].drm_format_modifier;
            if (modifier == DRM_FORMAT_MOD_INVALID) {
                shouldSkipModifierAttempt = true;
                LOG(
                    "skipping modifier attempt due to invalid modifier object=%u plane=%u",
                    objectIndex,
                    plane
                );
                break;
            }

            bool queryWorked = false;
            const bool modifierSupported =
                egl_isDmabufModifierSupported(
                    drv->eglDisplay,
                    desc->fourcc,
                    modifier,
                    &queryWorked
                );
            if (queryWorked && !modifierSupported) {
                shouldSkipModifierAttempt = true;
                LOG(
                    "skipping modifier attempt: unsupported fourcc=0x%x modifier=0x%llx object=%u plane=%u",
                    desc->fourcc,
                    (unsigned long long)modifier,
                    objectIndex,
                    plane
                );
                break;
            }
        }
        if (shouldSkipModifierAttempt) {
            tryWithModifiers = false;
        }
    }

    const bool modifierAttempts[2] = {tryWithModifiers, false};
    const uint32_t modifierAttemptCount = tryWithModifiers ? 2 : 1;
    for (uint32_t modifierAttempt = 0; modifierAttempt < modifierAttemptCount; modifierAttempt++) {
        const bool useModifiers = modifierAttempts[modifierAttempt];
        EGLAttrib attrs[64];
        size_t attrCount = 0;
        attrs[attrCount++] = (EGLAttrib)EGL_WIDTH;
        attrs[attrCount++] = (EGLAttrib)desc->width;
        attrs[attrCount++] = (EGLAttrib)EGL_HEIGHT;
        attrs[attrCount++] = (EGLAttrib)desc->height;
        attrs[attrCount++] = (EGLAttrib)EGL_LINUX_DRM_FOURCC_EXT;
        attrs[attrCount++] = (EGLAttrib)desc->fourcc;

        for (uint32_t plane = 0; plane < 2; plane++) {
            const uint32_t objectIndex = planeObjectIndex[plane];
            const int objectFd = desc->objects[objectIndex].fd;
            if (objectFd < 0) {
                LOG(
                    "invalid dmabuf fd object=%u plane=%u",
                    objectIndex,
                    plane
                );
                return false;
            }

            attrs[attrCount++] = planeFdAttrs[plane];
            attrs[attrCount++] = (EGLAttrib)objectFd;
            attrs[attrCount++] = planeOffsetAttrs[plane];
            attrs[attrCount++] = (EGLAttrib)planeOffsets[plane];
            attrs[attrCount++] = planePitchAttrs[plane];
            attrs[attrCount++] = (EGLAttrib)planePitches[plane];

            if (useModifiers) {
                const uint64_t mod = desc->objects[objectIndex].drm_format_modifier;
                attrs[attrCount++] = planeModifierLoAttrs[plane];
                attrs[attrCount++] = (EGLAttrib)(mod & 0xffffffffu);
                attrs[attrCount++] = planeModifierHiAttrs[plane];
                attrs[attrCount++] = (EGLAttrib)((mod >> 32) & 0xffffffffu);
            }
        }
        attrs[attrCount++] = (EGLAttrib)EGL_NONE;

        eglImage = eglCreateImage(
            drv->eglDisplay,
            EGL_NO_CONTEXT,
            EGL_LINUX_DMA_BUF_EXT,
            (EGLClientBuffer)NULL,
            attrs
        );
        if (eglImage == EGL_NO_IMAGE) {
            const EGLint eglErr = eglGetError();
            LOG(
                "eglCreateImage(dmabuf) failed modifiers=%s err=0x%x",
                useModifiers ? "yes" : "no",
                eglErr
            );
            continue;
        }
        LOG(
            "eglCreateImage(dmabuf) succeeded modifiers=%s",
            useModifiers ? "yes" : "no"
        );
        break;
    }

    if (eglImage == EGL_NO_IMAGE) {
        return false;
    }

    CUresult cuResult =
        cuGraphicsEGLRegisterImageDyn(
            &resource,
            eglImage,
            CU_GRAPHICS_REGISTER_FLAGS_READ_ONLY
        );
    if (cuResult != CUDA_SUCCESS) {
        const char *errStr = "unknown";
        drv->cu->cuGetErrorString(cuResult, &errStr);
        LOG(
            "cuGraphicsEGLRegisterImage failed cuerr=%d (%s)",
            cuResult,
            errStr
        );
        goto cleanup;
    }

    CUeglFrame eglFrame;
    memset(&eglFrame, 0, sizeof(eglFrame));
    cuResult = cuGraphicsResourceGetMappedEglFrameDyn(&eglFrame, resource, 0, 0);
    if (cuResult != CUDA_SUCCESS) {
        const char *errStr = "unknown";
        drv->cu->cuGetErrorString(cuResult, &errStr);
        LOG(
            "cuGraphicsResourceGetMappedEglFrame failed cuerr=%d (%s)",
            cuResult,
            errStr
        );
        goto cleanup;
    }

    if (eglFrame.planeCount < 2) {
        LOG(
            "mapped EGL frame has insufficient planes=%u",
            eglFrame.planeCount
        );
        goto cleanup;
    }

    for (uint32_t plane = 0; plane < 2; plane++) {
        if (!egl_copyMappedEglFramePlaneToArray(
                drv,
                &eglFrame,
                plane,
                widthInBytes,
                planeHeights[plane],
                dstArrays[plane])) {
            goto cleanup;
        }
    }
    copyOk = true;

cleanup:
    if (resource != NULL) {
        CUresult unregResult = drv->cu->cuGraphicsUnregisterResource(resource);
        if (unregResult != CUDA_SUCCESS) {
            const char *errStr = "unknown";
            drv->cu->cuGetErrorString(unregResult, &errStr);
            LOG(
                "cuGraphicsUnregisterResource failed cuerr=%d (%s)",
                unregResult,
                errStr
            );
        }
    }
    if (eglImage != EGL_NO_IMAGE) {
        eglDestroyImage(drv->eglDisplay, eglImage);
    }

    return copyOk;
}

static bool egl_copyExternalDmabufPlaneToArrayGpu(
    NVDriver *drv,
    int fd,
    uint32_t objectSize,
    uint32_t offset,
    uint32_t pitch,
    uint32_t widthInBytes,
    uint32_t height,
    CUarray dstArray,
    bool useDmaBufHandle
) {
    if (fd < 0 || dstArray == NULL || pitch == 0 || height == 0 || widthInBytes == 0) {
        LOG(
            "GPU-copy invalid args fd=%d dstArray=%p pitch=%u height=%u widthBytes=%u",
            fd,
            (void *)dstArray,
            pitch,
            height,
            widthInBytes
        );
        return false;
    }
    if (pitch < widthInBytes) {
        LOG(
            "invalid plane pitch=%u widthInBytes=%u",
            pitch,
            widthInBytes
        );
        return false;
    }
    if (drv->cu->cuExternalMemoryGetMappedBuffer == NULL) {
        LOG("GPU-copy unavailable: cuExternalMemoryGetMappedBuffer is NULL");
        return false;
    }

    uint64_t requiredSize = (uint64_t)offset + ((uint64_t)pitch * height);
    uint64_t importSize = objectSize;
    if (importSize < requiredSize) {
        importSize = requiredSize;
    }
    if (importSize == 0) {
        LOG(
            "GPU-copy invalid import size objectSize=%u required=%llu",
            objectSize,
            (unsigned long long)requiredSize
        );
        return false;
    }
    if (importSize > UINT32_MAX) {
        LOG(
            "GPU-copy invalid import size objectSize=%u required=%llu",
            objectSize,
            (unsigned long long)requiredSize
        );
        return false;
    }

    int importFd = dup(fd);
    if (importFd < 0) {
        LOG(
            "GPU-copy dup failed fd=%d errno=%d",
            fd,
            errno
        );
        return false;
    }

    if (copy_external_plane_to_cuda_array(
            drv,
            importFd,
            useDmaBufHandle,
            (uint32_t)importSize,
            offset,
            pitch,
            widthInBytes,
            height,
            dstArray)) {
        return true;
    }

    LOG(
        "GPU-copy failed for plane fd=%d offset=%u pitch=%u widthBytes=%u height=%u; falling back to CPU map copy",
        fd,
        offset,
        pitch,
        widthInBytes,
        height
    );
    return false;
}

static bool egl_importExternalSurfaceImpl(NVDriver *drv, NVSurface *surface, const VADRMPRIMESurfaceDescriptor *desc) {
    if (desc == NULL) {
        return false;
    }

    const bool isArgbImport =
        surface->rtFormat == VA_RT_FORMAT_RGB32 &&
        (desc->fourcc == DRM_FORMAT_ARGB8888 || desc->fourcc == VA_FOURCC_ARGB);
    if (!isArgbImport &&
        surface->format != cudaVideoSurfaceFormat_NV12 &&
        surface->format != cudaVideoSurfaceFormat_P016
#if NVENCAPI_MAJOR_VERSION >= 13
        && surface->format != cudaVideoSurfaceFormat_NV16
        && surface->format != cudaVideoSurfaceFormat_P216
#endif
       ) {
        LOG(
            "unsupported surface format=%d descriptor_fourcc=0x%x",
            surface->format,
            desc->fourcc
        );
        return false;
    }

    if (desc->num_objects == 0 || desc->num_layers == 0) {
        LOG(
            "invalid external descriptor objects=%u layers=%u",
            desc->num_objects,
            desc->num_layers
        );
        return false;
    }
    if (desc->num_objects > ARRAY_SIZE(desc->objects) ||
        desc->num_layers > ARRAY_SIZE(desc->layers)) {
        LOG(
            "external descriptor exceeds bounds objects=%u(max=%zu) layers=%u(max=%zu)",
            desc->num_objects,
            ARRAY_SIZE(desc->objects),
            desc->num_layers,
            ARRAY_SIZE(desc->layers)
        );
        return false;
    }

    const uint32_t expectedPlanes = isArgbImport ? 1 : 2;
    uint32_t planeObjectIndex[2] = {0};
    uint32_t planeOffsets[2] = {0};
    uint32_t planePitches[2] = {0};
    uint32_t planeCount = 0;

    for (uint32_t i = 0; i < desc->num_layers && planeCount < expectedPlanes; i++) {
        if (desc->layers[i].num_planes > ARRAY_SIZE(desc->layers[i].object_index)) {
            LOG(
                "invalid descriptor layer[%u] num_planes=%u (max=%zu)",
                i,
                desc->layers[i].num_planes,
                ARRAY_SIZE(desc->layers[i].object_index)
            );
            return false;
        }
        for (uint32_t j = 0; j < desc->layers[i].num_planes && planeCount < expectedPlanes; j++) {
            uint32_t objectIndex = desc->layers[i].object_index[j];
            if (objectIndex >= desc->num_objects) {
                return false;
            }
            planeObjectIndex[planeCount] = objectIndex;
            planeOffsets[planeCount] = desc->layers[i].offset[j];
            planePitches[planeCount] = desc->layers[i].pitch[j];
            planeCount++;
        }
    }

    if (planeCount < expectedPlanes) {
        LOG(
            "requires %u planes, got %u",
            expectedPlanes,
            planeCount
        );
        return false;
    }

    BackingImage *img = calloc(1, sizeof(BackingImage));
    if (img == NULL) {
        return false;
    }
    egl_initBackingImageFds(img);
    img->width = surface->width;
    img->height = surface->height;
    img->fourcc = desc->fourcc;

    int bpp = 1;
    if (!egl_allocateStandaloneCudaArraysForSurface(drv, surface, img, &bpp)) {
        free(img);
        return false;
    }

    uint32_t planeWidthBytes[2] = {0};
    const bool chroma422 = surface->chromaFormat == cudaVideoChromaFormat_422;
    uint32_t planeHeights[2] = {0};
    if (isArgbImport) {
        planeWidthBytes[0] = surface->width * bpp;
        planeHeights[0] = surface->height;
    } else {
        planeWidthBytes[0] = surface->width * bpp;
        planeWidthBytes[1] = surface->width * bpp;
        planeHeights[0] = surface->height;
        planeHeights[1] = chroma422 ? surface->height : (surface->height >> 1);
    }

    if (expectedPlanes == 2 && egl_copyExternalSurfaceToArraysViaEglImage(
            drv,
            desc,
            planeObjectIndex,
            planeOffsets,
            planePitches,
            planeWidthBytes[0],
            planeHeights,
            img->arrays)) {
        for (uint32_t i = 0; i < expectedPlanes; i++) {
            const uint32_t objectIndex = planeObjectIndex[i];
            const int objectFd = desc->objects[objectIndex].fd;
            const uint32_t objectSize = desc->objects[objectIndex].size;
            int dupFd = dup(objectFd);
            if (dupFd < 0) {
                LOG(
                    "failed to duplicate object fd=%d for plane=%u errno=%d",
                    objectFd,
                    i,
                    errno
                );
                egl_destroyBackingImage(drv, img);
                return false;
            }
            img->fds[i] = dupFd;
            img->offsets[i] = planeOffsets[i];
            img->strides[i] = planePitches[i];
            img->mods[i] = desc->objects[objectIndex].drm_format_modifier;
            img->size[i] = objectSize;
        }
        egl_attachBackingImageToSurface(surface, img);
        LOG(
            "imported via EGLImage+CUDA-EGL interop: size=%ux%u fourcc=0x%x",
            surface->width,
            surface->height,
            desc->fourcc
        );
        return true;
    }

    bool usedCpuCopyFallback = false;
    int cachedConvertedObjectFds[ARRAY_SIZE(desc->objects)];
    bool cachedConvertedObjectTried[ARRAY_SIZE(desc->objects)];
    for (uint32_t i = 0; i < ARRAY_SIZE(desc->objects); i++) {
        cachedConvertedObjectFds[i] = -1;
        cachedConvertedObjectTried[i] = false;
    }

    for (uint32_t i = 0; i < expectedPlanes; i++) {
        const uint32_t objectIndex = planeObjectIndex[i];
        const int objectFd = desc->objects[objectIndex].fd;
        const uint32_t objectSize = desc->objects[objectIndex].size;
        bool usedNvKmsFallback = false;
        bool copiedPlane = false;
        if (drv->allowDirectDmabufCudaImport) {
            copiedPlane =
                egl_copyExternalDmabufPlaneToArrayGpu(
                    drv,
                    objectFd,
                    objectSize,
                    planeOffsets[i],
                    planePitches[i],
                    planeWidthBytes[i],
                    planeHeights[i],
                    img->arrays[i],
                    true
                );
            if (!copiedPlane) {
                if (drv->allowDirectDmabufCudaImport) {
                    drv->allowDirectDmabufCudaImport = false;
                    LOG(
                        "disabling direct raw dmabuf CUDA import after first failure; using NVKMS conversion path"
                    );
                }
            }
        }
        if (!copiedPlane) {
            if (!cachedConvertedObjectTried[objectIndex]) {
                cachedConvertedObjectTried[objectIndex] = true;
                cachedConvertedObjectFds[objectIndex] =
                    egl_convertDmabufFdToNvFd(drv, objectFd);
            }
            if (cachedConvertedObjectFds[objectIndex] >= 0) {
                copiedPlane =
                    egl_copyExternalDmabufPlaneToArrayGpu(
                        drv,
                        cachedConvertedObjectFds[objectIndex],
                        objectSize,
                        planeOffsets[i],
                        planePitches[i],
                        planeWidthBytes[i],
                        planeHeights[i],
                        img->arrays[i],
                        false
                    );
                usedNvKmsFallback = copiedPlane;
                if (copiedPlane) {
                    LOG(
                        "GPU-copy plane=%u succeeded via NVKMS memfd fallback object=%u",
                        i,
                        objectIndex
                    );
                }
            }
        }
        if (!copiedPlane) {
            copiedPlane =
                egl_copyMappedDmabufPlaneToArray(
                    drv,
                    objectFd,
                    objectSize,
                    planeOffsets[i],
                    planePitches[i],
                    planeWidthBytes[i],
                    planeHeights[i],
                    img->arrays[i]
                );
            if (!copiedPlane) {
                goto fail;
            }
            usedCpuCopyFallback = true;
        }

        int dupFd = dup(objectFd);
        if (dupFd < 0) {
            LOG(
                "failed to duplicate object fd=%d for plane=%u errno=%d",
                objectFd,
                i,
                errno
            );
            goto fail;
        }
        img->fds[i] = dupFd;
        img->offsets[i] = planeOffsets[i];
        img->strides[i] = planePitches[i];
        img->mods[i] = desc->objects[objectIndex].drm_format_modifier;
        img->size[i] = objectSize;
        LOG(
            "imported plane=%u object=%u used_nvkms=%s",
            i,
            objectIndex,
            usedNvKmsFallback ? "yes" : "no"
        );
    }

    for (uint32_t i = 0; i < ARRAY_SIZE(desc->objects); i++) {
        if (cachedConvertedObjectFds[i] >= 0) {
            backendCloseTrackedNvKmsFd(cachedConvertedObjectFds[i], "egl_cached_converted_cleanup_success");
        }
    }

    egl_attachBackingImageToSurface(surface, img);
    if (usedCpuCopyFallback) {
        LOG(
            "imported via CPU map+CUDA copy: size=%ux%u fourcc=0x%x",
            surface->width,
            surface->height,
            desc->fourcc
        );
    } else {
        LOG(
            "imported via GPU external-memory copy: size=%ux%u fourcc=0x%x",
            surface->width,
            surface->height,
            desc->fourcc
        );
    }
    return true;

fail:
    for (uint32_t i = 0; i < ARRAY_SIZE(desc->objects); i++) {
        if (cachedConvertedObjectFds[i] >= 0) {
            backendCloseTrackedNvKmsFd(cachedConvertedObjectFds[i], "egl_cached_converted_cleanup_fail");
        }
    }
    egl_destroyBackingImage(drv, img);
    return false;
}

bool egl_importExternalSurface(NVDriver *drv, NVSurface *surface, const VADRMPRIMESurfaceDescriptor *desc) {
    bool imported = false;
    eglWatchCallerOwnedDescriptorFds(desc, "egl_import_begin");
    pthread_mutex_lock(&drv->exportMutex);
    imported = egl_importExternalSurfaceImpl(drv, surface, desc);
    pthread_mutex_unlock(&drv->exportMutex);
    eglUnwatchCallerOwnedDescriptorFds(desc, "egl_import_end");
    if (!imported) {
        LOG("import failed; fallback to internal surface allocation");
    }
    return imported;
}

void eglResetImportState(void) {
    eglQueryDmaBufModifiersEXT = NULL;
    cuGraphicsEGLRegisterImageDyn = NULL;
    cuGraphicsResourceGetMappedEglFrameDyn = NULL;
    cuEglInteropSymbolsLoaded = false;
    eglModifierCacheValid = false;
    eglModifierCachedDisplay = EGL_NO_DISPLAY;
    eglModifierCachedFourcc = 0;
    eglModifierCachedModifier = 0;
    eglModifierCachedSupported = false;
    eglModifierCachedQueryWorked = false;
}


void eglConfigureExternalImport(NVDriver *drv) {
    eglQueryDmaBufModifiersEXT = (PFNEGLQUERYDMABUFMODIFIERSEXTPROC) eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    const bool dmabufSharingSupported =
        isCudaDmabufSupported(drv, drv->cudaGpuId);
    bool allowDirectDmabufImport = dmabufSharingSupported;

    const char *preferDirectDmabufImportEnv = getenv("NVD_PREFER_DIRECT_DMABUF_CUDA_IMPORT");
    const char *disableDirectDmabufImportEnv = getenv("NVD_DISABLE_DIRECT_DMABUF_CUDA_IMPORT");
    if (isTruthyEnv(preferDirectDmabufImportEnv)) {
        allowDirectDmabufImport = true;
    }
    if (isTruthyEnv(disableDirectDmabufImportEnv)) {
        allowDirectDmabufImport = false;
    }
    drv->allowDirectDmabufCudaImport = allowDirectDmabufImport;
    LOG(
        "egl external import policy: gpu_id=%d dmabuf_sharing_supported=%s allow_direct_dmabuf=%s prefer_env=%s disable_env=%s",
        drv->cudaGpuId,
        dmabufSharingSupported ? "yes" : "no",
        allowDirectDmabufImport ? "yes" : "no",
        preferDirectDmabufImportEnv != NULL ? preferDirectDmabufImportEnv : "(null)",
        disableDirectDmabufImportEnv != NULL ? disableDirectDmabufImportEnv : "(null)"
    );
}
