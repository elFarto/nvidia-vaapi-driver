#define _GNU_SOURCE

#include "vabackend.h"
#include "backend-common.h"
#include "driver-private.h"
#include "surface-import.h"

#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <sys/stat.h>
#include <va/va_drmcommon.h>
#include <drm_fourcc.h>

static bool nvAssumeLinearForDrmPrimeImport(void)
{
    return isTruthyEnv(getenv("NVD_DRM_PRIME_ASSUME_LINEAR"));
}

static bool nvRequireDrmPrime2ForExternalImport(void)
{
    return !nvAssumeLinearForDrmPrimeImport();
}

static void closeOwnExportDescriptor(VADRMPRIMESurfaceDescriptor *desc) {
    for (uint32_t i = 0; i < desc->num_objects && i < ARRAY_SIZE(desc->objects); i++) {
        if (desc->objects[i].fd >= 0) {
            backendCloseFd(desc->objects[i].fd, "own_export_reimport_descriptor");
            desc->objects[i].fd = -1;
        }
    }
    desc->num_objects = 0;
}

static VAStatus describeOwnExportedBuffer(NVDriver *drv, int fd, VADRMPRIMESurfaceDescriptor *desc) {
    struct stat fdStat;
    if (fd < 0 || fstat(fd, &fdStat) != 0 || drv->backend->fillExportDescriptor == NULL) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }

    VAStatus status = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    pthread_mutex_lock(&drv->imagesMutex);
    ARRAY_FOR_EACH(BackingImage*, img, &drv->images)
        if (img == NULL || img->isExternalBuffer || img->borrowedCudaResources ||
            !backingImageFdMatchesStat(img, &fdStat, 0)) {
            continue;
        }
        // The legacy descriptor omits modifiers and may contain only plane 0.
        // Reuse the exporter for both single-object and separate-plane layouts.
        // Holding imagesMutex keeps the image alive until its FDs are duplicated.
        NVSurface surface = {
            .backingImage = img, .width = img->width, .height = img->height,
            .colorStandard = img->colorStandard, .colorRangeFull = img->colorRangeFull,
        };
        status = drv->backend->fillExportDescriptor(drv, &surface, desc)
            ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_ALLOCATION_FAILED;
        break;
    END_FOR_EACH
    pthread_mutex_unlock(&drv->imagesMutex);
    if (status != VA_STATUS_SUCCESS) {
        closeOwnExportDescriptor(desc);
    }
    return status;
}

VAStatus nvCreateEncodeSurfaces(
            VADriverContextP    ctx,
            unsigned int        format,
            unsigned int        width,
            unsigned int        height,
            VASurfaceID        *surfaces,
            unsigned int        num_surfaces,
            VASurfaceAttrib    *attrib_list,
            unsigned int        num_attribs
        )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    const VADRMPRIMESurfaceDescriptor *externalSurfaceDesc = NULL;
    const VASurfaceAttribExternalBuffers *externalBufferDesc = NULL;
    uint32_t externalMemType = 0;
    void *externalBufferPointer = NULL;
    bool importExternalPrime2 = false;
    bool importExternalPrime = false;

    cudaVideoSurfaceFormat nvFormat;
    cudaVideoChromaFormat chromaFormat;
    int bitdepth;

    if (attrib_list != NULL) {
        for (uint32_t i = 0; i < num_attribs; i++) {
            if (attrib_list[i].type == VASurfaceAttribMemoryType &&
                attrib_list[i].value.type == VAGenericValueTypeInteger) {
                externalMemType = (uint32_t) attrib_list[i].value.value.i;
            } else if (attrib_list[i].type == VASurfaceAttribExternalBufferDescriptor &&
                       attrib_list[i].value.type == VAGenericValueTypePointer) {
                externalBufferPointer = attrib_list[i].value.value.p;
            }
        }
    }

    importExternalPrime2 = externalBufferPointer != NULL &&
                           (externalMemType & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) != 0;
    importExternalPrime = externalBufferPointer != NULL &&
                          (externalMemType & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) != 0 &&
                          !importExternalPrime2;
    const bool allocateMode = !importExternalPrime2 && !importExternalPrime;

    VADRMPRIMESurfaceDescriptor ownExportDesc __attribute__((cleanup(closeOwnExportDescriptor))) = {0};
    if (importExternalPrime) {
        const VASurfaceAttribExternalBuffers *legacy = externalBufferPointer;
        VAStatus ownStatus = VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        if (legacy->buffers != NULL && legacy->num_buffers == 1 &&
            legacy->buffers[0] <= INT_MAX) {
            ownStatus = describeOwnExportedBuffer(drv, (int)legacy->buffers[0], &ownExportDesc);
        }
        if (ownStatus == VA_STATUS_SUCCESS) {
            LOG("Reimporting own DRM_PRIME buffer with its original plane FDs and modifiers");
            importExternalPrime = false;
            importExternalPrime2 = true;
            externalBufferPointer = &ownExportDesc;
        } else if (ownStatus != VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE) {
            return ownStatus;
        }
    }

    if (importExternalPrime2) {
        externalSurfaceDesc = (const VADRMPRIMESurfaceDescriptor *) externalBufferPointer;
        if (num_surfaces != 1) {
            LOG("External DRM PRIME surface import currently supports one surface at a time (got %u)", num_surfaces);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (drv->backend->importExternalSurface == NULL) {
            LOG("Backend does not support external DRM PRIME surface import");
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        }
        if (externalSurfaceDesc->width > 0) {
            width = externalSurfaceDesc->width;
        }
        if (externalSurfaceDesc->height > 0) {
            height = externalSurfaceDesc->height;
        }
        LOG("using DRM_PRIME_2 import path (w=%u h=%u)", width, height);
    } else if (importExternalPrime) {
        if (nvRequireDrmPrime2ForExternalImport()) {
            LOG(
                "Rejecting DRM_PRIME external import: DRM_PRIME_2 is required to preserve explicit modifiers. "
                "Set NVD_DRM_PRIME_ASSUME_LINEAR=1 only for known-linear callers."
            );
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        }
        externalBufferDesc = (const VASurfaceAttribExternalBuffers *) externalBufferPointer;
        if (num_surfaces != 1) {
            LOG("External DRM PRIME surface import currently supports one surface at a time (got %u)", num_surfaces);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (drv->backend->importExternalSurface == NULL) {
            LOG("Backend does not support external DRM PRIME surface import");
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        }
        if (externalBufferDesc->buffers == NULL || externalBufferDesc->num_buffers == 0) {
            LOG("External DRM PRIME surface import missing dma-buf handles");
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (externalBufferDesc->num_planes == 0) {
            LOG("External DRM PRIME surface import has no planes");
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (externalBufferDesc->width > 0) {
            width = externalBufferDesc->width;
        }
        if (externalBufferDesc->height > 0) {
            height = externalBufferDesc->height;
        }
        LOG(
            "using DRM_PRIME import path: fourcc=0x%x size=%ux%u planes=%u buffers=%u data_size=%u",
            externalBufferDesc->pixel_format,
            width,
            height,
            externalBufferDesc->num_planes,
            externalBufferDesc->num_buffers,
            externalBufferDesc->data_size
        );
        if (nvAssumeLinearForDrmPrimeImport()) {
            LOG(
                "DRM_PRIME import will assume DRM_FORMAT_MOD_LINEAR for all objects "
                "(NVD_DRM_PRIME_ASSUME_LINEAR=1). This is only safe for truly linear callers."
            );
        } else {
            LOG(
                "DRM_PRIME import has no explicit modifier metadata; reconstructed descriptor will use "
                "DRM_FORMAT_MOD_INVALID and may fail for non-linear layouts."
            );
        }
    }

    const uint32_t surfaceFourcc = importExternalPrime2
        ? externalSurfaceDesc->fourcc
        : (importExternalPrime ? externalBufferDesc->pixel_format : 0);

    switch (format)
    {
    case VA_RT_FORMAT_YUV420:
        nvFormat = cudaVideoSurfaceFormat_NV12;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 8;
        break;
#if NVENCAPI_MAJOR_VERSION >= 13
    case VA_RT_FORMAT_YUV422:
        nvFormat = cudaVideoSurfaceFormat_NV16;
        chromaFormat = cudaVideoChromaFormat_422;
        bitdepth = 8;
        break;
#endif
    case VA_RT_FORMAT_YUV420_10:
        nvFormat = cudaVideoSurfaceFormat_P016;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 10;
        break;
#if NVENCAPI_MAJOR_VERSION >= 13
    case VA_RT_FORMAT_YUV422_10:
        nvFormat = cudaVideoSurfaceFormat_P216;
        chromaFormat = cudaVideoChromaFormat_422;
        bitdepth = 10;
        break;
#endif
    case VA_RT_FORMAT_YUV420_12:
        nvFormat = cudaVideoSurfaceFormat_P016;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 12;
        break;
#if NVENCAPI_MAJOR_VERSION >= 13
    case VA_RT_FORMAT_YUV422_12:
        nvFormat = cudaVideoSurfaceFormat_P216;
        chromaFormat = cudaVideoChromaFormat_422;
        bitdepth = 12;
        break;
#endif
    case VA_RT_FORMAT_YUV444:
        nvFormat = cudaVideoSurfaceFormat_YUV444;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 8;
        break;
    case VA_RT_FORMAT_YUV444_10:
        nvFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 10;
        break;
    case VA_RT_FORMAT_YUV444_12:
        nvFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 12;
        break;
    case VA_RT_FORMAT_RGB32:
        // Keep CUDA-facing format in a known YUV enum; backing allocation
        // uses rtFormat to choose ARGB storage when needed.
        nvFormat = cudaVideoSurfaceFormat_YUV444;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 8;
        break;

    default:
        LOG(
            "unsupported RT format=0x%x size=%ux%u surfaces=%u allocate_mode=%s external_mem_type=0x%x",
            format,
            width,
            height,
            num_surfaces,
            allocateMode ? "yes" : "no",
            externalMemType
        );
        LOG("Unknown format: %X", format);
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }

    // If there is subsampled chroma make the size a multple of it
    switch(chromaFormat) {
        case cudaVideoChromaFormat_422:
            width = ROUND_UP(width, 2);
            break;
        case cudaVideoChromaFormat_420:
            width = ROUND_UP(width, 2);
            height = ROUND_UP(height, 2);
            break;
        default:
            // no change needed
            break;
    }

    CHECK_CUDA_RESULT_RETURN(drv->cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    VAStatus status = VA_STATUS_SUCCESS;
    uint32_t createdSurfaces = 0;
    for (uint32_t i = 0; i < num_surfaces; i++) {
        Object surfaceObject = allocateObject(drv, OBJECT_TYPE_SURFACE, sizeof(NVSurface));
        surfaces[i] = surfaceObject->id;
        NVSurface *suf = (NVSurface*) surfaceObject->obj;
        suf->width = width;
        suf->height = height;
        suf->format = nvFormat;
        suf->fourcc = surfaceFourcc != 0 ? (int) surfaceFourcc : (format == VA_RT_FORMAT_RGB32 ? VA_FOURCC_ARGB : 0);
        suf->pictureIdx = -1;
        suf->bitDepth = bitdepth;
        suf->rtFormat = format;
        suf->contextId = VA_INVALID_ID;
        suf->chromaFormat = chromaFormat;
        pthread_mutex_init(&suf->mutex, NULL);
        pthread_cond_init(&suf->cond, NULL);

        LOG("Creating surface %ux%u, format %X (%p)", width, height, format, suf);
        createdSurfaces++;

        if (importExternalPrime2 || importExternalPrime) {
            VADRMPRIMESurfaceDescriptor primeDesc;
            memset(&primeDesc, 0, sizeof(primeDesc));

            if (importExternalPrime2) {
                primeDesc = *externalSurfaceDesc;
            } else {
                primeDesc.fourcc = externalBufferDesc->pixel_format;
                primeDesc.width = externalBufferDesc->width;
                primeDesc.height = externalBufferDesc->height;

                primeDesc.num_objects = externalBufferDesc->num_buffers;
                if (primeDesc.num_objects > ARRAY_SIZE(primeDesc.objects)) {
                    primeDesc.num_objects = ARRAY_SIZE(primeDesc.objects);
                }
                if (primeDesc.num_objects == 0) {
                    LOG("External DRM PRIME descriptor has no objects");
                    status = VA_STATUS_ERROR_INVALID_PARAMETER;
                    break;
                }

                for (uint32_t j = 0; j < primeDesc.num_objects; j++) {
                    primeDesc.objects[j].fd = (int) externalBufferDesc->buffers[j];
                    primeDesc.objects[j].size = externalBufferDesc->data_size;
                    primeDesc.objects[j].drm_format_modifier =
                        nvAssumeLinearForDrmPrimeImport()
                            ? DRM_FORMAT_MOD_LINEAR
                            : DRM_FORMAT_MOD_INVALID;
                }

                primeDesc.num_layers = externalBufferDesc->num_planes;
                if (primeDesc.num_layers > ARRAY_SIZE(primeDesc.layers)) {
                    primeDesc.num_layers = ARRAY_SIZE(primeDesc.layers);
                }

                for (uint32_t j = 0; j < primeDesc.num_layers; j++) {
                    const uint32_t objectIndex =
                        (primeDesc.num_objects == 1) ? 0 : j;
                    primeDesc.layers[j].drm_format =
                        (j == 0) ? DRM_FORMAT_R8 : DRM_FORMAT_RG88;
                    primeDesc.layers[j].num_planes = 1;
                    primeDesc.layers[j].object_index[0] = objectIndex;
                    primeDesc.layers[j].offset[0] = externalBufferDesc->offsets[j];
                    primeDesc.layers[j].pitch[0] = externalBufferDesc->pitches[j];
                }
            }

            drv->importSurfaceAttemptCount++;
            drv->importLastMemType = externalMemType;

            if (!drv->backend->importExternalSurface(drv, suf, &primeDesc)) {
                drv->importSurfaceFailCount++;
                drv->importLastFailWidth = width;
                drv->importLastFailHeight = height;
                drv->importLastFailStatus = VA_STATUS_ERROR_ALLOCATION_FAILED;
                LOG("Failed to import external DRM PRIME surface into CUDA");
                if (importExternalPrime2) {
                    status = VA_STATUS_ERROR_ALLOCATION_FAILED;
                    break;
                }
                LOG("External DRM_PRIME import failed; falling back to internal surface allocation path");
            } else {
                drv->importSurfaceSuccessCount++;
                drv->importLastSuccessWidth = width;
                drv->importLastSuccessHeight = height;
            }
        }
    }

    if (status != VA_STATUS_SUCCESS) {
        for (uint32_t i = 0; i < createdSurfaces; i++) {
            NVSurface *surface = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, surfaces[i]);
            if (surface != NULL && surface->backingImage != NULL) {
                drv->backend->detachBackingImageFromSurface(drv, surface);
            }
            deleteObject(drv, surfaces[i]);
            surfaces[i] = VA_INVALID_ID;
        }
    }

    CHECK_CUDA_RESULT_RETURN(drv->cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    return status;
}
