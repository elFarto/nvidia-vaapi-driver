#define _GNU_SOURCE 1

#include "../vabackend.h"
#include "direct-private.h"

#include <stdio.h>
#include <stdlib.h>
#include <ffnvcodec/dynlink_loader.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include <string.h>
#include <errno.h>
#include <poll.h>
#include "../backend-common.h"

#include <drm.h>
#include <drm_fourcc.h>

void destroyBackingImage(NVDriver *drv, BackingImage *img);

static bool directRestoreBackingCudaViews(NVDriver *drv, BackingImage *img, const char *reason);
static void directReleaseBackingCudaViews(NVDriver *drv, BackingImage *img, const char *reason);

static uint64_t directCurrentResourceEpoch;
static uint64_t directCurrentEpochLiveBackings;
static uint64_t directOlderEpochLiveBackings;
static pthread_mutex_t directResourceEpochMutex = PTHREAD_MUTEX_INITIALIZER;

static bool directIsImportGpuCopyBacking(const BackingImage *img) {
    return img != NULL && img->importedGpuCopy;
}

static uint64_t directCurrentResourceEpochValue(void) {
    pthread_mutex_lock(&directResourceEpochMutex);
    const uint64_t epoch = directCurrentResourceEpoch;
    pthread_mutex_unlock(&directResourceEpochMutex);
    return epoch;
}

void directNoteBackingCreate(BackingImage *img) {
    if (img == NULL) {
        return;
    }

    pthread_mutex_lock(&directResourceEpochMutex);
    img->resourceEpoch = directCurrentResourceEpoch;
    img->directResourceTracked = true;
    directCurrentEpochLiveBackings++;
    pthread_mutex_unlock(&directResourceEpochMutex);
}

static void directNoteBackingDestroy(BackingImage *img) {
    if (img == NULL || !img->directResourceTracked) {
        return;
    }

    pthread_mutex_lock(&directResourceEpochMutex);
    uint64_t *liveBackings =
        img->resourceEpoch == directCurrentResourceEpoch
            ? &directCurrentEpochLiveBackings
            : &directOlderEpochLiveBackings;
    if (*liveBackings > 0) {
        (*liveBackings)--;
    }
    img->directResourceTracked = false;
    pthread_mutex_unlock(&directResourceEpochMutex);
}

void directAdvanceResourceEpoch(void) {
    pthread_mutex_lock(&directResourceEpochMutex);
    directOlderEpochLiveBackings += directCurrentEpochLiveBackings;
    directCurrentEpochLiveBackings = 0;
    directCurrentResourceEpoch++;
    pthread_mutex_unlock(&directResourceEpochMutex);
}

bool directResourcesIdle(void) {
    pthread_mutex_lock(&directResourceEpochMutex);
    const bool idle =
        directCurrentEpochLiveBackings == 0 &&
        directOlderEpochLiveBackings == 0;
    pthread_mutex_unlock(&directResourceEpochMutex);
    return idle;
}

void directInitBackingImage(BackingImage *img, bool importedGpuCopy) {
    if (img == NULL) {
        return;
    }

    img->importedGpuCopy = importedGpuCopy;
    pthread_mutex_init(&img->mutex, NULL);
    pthread_cond_init(&img->cond, NULL);
    img->syncInitialized = true;
}

static void cacheBackingImageFdStat(BackingImage *img, int index) {
    if (img == NULL || index < 0 || index >= 4 || img->fds[index] < 0) {
        return;
    }

    struct stat s;
    if (fstat(img->fds[index], &s) == 0) {
        img->st_dev[index] = s.st_dev;
        img->st_ino[index] = s.st_ino;
    }
}

static uint64_t backingImageMemorySize(const BackingImage *img) {
    if (img == NULL) {
        return 0;
    }
    if (img->totalSize != 0) {
        return img->totalSize;
    }

    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    uint64_t size = 0;
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        size += img->size[i];
    }
    return size;
}

static bool backingImageImplicitFencesIdle(const BackingImage *img) {
    if (img == NULL) {
        return false;
    }

    struct pollfd pfds[4];
    nfds_t nfds = 0;

    for (int i = 0; i < 4; i++) {
        if (img->fds[i] < 0) {
            continue;
        }

        pfds[nfds++] = (struct pollfd) {
            .fd = img->fds[i],
            .events = POLLOUT,
        };
    }

    if (nfds == 0) {
        return true;
    }

    // POLLOUT becomes ready once all currently attached implicit
    // DMA-BUF fences, shared and exclusive, have signaled.
    int ret;
    do {
        ret = poll(pfds, nfds, 0);
    } while (ret < 0 && errno == EINTR);

    if (ret <= 0) {
        return false;
    }

    for (nfds_t i = 0; i < nfds; i++) {
        if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return false;
        }
        if ((pfds[i].revents & POLLOUT) == 0) {
            return false;
        }
    }

    return true;
}

#ifdef __linux__
static bool dmaBufFdReferenceCount(int fd, uint64_t *count) {
    char path[64];
    int pathLength = snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
    if (pathLength < 0 || (size_t) pathLength >= sizeof(path)) {
        return false;
    }

    FILE *fdInfo = fopen(path, "r");
    if (fdInfo == NULL) {
        return false;
    }

    bool found = false;
    char line[128];
    while (fgets(line, sizeof(line), fdInfo) != NULL) {
        unsigned long long value;
        if (sscanf(line, "count: %llu", &value) == 1) {
            *count = (uint64_t) value;
            found = true;
            break;
        }
    }
    fclose(fdInfo);
    return found;
}

static uint32_t backingImageOwnFdReferences(const BackingImage *img, int index) {
    uint32_t references = 0;
    for (int i = 0; i < 4; i++) {
        if (img->fds[i] >= 0 &&
            img->st_dev[i] == img->st_dev[index] &&
            img->st_ino[i] == img->st_ino[index]) {
            references++;
        }
    }
    return references;
}

static bool backingImageHasExternalDmaBufReferences(const BackingImage *img) {
    for (int i = 0; i < 4; i++) {
        if (img->fds[i] < 0) {
            continue;
        }

        bool alreadyChecked = false;
        for (int j = 0; j < i; j++) {
            if (img->fds[j] >= 0 &&
                img->st_dev[j] == img->st_dev[i] &&
                img->st_ino[j] == img->st_ino[i]) {
                alreadyChecked = true;
                break;
            }
        }
        if (alreadyChecked) {
            continue;
        }

        uint64_t referenceCount;
        if (!dmaBufFdReferenceCount(img->fds[i], &referenceCount)) {
            // Reference-count visibility is part of the reclamation proof. If
            // procfs is unavailable (for example inside a client sandbox) or
            // its fdinfo format cannot be parsed, retain the image rather than
            // treating an unknown reference count as no external references.
            LOG_DEBUG("Keeping detached BackingImage %p: unable to read dma-buf fd=%d reference count",
                img, img->fds[i]);
            return true;
        }

        uint32_t ownReferences = backingImageOwnFdReferences(img, i);
        if (referenceCount != ownReferences) {
            if (referenceCount > ownReferences) {
                LOG_DEBUG("Keeping detached BackingImage %p: dma-buf fd=%d has %llu references (%u owned)",
                    img, img->fds[i], (unsigned long long) referenceCount, ownReferences);
            } else {
                // A count below the FDs tracked by this image is inconsistent;
                // fail closed instead of using it to authorize destruction.
                LOG_DEBUG("Keeping detached BackingImage %p: dma-buf fd=%d has inconsistent reference count %llu (%u owned)",
                    img, img->fds[i], (unsigned long long) referenceCount, ownReferences);
            }
            return true;
        }
    }
    return false;
}
#else
static bool backingImageHasExternalDmaBufReferences(const BackingImage *img) {
    (void) img;
    // Without a supported reference-count query, ownership is unknown. Keep
    // detached images rather than permitting unsafe reclamation.
    return true;
}
#endif

static bool backingImageIsDetachedAndUnborrowed(const BackingImage *img) {
    return img != NULL &&
           img->surface == NULL &&
           atomic_load(&img->borrowCount) == 0;
}

static bool backingImageCanPrune(const BackingImage *img) {
    return backingImageIsDetachedAndUnborrowed(img) &&
           !backingImageHasExternalDmaBufReferences(img) &&
           backingImageImplicitFencesIdle(img);
}

static bool detachedBackingImagesOverLimit(uint64_t bytes, uint32_t count, const NVDriver *drv) {
    if (count == 0) {
        return false;
    }
    if (drv->maxDetachedBackingImages == 0 || drv->maxDetachedBackingImageBytes == 0) {
        return true;
    }
    return count > drv->maxDetachedBackingImages ||
           bytes > drv->maxDetachedBackingImageBytes;
}

// A candidate for reclamation, ordered by detach age so the oldest goes first.
typedef struct
{
    BackingImage *img;
    uint64_t      detachedSerial;
} PruneCandidate;

static void sortPruneCandidatesOldestFirst(PruneCandidate *candidates, uint32_t count) {
    // Insertion sort: the candidate list is a handful of detached images, and
    // this keeps the ordering stable and allocation-free.
    for (uint32_t i = 1; i < count; i++) {
        PruneCandidate candidate = candidates[i];
        uint32_t j = i;
        while (j > 0 && candidates[j - 1].detachedSerial > candidate.detachedSerial) {
            candidates[j] = candidates[j - 1];
            j--;
        }
        candidates[j] = candidate;
    }
}

// Evaluate reclaimability for every image exactly once and return the eligible
// ones ordered oldest-first.
//
// The eligibility test is not cheap: it opens /proc/self/fdinfo once per plane
// and polls each plane's implicit fence. Re-running it for every image on every
// iteration of the prune loop made a single prune pass cost O(pruned * images)
// procfs reads, all of them serialised behind drv->imagesMutex, which every
// surface realisation also needs. Taking the decision once and then acting on
// it makes a pass O(images) regardless of how much has to be freed.
//
// The candidates are returned as pointers rather than indices because
// remove_element_at() shifts the array down, invalidating every index we had
// already collected.
static uint32_t collectPruneCandidatesLocked(NVDriver *drv, PruneCandidate **out) {
    *out = NULL;

    if (drv->images.size == 0) {
        return 0;
    }

    PruneCandidate *candidates = calloc(drv->images.size, sizeof(PruneCandidate));
    if (candidates == NULL) {
        return 0;
    }

    uint32_t count = 0;
    ARRAY_FOR_EACH(BackingImage*, img, &drv->images)
        if (backingImageCanPrune(img)) {
            candidates[count++] = (PruneCandidate) {
                .img = img,
                .detachedSerial = img->detachedSerial,
            };
        }
    END_FOR_EACH

    sortPruneCandidatesOldestFirst(candidates, count);
    *out = candidates;
    return count;
}

// Remove one already-collected candidate, if it is still in the array.
static bool pruneCandidateLocked(NVDriver *drv, BackingImage *img, uint64_t *bytes, uint32_t *count) {
    uint32_t index = UINT32_MAX;
    ARRAY_FOR_EACH(BackingImage*, candidate, &drv->images)
        if (candidate == img) {
            index = candidate_idx;
            break;
        }
    END_FOR_EACH

    if (index == UINT32_MAX) {
        return false;
    }

    uint64_t imageBytes = backingImageMemorySize(img);
    LOG_DEBUG("Pruning detached BackingImage %p with no client dma-buf references", img);
    destroyBackingImage(drv, img);
    remove_element_at(&drv->images, index);
    if (*bytes >= imageBytes) {
        *bytes -= imageBytes;
    } else {
        *bytes = 0;
    }
    if (*count > 0) {
        (*count)--;
    }
    return true;
}

// Memory pressure can make candidate allocation fail precisely when the
// allocation retry needs to free an image. Keep an allocation-free path for
// that case; its extra scans are preferable to losing reclamation entirely.
static bool pruneOldestWithoutCandidatesLocked(NVDriver *drv, uint64_t *bytes, uint32_t *count) {
    BackingImage *oldest = NULL;
    uint64_t oldestSerial = UINT64_MAX;
    ARRAY_FOR_EACH(BackingImage*, img, &drv->images)
        if (backingImageCanPrune(img) && img->detachedSerial < oldestSerial) {
            oldest = img;
            oldestSerial = img->detachedSerial;
        }
    END_FOR_EACH
    return oldest != NULL && pruneCandidateLocked(drv, oldest, bytes, count);
}

static bool pruneOldestDetachedBackingImageLocked(NVDriver *drv, uint64_t *bytes, uint32_t *count) {
    PruneCandidate *candidates = NULL;
    const uint32_t candidateCount = collectPruneCandidatesLocked(drv, &candidates);
    if (candidates == NULL && drv->images.size != 0) {
        return pruneOldestWithoutCandidatesLocked(drv, bytes, count);
    }

    bool pruned = false;
    for (uint32_t i = 0; i < candidateCount; i++) {
        if (pruneCandidateLocked(drv, candidates[i].img, bytes, count)) {
            pruned = true;
            break;
        }
    }

    free(candidates);
    return pruned;
}

static void pruneDetachedBackingImagesToLimits(NVDriver *drv) {
    uint64_t bytes = 0;
    uint32_t count = 0;

    pthread_mutex_lock(&drv->imagesMutex);
    ARRAY_FOR_EACH(BackingImage*, img, &drv->images)
        if (backingImageIsDetachedAndUnborrowed(img)) {
            bytes += backingImageMemorySize(img);
            count++;
        }
    END_FOR_EACH

    if (!detachedBackingImagesOverLimit(bytes, count, drv)) {
        pthread_mutex_unlock(&drv->imagesMutex);
        return;
    }

    // Reclaimability is decided once for the whole pass, then acted on in
    // oldest-first order until the cache is back under its limits.
    PruneCandidate *candidates = NULL;
    const uint32_t candidateCount = collectPruneCandidatesLocked(drv, &candidates);
    if (candidates == NULL && drv->images.size != 0) {
        while (detachedBackingImagesOverLimit(bytes, count, drv) &&
               pruneOldestWithoutCandidatesLocked(drv, &bytes, &count)) {}
        pthread_mutex_unlock(&drv->imagesMutex);
        return;
    }
    for (uint32_t i = 0; i < candidateCount; i++) {
        if (!detachedBackingImagesOverLimit(bytes, count, drv)) {
            break;
        }
        pruneCandidateLocked(drv, candidates[i].img, &bytes, &count);
    }
    free(candidates);

    pthread_mutex_unlock(&drv->imagesMutex);
}

static bool pruneOldestReclaimableDetachedBackingImage(NVDriver *drv) {
    uint64_t bytes = 0;
    uint32_t count = 0;

    pthread_mutex_lock(&drv->imagesMutex);
    const bool pruned = pruneOldestDetachedBackingImageLocked(drv, &bytes, &count);
    pthread_mutex_unlock(&drv->imagesMutex);
    return pruned;
}

static void directLogBackingImageSummary(const char *tag, const BackingImage *img) {
    if (tag == NULL || img == NULL) {
        return;
    }

    LOG(
        "%s backing=%p format=%d fourcc=0x%x size=%ux%u importedGpuCopy=%s epoch=%llu"
        " p0{fd=%d off=%d stride=%d mod=0x%llx size=%u array=%p mapped=%p}"
        " p1{fd=%d off=%d stride=%d mod=0x%llx size=%u array=%p mapped=%p}"
        " p2{fd=%d off=%d stride=%d mod=0x%llx size=%u array=%p mapped=%p}"
        " whole{array=%p pitch=%u rows=%u}"
        " tight{ptr=%p size=%llu pitch=%u rows=%u}",
        tag,
        (void *) img,
        img->format,
        img->fourcc,
        img->width,
        img->height,
        img->importedGpuCopy ? "yes" : "no",
        (unsigned long long) img->resourceEpoch,
        img->fds[0],
        img->offsets[0],
        img->strides[0],
        (unsigned long long) img->mods[0],
        img->size[0],
        (void *) img->arrays[0],
        (void *) img->cudaImages[0].mappedBuffer,
        img->fds[1],
        img->offsets[1],
        img->strides[1],
        (unsigned long long) img->mods[1],
        img->size[1],
        (void *) img->arrays[1],
        (void *) img->cudaImages[1].mappedBuffer,
        img->fds[2],
        img->offsets[2],
        img->strides[2],
        (unsigned long long) img->mods[2],
        img->size[2],
        (void *) img->arrays[2],
        (void *) img->cudaImages[2].mappedBuffer,
        (void *) img->directEncodeWholeFrameArray,
        img->directEncodeWholeFramePitch,
        img->directEncodeWholeFrameRows,
        (void *) img->directEncodeTightCudaBuffer,
        (unsigned long long) img->directEncodeTightCudaBufferSize,
        img->directEncodeTightCudaBufferPitch,
        img->directEncodeTightCudaBufferRows
    );
}

static NVFormat directSurfaceBackingFormat(const NVSurface *surface) {
    if (surface == NULL) {
        return NV_FORMAT_NONE;
    }

    if (surface->rtFormat == VA_RT_FORMAT_RGB32) {
        return NV_FORMAT_ARGB;
    }

    switch (surface->format) {
    case cudaVideoSurfaceFormat_P016:
        switch (surface->bitDepth) {
        case 10:
            return NV_FORMAT_P010;
        case 12:
            return NV_FORMAT_P012;
        default:
            return NV_FORMAT_P016;
        }

#if NVENCAPI_MAJOR_VERSION >= 13
    case cudaVideoSurfaceFormat_P216:
        return NV_FORMAT_P210;

    case cudaVideoSurfaceFormat_NV16:
        return NV_FORMAT_NV16;
#endif

    case cudaVideoSurfaceFormat_YUV444_16Bit:
        return NV_FORMAT_Q416;

    case cudaVideoSurfaceFormat_YUV444:
        return NV_FORMAT_444P;

    default:
        return NV_FORMAT_NV12;
    }
}

void direct_initBackingImageFds(BackingImage *img) {
    if (img == NULL) {
        return;
    }
    for (uint32_t i = 0; i < ARRAY_SIZE(img->fds); i++) {
        img->fds[i] = -1;
    }
}

static void findGPUIndexFromFd(NVDriver *drv) {
    //find the CUDA device id
    uint8_t drmUuid[16];
    get_device_uuid(&drv->driverContext, drmUuid);

    int gpuCount = 0;
    if (CHECK_CUDA_RESULT(drv->cu->cuDeviceGetCount(&gpuCount))) {
        return;
    }

    for (int i = 0; i < gpuCount; i++) {
        CUuuid uuid;
        if (!CHECK_CUDA_RESULT(drv->cu->cuDeviceGetUuid(&uuid, i))) {
            if (memcmp(drmUuid, uuid.bytes, 16) == 0) {
                drv->cudaGpuId = i;
                return;
            }
        }
    }

    //default to index 0
    drv->cudaGpuId = 0;
}

static void debug(EGLenum error,const char *command,EGLint messageType,EGLLabelKHR threadLabel,EGLLabelKHR objectLabel,const char* message) {
    LOG("[EGL] %s: %s", command, message);
}

static bool direct_initExporter(NVDriver *drv) {
    //this is only needed to see errors in firefox
    static const EGLAttrib debugAttribs[] = {EGL_DEBUG_MSG_WARN_KHR, EGL_TRUE, EGL_DEBUG_MSG_INFO_KHR, EGL_TRUE, EGL_NONE};
    const PFNEGLDEBUGMESSAGECONTROLKHRPROC eglDebugMessageControlKHR = (PFNEGLDEBUGMESSAGECONTROLKHRPROC) eglGetProcAddress("eglDebugMessageControlKHR");
    eglDebugMessageControlKHR(debug, debugAttribs);

    //make sure we have a drm fd
    if (drv->drmFd == -1) {
        int nvdGpu = drv->cudaGpuId;
        if (nvdGpu == -1) {
            // The default GPU is the first one we find.
            nvdGpu = 0;
        }

        int fd;
        int nvIdx = 0;
        uint8_t drmIdx = 128;
        char node[20] = {0, };
        do {
            LOG("Searching for GPU: %d %d %d", nvIdx, nvdGpu, drmIdx)
            snprintf(node, 20, "/dev/dri/renderD%d", drmIdx++);
            fd = open(node, O_RDWR|O_CLOEXEC);
            if (fd == -1) {
                LOG("Unable to find NVIDIA GPU %d", nvdGpu);
                return false;
            }

            if (!isNvidiaDrmFd(fd, true) || !checkModesetParameterFromFd(fd)) {
                backendCloseFd(fd, "direct_init_exporter_invalid_drm_fd");
                continue;
            }

            if (nvIdx != nvdGpu) {
                backendCloseFd(fd, "direct_init_exporter_skip_gpu");
                nvIdx++;
                continue;
            }
            break;
        } while (drmIdx < 128 + 16);

        drv->drmFd = fd;
        LOG("Found NVIDIA GPU %d at %s", nvdGpu, node);
    } else {
        if (!isNvidiaDrmFd(drv->drmFd, true) || !checkModesetParameterFromFd(drv->drmFd)) {
            return false;
        }

        //dup it so we can close it later and not effect firefox
        drv->drmFd = dup(drv->drmFd);
    }

    const bool ret = init_nvdriver(&drv->driverContext, drv->drmFd);

    //TODO this isn't really correct as we don't know if the driver version actually supports importing them
    //but we don't have an easy way to find out.
    drv->supports16BitSurface = true;
    drv->supports444Surface = true;
    findGPUIndexFromFd(drv);

    if (ret && drv->enableNvenc) {
        directConfigureExternalImport(drv);
    }

    return ret;
}

static void direct_releaseExporter(NVDriver *drv) {
    free_nvdriver(&drv->driverContext);
}

static void fillBackingImageClearRows(uint8_t *rows, size_t widthInBytes, uint32_t rowsCount, NVFormat format, uint32_t plane) {
    if (format == NV_FORMAT_ARGB) {
        for (uint32_t y = 0; y < rowsCount; y++) {
            uint8_t *row = rows + (size_t) y * widthInBytes;
            for (size_t x = 0; x + 3 < widthInBytes; x += 4) {
                row[x] = 0;
                row[x + 1] = 0;
                row[x + 2] = 0;
                row[x + 3] = 0xff;
            }
        }
        return;
    }

    if (formatsInfo[format].bppc == 1) {
        memset(rows, plane == 0 ? 16 : 128, widthInBytes * rowsCount);
        return;
    }

    const uint16_t value = plane == 0 ? 0x1000 : 0x8000;
    uint16_t *samples = (uint16_t*) rows;
    const size_t sampleCount = widthInBytes * rowsCount / sizeof(uint16_t);
    for (size_t i = 0; i < sampleCount; i++) {
        samples[i] = value;
    }
}

static bool clearBackingImagePlane(NVDriver *drv, BackingImage *img, uint32_t plane) {
    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    const NVFormatPlane *p = &fmtInfo->plane[plane];
    const uint32_t width = img->width >> p->ss.x;
    const uint32_t height = img->height >> p->ss.y;
    const size_t widthInBytes = (size_t) width * fmtInfo->bppc * p->channelCount;
    if (widthInBytes == 0 || height == 0) {
        return true;
    }

    const size_t maxChunkBytes = 8 * 1024 * 1024;
    uint32_t chunkRows = (uint32_t) (maxChunkBytes / widthInBytes);
    if (chunkRows == 0) {
        chunkRows = 1;
    }
    if (chunkRows > height) {
        chunkRows = height;
    }

    uint8_t *rows = NULL;
    while (chunkRows > 0) {
        rows = malloc(widthInBytes * chunkRows);
        if (rows != NULL) {
            break;
        }
        chunkRows /= 2;
    }
    if (rows == NULL) {
        LOG("Unable to allocate staging memory to clear BackingImage plane");
        return false;
    }

    fillBackingImageClearRows(rows, widthInBytes, chunkRows, img->format, plane);

    bool failed = false;
    for (uint32_t y = 0; y < height; y += chunkRows) {
        const uint32_t remainingRows = height - y;
        const uint32_t rowsToCopy = chunkRows < remainingRows ? chunkRows : remainingRows;
        CUDA_MEMCPY2D cpy = {
            .srcMemoryType = CU_MEMORYTYPE_HOST,
            .srcHost = rows,
            .srcPitch = widthInBytes,
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = img->arrays[plane],
            .dstY = y,
            .WidthInBytes = widthInBytes,
            .Height = rowsToCopy
        };
        if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy))) {
            failed = true;
            break;
        }
    }

    free(rows);
    return !failed;
}

static bool clearBackingImage(NVDriver *drv, BackingImage *img) {
    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (!clearBackingImagePlane(drv, img, i)) {
            return false;
        }
    }
    return true;
}

static BackingImage *direct_allocateBackingImage_perPlane(NVDriver *drv, NVSurface *surface, bool importedGpuCopy) {
    NVDriverImage driverImages[3] = { 0 };
    BackingImage *backingImage = calloc(1, sizeof(BackingImage));
    if (backingImage == NULL) {
        return NULL;
    }
    directInitBackingImage(backingImage, importedGpuCopy);
    directNoteBackingCreate(backingImage);

    // Separate object per plane -> the multi-object export/destroy paths handle it.
    backingImage->isSingleBuffer = false;
    for (int i = 0; i < 4; i++) {
        backingImage->fds[i] = -1;
    }

    backingImage->format = directSurfaceBackingFormat(surface);
    const NVFormatInfo *fmtInfo = &formatsInfo[backingImage->format];

    calculate_unified_image_layout(&drv->driverContext, driverImages, surface->width, surface->height,
                                   fmtInfo->bppc, fmtInfo->numPlanes, fmtInfo->plane);
    LOG_DEBUG("Allocating per-plane BackingImage: %p %ux%u", backingImage, surface->width, surface->height);

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        int memFd = -1, drmFd = -1;
        if (!alloc_buffer(&drv->driverContext, driverImages[i].memorySize, &driverImages[i], &memFd, &drmFd)) {
            goto fail;
        }

        const CUDA_EXTERNAL_MEMORY_HANDLE_DESC extMemDesc = {
            .type      = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD,
            .handle.fd = memFd,
            .flags     = 0,
            .size      = driverImages[i].memorySize
        };
        if (CHECK_CUDA_RESULT(drv->cu->cuImportExternalMemory(&backingImage->cudaImages[i].extMem, &extMemDesc))) {
            // memFd was consumed (and closed) by libcuda, even on failure.
            close(drmFd);
            goto fail;
        }
        // memFd is now owned by CUDA.
        backingImage->fds[i] = drmFd;
        cacheBackingImageFdStat(backingImage, (int) i);

        // EGL clamps the advertised block to the plane's next power-of-two GOB height.
        uint32_t blockHeight = 8U << driverImages[i].log2GobsPerBlockY;
        while (blockHeight > 8U && blockHeight / 2U >= driverImages[i].height) {
            blockHeight /= 2U;
        }
        CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mipmapArrayDesc = {
            .arrayDesc = {
                .Width = driverImages[i].width,
                .Height = driverImages[i].height > blockHeight ? driverImages[i].height : blockHeight,
                .Depth = 0,
                .Format = fmtInfo->bppc == 1 ? CU_AD_FORMAT_UNSIGNED_INT8 : CU_AD_FORMAT_UNSIGNED_INT16,
                .NumChannels = fmtInfo->plane[i].channelCount,
                .Flags = 0
            },
            .numLevels = 1,
            .offset = 0
        };
        if (CHECK_CUDA_RESULT(drv->cu->cuExternalMemoryGetMappedMipmappedArray(&backingImage->cudaImages[i].mipmapArray, backingImage->cudaImages[i].extMem, &mipmapArrayDesc))) {
            goto fail;
        }
        if (CHECK_CUDA_RESULT(drv->cu->cuMipmappedArrayGetLevel(&backingImage->arrays[i], backingImage->cudaImages[i].mipmapArray, 0))) {
            goto fail;
        }

        backingImage->strides[i] = driverImages[i].pitch;
        backingImage->mods[i] = driverImages[i].mods;
        backingImage->offsets[i] = 0;
        backingImage->size[i] = driverImages[i].memorySize;
    }

    backingImage->width = surface->width;
    backingImage->height = surface->height;
    backingImage->fourcc = fmtInfo->fourcc;

    if (!clearBackingImage(drv, backingImage)) {
        goto fail;
    }

    return backingImage;

fail:
    destroyBackingImage(drv, backingImage);
    return NULL;
}

static BackingImage *direct_allocateBackingImage_single(NVDriver *drv, NVSurface *surface, bool importedGpuCopy) {
    NVDriverImage driverImages[3] = { 0 };
    BackingImage *backingImage = calloc(1, sizeof(BackingImage));
    if (backingImage == NULL) {
        return NULL;
    }
    directInitBackingImage(backingImage, importedGpuCopy);
    directNoteBackingCreate(backingImage);

    backingImage->isSingleBuffer = true;
    for (int i = 0; i < 4; i++) {
        backingImage->fds[i] = -1;
    }

    backingImage->format = directSurfaceBackingFormat(surface);

    const NVFormatInfo *fmtInfo = &formatsInfo[backingImage->format];

    backingImage->totalSize = calculate_unified_image_layout(&drv->driverContext, driverImages, surface->width, surface->height,
                                                             fmtInfo->bppc, fmtInfo->numPlanes, fmtInfo->plane);
    LOG_DEBUG("Allocating single BackingImage: %p %ux%u = %u bytes", backingImage, surface->width, surface->height, backingImage->totalSize);

    int memFd = -1;
    int drmFd = -1;
    if (!alloc_buffer(&drv->driverContext, backingImage->totalSize, driverImages, &memFd, &drmFd)) {
        goto fail;
    }
    LOG_DEBUG("Allocate single Buffer: %d %d", memFd, drmFd);

    const CUDA_EXTERNAL_MEMORY_HANDLE_DESC extMemDesc = {
        .type      = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD,
        .handle.fd = memFd,
        .flags     = 0,
        .size      = backingImage->totalSize
    };

    LOG_DEBUG("Importing single memory to CUDA");
    if (CHECK_CUDA_RESULT(drv->cu->cuImportExternalMemory(&backingImage->extMem, &extMemDesc))) {
        memFd = -1; // consumed (and closed) by libcuda, even on failure
        goto fail;
    }

    memFd = -1;

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        // The single buffer is exported under one DRM modifier that carries a
        // single block height (log2GobsPerBlockY, the max across all planes).
        // CUDA, however, derives a plane's block-linear layout from the array
        // height it is handed, so a shorter plane (e.g. NV12 chroma when the
        // coded height is ~86-170px, as at 144p) would be tiled with a smaller
        // block than the modifier advertises. The importer then detiles that
        // plane with the wrong block height and the chroma turns green. Create
        // the array at the block-aligned height (memorySize / pitch) so CUDA
        // lays every plane out with the same block height the modifier reports.
        const uint32_t alignedHeight = driverImages[i].pitch != 0 ?
            driverImages[i].memorySize / driverImages[i].pitch : driverImages[i].height;
        CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mipmapArrayDesc = {
            .arrayDesc = {
                .Width = driverImages[i].width,
                .Height = alignedHeight,
                .Depth = 0,
                .Format = fmtInfo->bppc == 1 ? CU_AD_FORMAT_UNSIGNED_INT8 : CU_AD_FORMAT_UNSIGNED_INT16,
                .NumChannels = fmtInfo->plane[i].channelCount,
                .Flags = 0
            },
            .numLevels = 1,
            .offset = driverImages[i].offset
        };

        if (CHECK_CUDA_RESULT(drv->cu->cuExternalMemoryGetMappedMipmappedArray(&backingImage->cudaImages[i].mipmapArray, backingImage->extMem, &mipmapArrayDesc))) {
            goto fail;
        }

        if (CHECK_CUDA_RESULT(drv->cu->cuMipmappedArrayGetLevel(&backingImage->arrays[i], backingImage->cudaImages[i].mipmapArray, 0))) {
            goto fail;
        }
    }

    backingImage->width = surface->width;
    backingImage->height = surface->height;
    backingImage->fourcc = fmtInfo->fourcc;
    backingImage->fds[0] = drmFd;
    drmFd = -1;
    cacheBackingImageFdStat(backingImage, 0);
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        backingImage->strides[i] = driverImages[i].pitch;
        backingImage->mods[i] = driverImages[i].mods;
        backingImage->offsets[i] = driverImages[i].offset;
        backingImage->size[i] = driverImages[i].memorySize;
    }
    if (!clearBackingImage(drv, backingImage)) {
        goto fail;
    }

    return backingImage;

fail:
    if (memFd >= 0) {
        close(memFd);
    }
    if (drmFd >= 0) {
        close(drmFd);
    }

    destroyBackingImage(drv, backingImage);
    return NULL;
}

BackingImage *direct_allocateBackingImage(NVDriver *drv, NVSurface *surface, bool importedGpuCopy) {
    if (surface->rtFormat != VA_RT_FORMAT_RGB32) {
        if (nvdSingleBufferForced()) {
            return direct_allocateBackingImage_single(drv, surface, importedGpuCopy);
        }
        return direct_allocateBackingImage_perPlane(drv, surface, importedGpuCopy);
    }

    NVDriverImage driverImages[3] = { 0 };
    BackingImage *backingImage = calloc(1, sizeof(BackingImage));
    if (backingImage == NULL) {
        return NULL;
    }
    directInitBackingImage(backingImage, importedGpuCopy);
    directNoteBackingCreate(backingImage);
    direct_initBackingImageFds(backingImage);

    backingImage->format = directSurfaceBackingFormat(surface);

    const NVFormatInfo *fmtInfo = &formatsInfo[backingImage->format];
    const NVFormatPlane *p = fmtInfo->plane;
    backingImage->fourcc = fmtInfo->fourcc;
    backingImage->width = surface->width;
    backingImage->height = surface->height;

    LOG_DEBUG("Allocating BackingImages: %p %dx%d", backingImage, surface->width, surface->height);
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (!alloc_image(&drv->driverContext,
                         surface->width >> p[i].ss.x,
                         surface->height >> p[i].ss.y,
                         p[i].channelCount,
                         8 * fmtInfo->bppc,
                         p[i].fourcc,
                         &driverImages[i])) {
            goto bail;
        }
    }
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (!import_to_cuda(drv, &driverImages[i], 8 * fmtInfo->bppc, p[i].channelCount, &backingImage->cudaImages[i], &backingImage->arrays[i]))
            goto bail;
    }

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        backingImage->fds[i] = driverImages[i].drmFd;
        cacheBackingImageFdStat(backingImage, (int) i);
        backingImage->strides[i] = driverImages[i].pitch;
        backingImage->mods[i] = driverImages[i].mods;
        backingImage->size[i] = driverImages[i].memorySize;
    }

    // alloc_image() may leave auxiliary NV FDs that are not needed after
    // successful CUDA import. Close them here so they do not outlive the
    // backing image lifecycle.
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (driverImages[i].nvFd > 0 &&
            driverImages[i].nvFd != driverImages[i].drmFd) {
            backendCloseFd(driverImages[i].nvFd, "direct_allocate_backing_release_nvfd");
            driverImages[i].nvFd = 0;
        }

    }

    return backingImage;

bail:
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (driverImages[i].nvFd != 0) {
            backendCloseFd(driverImages[i].nvFd, "direct_allocate_backing_fail_nvfd");
        }

        if (driverImages[i].drmFd != 0 &&
            driverImages[i].drmFd != driverImages[i].nvFd) {
            backendCloseFd(driverImages[i].drmFd, "direct_allocate_backing_fail_drmfd");
        }
    }

    if (backingImage != NULL) {
        destroyBackingImage(drv, backingImage);
    }

    return NULL;
}

void destroyBackingImage(NVDriver *drv, BackingImage *img) {
    if (img == NULL) {
        return;
    }

    directNoteBackingDestroy(img);
    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    if (img->surface != NULL) {
        img->surface->backingImage = NULL;
    }
    if (img->borrowedBackingImage != NULL && atomic_load(&img->borrowedBackingImage->borrowCount) > 0) {
        atomic_fetch_sub(&img->borrowedBackingImage->borrowCount, 1);
        img->borrowedBackingImage = NULL;
    }

    if (img->externalMapping != NULL) {
        munmap(img->externalMapping, img->externalMappingSize);
        img->externalMapping = NULL;
        img->externalMappingSize = 0;
    }
    if (img->externalDevicePtr != 0) {
        CHECK_CUDA_RESULT(drv->cu->cuMemFree(img->externalDevicePtr));
        img->externalDevicePtr = 0;
        img->externalDeviceSize = 0;
    }

    directReleaseWholeFrameNv12CudaArray(drv, img, "destroyBackingImage");

    if (!img->borrowedCudaResources) {
        for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
            if (img->arrays[i] != NULL) {
                CHECK_CUDA_RESULT(drv->cu->cuArrayDestroy(img->arrays[i]));
            }

            img->cudaImages[i].mappedBuffer = 0;
            img->cudaImages[i].mappedBufferSize = 0;
            if (img->cudaImages[i].mipmapArray != NULL) {
                CHECK_CUDA_RESULT(drv->cu->cuMipmappedArrayDestroy(img->cudaImages[i].mipmapArray));
            }

            if (img->cudaImages[i].extMem != NULL) {
                bool alreadyDestroyed = false;
                for (uint32_t j = 0; j < i; j++) {
                    if (img->cudaImages[j].extMem == img->cudaImages[i].extMem) {
                        alreadyDestroyed = true;
                        break;
                    }
                }
                if (!alreadyDestroyed) {
                    CUresult destroyResult = drv->cu->cuDestroyExternalMemory(img->cudaImages[i].extMem);
                    CHECK_CUDA_RESULT(destroyResult);
                    directReleaseCudaImportedFd(&img->cudaImages[i], "destroyBackingImage");
                } else {
                    img->cudaImages[i].importedFd = -1;
                }
            }
        }

        if (img->extMem != NULL) {
            CHECK_CUDA_RESULT(drv->cu->cuDestroyExternalMemory(img->extMem));
            img->extMem = NULL;
        }
    }

    // Keep retained local dma-buf duplicates alive until CUDA has fully torn
    // down every imported external-memory object that depends on them.
    for (int i = 0; i < 4; i++) {
        if (img->fds[i] >= 0) {
            backendCloseFd(img->fds[i], "direct_destroy_backing_fd");
            img->fds[i] = -1;
        }
    }

    if (img->syncInitialized) {
        if (img->writesDone != NULL) {
            CHECK_CUDA_RESULT(drv->cu->cuEventDestroy(img->writesDone));
        }
        pthread_cond_destroy(&img->cond);
        pthread_mutex_destroy(&img->mutex);
    }

    memset(img, 0, sizeof(BackingImage));
    free(img);
}

static void directReleaseBackingCudaViews(NVDriver *drv, BackingImage *img, const char *reason) {
    if (drv == NULL || img == NULL) {
        return;
    }

    directReleaseWholeFrameNv12CudaArray(drv, img, reason);

    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (img->arrays[i] != NULL) {
            CHECK_CUDA_RESULT(drv->cu->cuArrayDestroy(img->arrays[i]));
            img->arrays[i] = NULL;
        }
        img->cudaImages[i].mappedBuffer = 0;
        img->cudaImages[i].mappedBufferSize = 0;

        if (img->cudaImages[i].mipmapArray != NULL) {
            CHECK_CUDA_RESULT(drv->cu->cuMipmappedArrayDestroy(img->cudaImages[i].mipmapArray));
            img->cudaImages[i].mipmapArray = NULL;
        }

        if (img->cudaImages[i].extMem != NULL) {
            bool alreadyDestroyed = false;
            for (uint32_t j = 0; j < i; j++) {
                if (img->cudaImages[j].extMem == img->cudaImages[i].extMem) {
                    alreadyDestroyed = true;
                    break;
                }
            }
            if (!alreadyDestroyed) {
                CUresult destroyResult = drv->cu->cuDestroyExternalMemory(img->cudaImages[i].extMem);
                CHECK_CUDA_RESULT(destroyResult);
                directReleaseCudaImportedFd(&img->cudaImages[i], reason != NULL ? reason : "releaseBackingCudaViews");
            } else {
                img->cudaImages[i].importedFd = -1;
            }
            img->cudaImages[i].extMem = NULL;
        }
    }
}

static bool directRestoreBackingCudaViews(NVDriver *drv, BackingImage *img, const char *reason) {
    if (drv == NULL || img == NULL) {
        return false;
    }

    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (img->arrays[i] != NULL || img->cudaImages[i].mappedBuffer != 0) {
            continue;
        }
        if (img->fds[i] < 0) {
            LOG(
                "cannot restore backing CUDA view: missing retained fd plane=%u reason=%s",
                i,
                reason != NULL ? reason : "(null)"
            );
            return false;
        }

        const NVFormatPlane *plane = &fmtInfo->plane[i];
        int importFd = convertDmabufFdToNvFd(
            img->fds[i],
            drv->driverContext.drmFd,
            drv->driverContext.nvctlFd,
            drv->driverContext.driverMajorVersion
        );
        if (importFd < 0) {
            LOG(
                "cannot restore backing CUDA view: convertDmabufFdToNvFd failed plane=%u retained_fd=%d reason=%s",
                i,
                img->fds[i],
                reason != NULL ? reason : "(null)"
            );
            return false;
        }

        NVDriverImage importImage = {
            .nvFd = importFd,
            .drmFd = img->fds[i],
            .useDmaBufHandle = false,
            .width = img->width >> plane->ss.x,
            .height = img->height >> plane->ss.y,
            .mods = img->mods[i],
            .memorySize = img->size[i],
            .offset = img->offsets[i],
            .pitch = img->strides[i],
            .fourcc = plane->fourcc
        };

        if (!import_to_cuda(
                drv,
                &importImage,
                8 * fmtInfo->bppc,
                plane->channelCount,
                &img->cudaImages[i],
                &img->arrays[i])) {
            if (importImage.nvFd > 0) {
                backendCloseFd(importImage.nvFd, "restore_backing_cuda_view_fail_nvfd");
            }

            directReleaseBackingCudaViews(drv, img, "restore_backing_cuda_view_rollback");
            return false;
        }
    }

    return true;
}

void direct_attachBackingImageToSurface(NVDriver *drv, NVSurface *surface, BackingImage *img) {
    bool tracked = false;
    pthread_mutex_lock(&drv->imagesMutex);
    ARRAY_FOR_EACH(BackingImage*, existing, &drv->images)
        if (existing == img) {
            tracked = true;
            break;
        }
    END_FOR_EACH
    if (!tracked) {
        add_element(&drv->images, img);
    }
    img->detachedSerial = 0;
    pthread_mutex_unlock(&drv->imagesMutex);

    surface->backingImage = img;
    img->surface = surface;
    nvBackingImageStoreSurfaceColorMetadata(img, surface);
    directLogBackingImageSummary("attach_surface", img);
}

static void direct_detachBackingImageFromSurface(NVDriver *drv, NVSurface *surface) {
    if (surface->backingImage == NULL) {
        return;
    }

    BackingImage *img = surface->backingImage;
    if (img->isExternalBuffer || img->borrowedCudaResources) {
        const bool wasBorrowed = img->borrowedBackingImage != NULL;
        pthread_mutex_lock(&drv->imagesMutex);
        ARRAY_FOR_EACH(BackingImage*, existing, &drv->images)
            if (existing == img) {
                remove_element_at(&drv->images, existing_idx);
                break;
            }
        END_FOR_EACH
        pthread_mutex_unlock(&drv->imagesMutex);

        destroyBackingImage(drv, img);
        surface->backingImage = NULL;
        if (wasBorrowed) {
            pruneDetachedBackingImagesToLimits(drv);
        }
        return;
    }

    pthread_mutex_lock(&drv->imagesMutex);
    img->surface = NULL;
    img->detachedSerial = ++drv->detachedBackingImageSerial;
    surface->backingImage = NULL;
    pthread_mutex_unlock(&drv->imagesMutex);

    pruneDetachedBackingImagesToLimits(drv);
}

static void direct_destroyAllBackingImage(NVDriver *drv) {
    pthread_mutex_lock(&drv->imagesMutex);

    ARRAY_FOR_EACH_REV(BackingImage*, it, &drv->images)
        destroyBackingImage(drv, it);
        remove_element_at(&drv->images, it_idx);
    END_FOR_EACH

    pthread_mutex_unlock(&drv->imagesMutex);
}

void directPurgeOldImportGpuCopyBackings(NVDriver *drv) {
    if (drv == NULL) {
        return;
    }

    const uint64_t currentEpoch = directCurrentResourceEpochValue();

    pthread_mutex_lock(&drv->objectCreationMutex);

    ARRAY_FOR_EACH(Object, obj, &drv->objects)
        if (obj == NULL || obj->type != OBJECT_TYPE_SURFACE || obj->obj == NULL) {
            continue;
        }

        NVSurface *surface = (NVSurface *) obj->obj;
        BackingImage *img = surface->backingImage;
        if (img != NULL &&
            img->resourceEpoch < currentEpoch &&
            directIsImportGpuCopyBacking(img)) {
            destroyBackingImage(drv, img);
        }
    END_FOR_EACH

    pthread_mutex_unlock(&drv->objectCreationMutex);
}

void directReleaseOldImportGpuCopyBackingCudaViews(NVDriver *drv) {
    if (drv == NULL) {
        return;
    }

    const uint64_t currentEpoch = directCurrentResourceEpochValue();

    pthread_mutex_lock(&drv->objectCreationMutex);

    ARRAY_FOR_EACH(Object, obj, &drv->objects)
        if (obj == NULL || obj->type != OBJECT_TYPE_SURFACE || obj->obj == NULL) {
            continue;
        }

        NVSurface *surface = (NVSurface *) obj->obj;
        BackingImage *img = surface->backingImage;
        if (img != NULL &&
            img->resourceEpoch < currentEpoch &&
            directIsImportGpuCopyBacking(img) &&
            img->arrays[0] != NULL) {
            directReleaseBackingCudaViews(drv, img, "release_old_import_gpu_copy_cuda_views");
        }
    END_FOR_EACH

    pthread_mutex_unlock(&drv->objectCreationMutex);
}

static bool copyFrameToSurface(NVDriver *drv, CUdeviceptr ptr, NVSurface *surface, uint32_t pitch) {
    if (surface->rtFormat == VA_RT_FORMAT_RGB32) {
        if (surface->format != cudaVideoSurfaceFormat_YUV444 &&
            surface->format != cudaVideoSurfaceFormat_YUV444_16Bit) {
            LOG("RGB32 export expects YUV444 decode output, got surface format=%d", surface->format);
            return false;
        }
        if (surface->backingImage == NULL || surface->backingImage->arrays[0] == NULL) {
            LOG("RGB32 export has no backing image/array");
            return false;
        }

        const uint32_t bytesPerSample =
            (surface->format == cudaVideoSurfaceFormat_YUV444_16Bit || surface->bitDepth > 8) ? 2 : 1;
        const uint32_t srcPlanePitchBytes = surface->width * bytesPerSample;
        if (pitch < srcPlanePitchBytes) {
            LOG("RGB32 export invalid pitch=%u (required >= %u)", pitch, srcPlanePitchBytes);
            return false;
        }

        const size_t planeBytes = (size_t)srcPlanePitchBytes * surface->height;
        const size_t argbBytes = (size_t)surface->width * surface->height * 4;
        uint8_t *yPlane = malloc(planeBytes);
        uint8_t *uPlane = malloc(planeBytes);
        uint8_t *vPlane = malloc(planeBytes);
        uint32_t *argb = (uint32_t *)malloc(argbBytes);
        if (yPlane == NULL || uPlane == NULL || vPlane == NULL || argb == NULL) {
            LOG("RGB32 export allocation failed");
            free(yPlane);
            free(uPlane);
            free(vPlane);
            free(argb);
            return false;
        }

        const size_t planeOffsetBytes = (size_t)pitch * surface->height;
        uint8_t *planes[3] = {yPlane, uPlane, vPlane};
        for (uint32_t i = 0; i < 3; i++) {
            CUDA_MEMCPY2D copyPlane = {
                .srcMemoryType = CU_MEMORYTYPE_DEVICE,
                .srcDevice = ptr + (CUdeviceptr)(i * planeOffsetBytes),
                .srcPitch = pitch,
                .dstMemoryType = CU_MEMORYTYPE_HOST,
                .dstHost = planes[i],
                .dstPitch = srcPlanePitchBytes,
                .WidthInBytes = srcPlanePitchBytes,
                .Height = surface->height
            };
            if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&copyPlane))) {
                free(yPlane);
                free(uPlane);
                free(vPlane);
                free(argb);
                return false;
            }
        }

        const uint32_t sampleX = surface->width > 1 ? surface->width / 2 : 0;
        const uint32_t sampleY = surface->height > 1 ? surface->height / 2 : 0;
        uint8_t y00 = 0, yMid = 0, u00 = 0, uMid = 0, v00 = 0, vMid = 0;
        if (bytesPerSample == 1) {
            y00 = yPlane[0];
            yMid = yPlane[(size_t)sampleY * srcPlanePitchBytes + sampleX];
            u00 = uPlane[0];
            uMid = uPlane[(size_t)sampleY * srcPlanePitchBytes + sampleX];
            v00 = vPlane[0];
            vMid = vPlane[(size_t)sampleY * srcPlanePitchBytes + sampleX];
        } else {
            const uint16_t *y16 = (const uint16_t *)yPlane;
            const uint16_t *u16 = (const uint16_t *)uPlane;
            const uint16_t *v16 = (const uint16_t *)vPlane;
            const size_t sampleIdx = (size_t)sampleY * surface->width + sampleX;
            y00 = (uint8_t)(y16[0] >> 8);
            yMid = (uint8_t)(y16[sampleIdx] >> 8);
            u00 = (uint8_t)(u16[0] >> 8);
            uMid = (uint8_t)(u16[sampleIdx] >> 8);
            v00 = (uint8_t)(v16[0] >> 8);
            vMid = (uint8_t)(v16[sampleIdx] >> 8);
        }
        LOG(
            "RGB32 export YUV samples: pitch=%u planePitch=%u y00=%u yMid=%u u00=%u uMid=%u v00=%u vMid=%u",
            pitch,
            srcPlanePitchBytes,
            y00,
            yMid,
            u00,
            uMid,
            v00,
            vMid
        );

        for (uint32_t py = 0; py < surface->height; py++) {
            for (uint32_t px = 0; px < surface->width; px++) {
                uint8_t yv = 0;
                uint8_t uv = 128;
                uint8_t vv = 128;

                if (bytesPerSample == 1) {
                    const size_t idx = (size_t)py * srcPlanePitchBytes + px;
                    yv = yPlane[idx];
                    uv = uPlane[idx];
                    vv = vPlane[idx];
                } else {
                    const size_t idx = (size_t)py * surface->width + px;
                    yv = (uint8_t)(((const uint16_t *)yPlane)[idx] >> 8);
                    uv = (uint8_t)(((const uint16_t *)uPlane)[idx] >> 8);
                    vv = (uint8_t)(((const uint16_t *)vPlane)[idx] >> 8);
                }

                const int c = yv > 16 ? (int)yv - 16 : 0;
                const int d = (int)uv - 128;
                const int e = (int)vv - 128;
                int r = (298 * c + 409 * e + 128) >> 8;
                int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
                int b = (298 * c + 516 * d + 128) >> 8;
                if (r < 0) r = 0; else if (r > 255) r = 255;
                if (g < 0) g = 0; else if (g > 255) g = 255;
                if (b < 0) b = 0; else if (b > 255) b = 255;

                argb[(size_t)py * surface->width + px] =
                    0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            }
        }
        LOG(
            "RGB32 export ARGB samples: p00=0x%08x pMid=0x%08x",
            argb[0],
            argb[(size_t)sampleY * surface->width + sampleX]
        );

        CUDA_MEMCPY2D copyArgb = {
            .srcMemoryType = CU_MEMORYTYPE_HOST,
            .srcHost = argb,
            .srcPitch = surface->width * 4,
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = surface->backingImage->arrays[0],
            .Height = surface->height,
            .WidthInBytes = surface->width * 4
        };
        const bool ok = !CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&copyArgb));
        free(yPlane);
        free(uPlane);
        free(vPlane);
        free(argb);
        if (!ok) {
            return false;
        }

        pthread_mutex_lock(&surface->mutex);
        surface->resolving = 0;
        pthread_cond_signal(&surface->cond);
        pthread_mutex_unlock(&surface->mutex);
        return true;
    }

    const NVFormatInfo *fmtInfo = &formatsInfo[surface->backingImage->format];
    uint32_t y = 0;

    // For the host-mapped external surface fallback we stage each plane through
    // a host buffer. Plane 0 (luma) is always the largest, so allocate one
    // buffer sized to it up front and reuse it for every plane instead of
    // malloc/free per plane on every resolved frame.
    uint8_t *stagingPlane = NULL;
    if (surface->backingImage->externalMapping != NULL) {
        const uint32_t stagingBytes = surface->width * fmtInfo->bppc * fmtInfo->plane[0].channelCount * surface->height;
        stagingPlane = malloc(stagingBytes);
        if (stagingPlane == NULL) {
            return false;
        }
    }

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        const NVFormatPlane *p = &fmtInfo->plane[i];
        const uint32_t widthInBytes = (surface->width >> p->ss.x) * fmtInfo->bppc * p->channelCount;
        const uint32_t height = surface->height >> p->ss.y;
        if (surface->backingImage->externalMapping != NULL) {
            CUDA_MEMCPY2D cpy = {
                .srcMemoryType = CU_MEMORYTYPE_DEVICE,
                .srcDevice = ptr,
                .srcY = y,
                .srcPitch = pitch,
                .dstMemoryType = CU_MEMORYTYPE_HOST,
                .dstHost = stagingPlane,
                .dstPitch = widthInBytes,
                .Height = height,
                .WidthInBytes = widthInBytes
            };
            bool failed = CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy));
            if (!failed) {
                uint8_t *dst = (uint8_t*) surface->backingImage->externalMapping + surface->backingImage->offsets[i];
                for (uint32_t row = 0; row < height; row++) {
                    memcpy(dst + (size_t) row * surface->backingImage->strides[i],
                           stagingPlane + (size_t) row * widthInBytes,
                           widthInBytes);
                }
            }
            if (failed) {
                free(stagingPlane);
                return false;
            }
            y += height;
            continue;
        }

        CUDA_MEMCPY2D cpy = {
            .srcMemoryType = CU_MEMORYTYPE_DEVICE,
            .srcDevice = ptr,
            .srcY = y,
            .srcPitch = pitch,
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = surface->backingImage->arrays[i],
            .Height = height,
            .WidthInBytes = widthInBytes
        };
        if (i == fmtInfo->numPlanes - 1) {
            CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy));
        } else {
            CHECK_CUDA_RESULT(drv->cu->cuMemcpy2DAsync(&cpy, 0));
        }
        y += height;
    }

    free(stagingPlane);

    //the host-staging path above is already synchronous
    if (surface->backingImage->externalMapping == NULL) {
        nvSurfaceRecordWrites(drv, surface);
    }

    //notify anyone waiting for us to be resolved
    pthread_mutex_lock(&surface->mutex);
    surface->resolving = 0;
    pthread_cond_broadcast(&surface->cond);
    pthread_mutex_unlock(&surface->mutex);

    return true;
}

static bool direct_realiseSurface(NVDriver *drv, NVSurface *surface) {
    //make sure we're the only thread updating this surface
    pthread_mutex_lock(&surface->mutex);
    //check again to see if it's just been created
    if (surface->backingImage == NULL) {
        //try to find a free surface
        pruneDetachedBackingImagesToLimits(drv);
        BackingImage *img = direct_allocateBackingImage(drv, surface, false);
        if (img == NULL) {
            // Allocation failed, typically under VRAM pressure. Reclaim detached
            // backing images oldest-first, retrying the allocation after each
            // one, instead of destroying the whole detached cache at once. The
            // most-recently-detached images are the most likely to still have
            // their exported dma-buf in flight in the client (or about to be
            // re-imported across a codec/format switch); freeing those out from
            // under the client corrupts the displayed frame. Oldest-first with a
            // retry between each prune frees only what this allocation needs and
            // keeps the recent frames alive.
            uint32_t reclaimed = 0;
            while (img == NULL && pruneOldestReclaimableDetachedBackingImage(drv)) {
                reclaimed++;
                img = direct_allocateBackingImage(drv, surface, false);
            }
            if (reclaimed > 0 && img != NULL) {
                LOG("Reclaimed %u detached BackingImage(s) oldest-first after allocation failure", reclaimed)
            }
            if (img == NULL) {
                LOG("Unable to realise surface: %p (%d)", surface, surface->pictureIdx)
                pthread_mutex_unlock(&surface->mutex);
                return false;
            }
        }

        direct_attachBackingImageToSurface(drv, surface, img);
    } else if (surface->backingImage->arrays[0] == NULL &&
               surface->backingImage->cudaImages[0].mappedBuffer == 0) {
        if (!directRestoreBackingCudaViews(drv, surface->backingImage, "realiseSurface_restore")) {
            LOG("Unable to restore surface backing CUDA views: %p (%d)", surface, surface->pictureIdx)
            pthread_mutex_unlock(&surface->mutex);
            return false;
        }
    }
    pthread_mutex_unlock(&surface->mutex);

    return true;
}

static BackingImage *resolveSyncImage(BackingImage *img) {
    if (img != NULL && img->borrowedBackingImage != NULL) {
        return img->borrowedBackingImage;
    }
    return img;
}

static void finishSurfaceResolve(NVSurface *surface) {
    pthread_mutex_lock(&surface->mutex);
    surface->resolving = 0;
    pthread_cond_broadcast(&surface->cond);
    pthread_mutex_unlock(&surface->mutex);
}

static bool direct_exportCudaPtr(NVDriver *drv, CUdeviceptr ptr, NVSurface *surface, uint32_t pitch) {
    if (!direct_realiseSurface(drv, surface)) {
        finishSurfaceResolve(surface);
        return false;
    }

    if (ptr != 0) {
        BackingImage *img = surface->backingImage;
        BackingImage *syncImg = resolveSyncImage(img);
        if (syncImg != NULL && syncImg->syncInitialized) {
            pthread_mutex_lock(&syncImg->mutex);
            syncImg->resolving = true;
            pthread_mutex_unlock(&syncImg->mutex);
        }
        nvStatsIncrement(drv, NV_STAT_EXPORT_COPIES);
        if (img != NULL && img->externalMapping != NULL) {
            nvStatsIncrement(drv, NV_STAT_EXPORT_HOST_COPIES);
        }
        nvBackingImageStoreSurfaceColorMetadata(img, surface);
        bool copied = copyFrameToSurface(drv, ptr, surface, pitch);
        if (syncImg != NULL && syncImg->syncInitialized) {
            pthread_mutex_lock(&syncImg->mutex);
            syncImg->resolving = false;
            pthread_cond_broadcast(&syncImg->cond);
            pthread_mutex_unlock(&syncImg->mutex);
        }
        if (!copied) {
            finishSurfaceResolve(surface);
            return false;
        }
    } else {
        LOG("exporting with null ptr")
    }

    return true;
}

static bool direct_fillExportDescriptor(NVDriver *drv, NVSurface *surface, VADRMPRIMESurfaceDescriptor *desc) {
    const BackingImage *img = surface->backingImage;
    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];

    nvBackingImageStoreSurfaceColorMetadata(surface->backingImage, surface);

    // VADRMPRIMESurfaceDescriptor::fourcc must be VA_FOURCC_*.
    // Per-layer DRM formats are provided in layers[].drm_format. Describe
    // 12-bit surfaces as P016 because P012 and P016 share the same two-plane
    // 16-bit-container layout, while some importers reject P012.
    desc->fourcc = fmtInfo->vaFormat.fourcc == VA_FOURCC_P012
        ? VA_FOURCC_P016
        : fmtInfo->vaFormat.fourcc;
    desc->width = surface->width;
    desc->height = surface->height;

    desc->num_layers = fmtInfo->numPlanes;
    for (uint32_t i = 0; i < ARRAY_SIZE(desc->objects); i++) {
        desc->objects[i].fd = -1;
    }

    nvStatsIncrement(drv, NV_STAT_EXPORT_DESCRIPTORS);
    if (img->isSingleBuffer) {
        nvStatsIncrement(drv, NV_STAT_EXPORT_DESCRIPTORS_SINGLE);
        if (img->fds[0] < 0) {
            LOG("cannot export single-buffer surface: invalid source fd=%d", img->fds[0]);
            goto fail;
        }

        desc->num_objects = 1;
        desc->objects[0].fd = dup(img->fds[0]);
        if (desc->objects[0].fd < 0) {
            LOG("failed to duplicate single-buffer export fd=%d errno=%d", img->fds[0], errno);
            goto fail;
        }
        desc->objects[0].size = img->totalSize;
        desc->objects[0].drm_format_modifier = img->mods[0];

        for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
            desc->layers[i].drm_format = fmtInfo->plane[i].fourcc;
            desc->layers[i].num_planes = 1;
            desc->layers[i].object_index[0] = 0;
            desc->layers[i].offset[0] = img->offsets[i];
            desc->layers[i].pitch[0] = img->strides[i];
        }
    } else {
        nvStatsIncrement(drv, NV_STAT_EXPORT_DESCRIPTORS_MULTI);
        desc->num_objects = fmtInfo->numPlanes;

        for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
            const NVFormatPlane *plane = &fmtInfo->plane[i];
            const uint32_t planeHeight = img->height >> plane->ss.y;
            const uint64_t minPlaneSize =
                (uint64_t)img->offsets[i] + ((uint64_t)img->strides[i] * planeHeight);
            uint64_t objectSize = img->size[i];
            if (objectSize < minPlaneSize) {
                objectSize = minPlaneSize;
            }
            if (objectSize > UINT32_MAX) {
                objectSize = UINT32_MAX;
            }

            if (img->fds[i] < 0) {
                LOG("cannot export plane=%u: invalid source fd=%d", i, img->fds[i]);
                goto fail;
            }
            desc->objects[i].fd = dup(img->fds[i]);
            if (desc->objects[i].fd < 0) {
                LOG("failed to duplicate export fd plane=%u src_fd=%d errno=%d", i, img->fds[i], errno);
                goto fail;
            }
            desc->objects[i].size = (uint32_t)objectSize;
            desc->objects[i].drm_format_modifier = img->mods[i];

            desc->layers[i].drm_format = plane->fourcc;
            desc->layers[i].num_planes = 1;
            desc->layers[i].object_index[0] = i;
            desc->layers[i].offset[0] = img->offsets[i];
            desc->layers[i].pitch[0] = img->strides[i];
        }
    }

    return true;

fail:
    for (uint32_t i = 0; i < ARRAY_SIZE(desc->objects); i++) {
        if (desc->objects[i].fd >= 0) {
            backendCloseFd(desc->objects[i].fd, "direct_export_descriptor_fail");
            desc->objects[i].fd = -1;
        }
    }
    desc->num_objects = 0;
    desc->num_layers = 0;
    return false;
}

const NVBackend DIRECT_BACKEND = {
    .name = "direct",
    .initExporter = direct_initExporter,
    .releaseExporter = direct_releaseExporter,
    .exportCudaPtr = direct_exportCudaPtr,
    .importExternalSurface = direct_importExternalSurface,
    .detachBackingImageFromSurface = direct_detachBackingImageFromSurface,
    .realiseSurface = direct_realiseSurface,
    .fillExportDescriptor = direct_fillExportDescriptor,
    .destroyAllBackingImage = direct_destroyAllBackingImage,
    .pruneDetachedBackingImages = pruneDetachedBackingImagesToLimits
};
