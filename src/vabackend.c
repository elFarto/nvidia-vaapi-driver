#define _GNU_SOURCE

#include "vabackend.h"
#include "backend-common.h"
#include "kernels.h"
#include "encode.h"
#include "surface-import.h"
#include "driver-private.h"

#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/param.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include <va/va_backend.h>
#include <va/va_backend_vpp.h>
#include <va/va_drmcommon.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#include <va/va_enc_av1.h>

#include <drm_fourcc.h>

#include <unistd.h>
#include <sys/types.h>
#include <stdarg.h>
#include <dlfcn.h>

#include <time.h>

#ifndef CUDA_ARRAY3D_SURFACE_LDST
// nvEncodeAPI.h documents this flag for CUDAARRAY input, but the slim
// ffnvcodec dynlink headers used here do not always define it.
#define CUDA_ARRAY3D_SURFACE_LDST 0x02u
#endif

#ifndef VA_FOURCC_NV16
#define VA_FOURCC_NV16 0x3631564e
#endif

#ifndef VA_FOURCC_P210
#define VA_FOURCC_P210 0x30313250
#endif

#define VA_ENC_PACKED_HEADER_MISC_MASK_VALUE 0x80000000u

#ifndef __has_builtin
#define __has_builtin(x) 0
#endif

#ifndef __has_include
#define __has_include(x) 0
#endif

#ifndef CU_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_FD
#define CU_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_FD ((CUexternalMemoryHandleType)7)
#endif

#if __has_include(<pthread_np.h>)
#include <pthread_np.h>
#define gettid pthread_getthreadid_np
#define HAVE_GETTID 1
#endif

#ifndef HAVE_GETTID
#include <sys/syscall.h>
/* Bionic and glibc >= 2.30 declare gettid() system call wrapper in unistd.h and
 * has a definition for it */
#ifdef __BIONIC__
#define HAVE_GETTID 1
#elif !defined(__GLIBC_PREREQ)
#define HAVE_GETTID 0
#elif !__GLIBC_PREREQ(2,30)
#define HAVE_GETTID 0
#else
#define HAVE_GETTID 1
#endif
#endif

pid_t nv_gettid(void)
{
#if HAVE_GETTID
    return gettid();
#else
    return syscall(__NR_gettid);
#endif
}

unsigned long long nv_getmonotonic_us(void)
{
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    return ((unsigned long long)tp.tv_sec * 1000000ull) +
           ((unsigned long long)tp.tv_nsec / 1000ull);
}

static int nvDefaultDecodeSurfaceCount(void)
{
    const char *env = getenv("NVD_DECODE_SURFACE_COUNT");
    if (env != NULL && env[0] != '\0') {
        char *end = NULL;
        long value = strtol(env, &end, 10);
        if (end != env && value > 0 && value <= 32) {
            return (int) value;
        }
    }

    /*
     * Chromium may create a VA decode context before it has the final render
     * target list, then grow its frame pool afterwards.  Recent WebCodecs paths
     * commonly allocate 17 frames, so a 16-surface default makes the 17th
     * vaBeginPicture fail with VA_STATUS_ERROR_MAX_NUM_EXCEEDED.
     */
    return 32;
}

static pthread_mutex_t concurrency_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t instances;
static uint32_t max_instances;
static pthread_mutex_t cuda_init_backoff_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t cuda_init_retry_not_before_ns;
static uint64_t cuda_init_backoff_last_log_ns;
static bool cuda_init_backoff_force_hard;
static pthread_mutex_t cuda_init_recovery_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t cuda_init_recovery_last_attempt_ns;
static uint64_t vaImageCreateCount;
static uint64_t vaImageDestroyCount;
static uint64_t vaImageLiveBytes;
static uint64_t vaImagePeakBytes;
static CudaFunctions *cu;
static CuvidFunctions *cv;
// These function tables are copied into each NVDriver and read without the
// loader mutex. Keep them alive for the lifetime of the shared object so a
// concurrent VA teardown cannot invalidate another driver's pointers.
static pthread_mutex_t global_codec_loader_mutex = PTHREAD_MUTEX_INITIALIZER;

extern const NVCodec __start_nvd_codecs[];
extern const NVCodec __stop_nvd_codecs[];

static FILE *LOG_OUTPUT;
static FILE *STATS_OUTPUT;
static bool LOG_DEBUG_ENABLED;
static bool SINGLE_BUFFER_FORCED;
static const char *LOG_SIGNATURE = "NVD_DRIVER_TRACE";
static bool WAIT_ON_END_PICTURE;

// Fallback byte ceiling for the detached backing-image cache when total VRAM
// cannot be queried. The dynamically selected value is clamped to this range.
static const uint64_t DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES = 128ULL * 1024ULL * 1024ULL;
// How many 5s windows destroyContext() waits for a resolve thread to exit. The
// thread drains its queue before exiting, so one window can be too short on a
// loaded GPU; giving up means nvTerminate() has to abandon the whole driver
// instance, which is a far worse outcome than waiting a little longer.
#define RESOLVE_THREAD_JOIN_ATTEMPTS 6
static const uint64_t MIN_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES = 64ULL * 1024ULL * 1024ULL;
static const uint64_t MAX_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES = 512ULL * 1024ULL * 1024ULL;
static const uint32_t DEFAULT_MAX_DETACHED_BACKING_IMAGES = 16;

FILE *nvStatsOutput(void) {
    return STATS_OUTPUT != NULL ? STATS_OUTPUT : LOG_OUTPUT;
}

static int gpu = -1;
static enum {
    EGL, DIRECT
} backend = DIRECT;

void* getObjectPtr(NVDriver *drv, ObjectType type, VAGenericID id);
static VAStatus nvSyncSurface(VADriverContextP ctx, VASurfaceID render_target);
static void releaseGlobalCodecFunctions(void);
static bool ensureGlobalCodecFunctionsLoaded(void);

static uint64_t monotonicNowNs(void);

uint64_t counterLoad(const uint64_t *value) {
    return __atomic_load_n(value, __ATOMIC_RELAXED);
}

uint64_t counterAdd(uint64_t *value, uint64_t delta) {
    return __atomic_add_fetch(value, delta, __ATOMIC_RELAXED);
}

uint64_t counterSub(uint64_t *value, uint64_t delta) {
    return __atomic_sub_fetch(value, delta, __ATOMIC_RELAXED);
}

void counterUpdatePeak(uint64_t *peak, uint64_t candidate) {
    uint64_t current = counterLoad(peak);
    while (candidate > current) {
        if (__atomic_compare_exchange_n(
                peak,
                &current,
                candidate,
                false,
                __ATOMIC_RELAXED,
                __ATOMIC_RELAXED)) {
            break;
        }
    }
}

static void noteVaImageCreate(size_t bytes, VAImageID imageId) {
    (void)imageId;
    (void)counterAdd(&vaImageCreateCount, 1);
    const uint64_t liveBytes = counterAdd(&vaImageLiveBytes, bytes);
    counterUpdatePeak(&vaImagePeakBytes, liveBytes);
}

static void noteVaImageDestroy(size_t bytes, VAImageID imageId) {
    (void)imageId;
    (void)counterAdd(&vaImageDestroyCount, 1);
    const uint64_t liveBytes = counterLoad(&vaImageLiveBytes);
    if (bytes <= liveBytes) {
        (void) counterSub(&vaImageLiveBytes, bytes);
    } else {
        __atomic_store_n(&vaImageLiveBytes, 0, __ATOMIC_RELAXED);
    }
}

static void resetProcessTransientState(void);

static bool trackedCudaInitResourcesIdle(void) {
    const uint64_t vaCreate = counterLoad(&vaImageCreateCount);
    const uint64_t vaDestroy = counterLoad(&vaImageDestroyCount);

    return vaCreate == vaDestroy &&
           counterLoad(&vaImageLiveBytes) == 0 &&
           nvEncodeResourcesIdle() &&
           directResourcesIdle();
}

const NVFormatInfo formatsInfo[] =
{
    [NV_FORMAT_NONE] = {0},
    [NV_FORMAT_NV12] = {1, 2, DRM_FORMAT_NV12,     false, false, {{1, DRM_FORMAT_R8,       {0,0}}, {2, DRM_FORMAT_RG88,   {1,1}}},                            {VA_FOURCC_NV12, VA_LSB_FIRST,   12, 0,0,0,0,0}},
#if NVENCAPI_MAJOR_VERSION >= 13
    [NV_FORMAT_NV16] = {1, 2, DRM_FORMAT_NV16,     false, false, {{1, DRM_FORMAT_R8,       {0,0}}, {2, DRM_FORMAT_RG88,   {1,0}}},                            {VA_FOURCC_NV16, VA_LSB_FIRST,   16, 0,0,0,0,0}},
#endif
    [NV_FORMAT_P010] = {2, 2, DRM_FORMAT_P010,     true,  false, {{1, DRM_FORMAT_R16,      {0,0}}, {2, DRM_FORMAT_RG1616, {1,1}}},                            {VA_FOURCC_P010, VA_LSB_FIRST,   24, 0,0,0,0,0}},
#if NVENCAPI_MAJOR_VERSION >= 13
    [NV_FORMAT_P210] = {2, 2, DRM_FORMAT_P210,     true,  false, {{1, DRM_FORMAT_R16,      {0,0}}, {2, DRM_FORMAT_RG1616, {1,0}}},                            {VA_FOURCC_P210, VA_LSB_FIRST,   32, 0,0,0,0,0}},
#endif
    [NV_FORMAT_P012] = {2, 2, DRM_FORMAT_P012,     true,  false, {{1, DRM_FORMAT_R16,      {0,0}}, {2, DRM_FORMAT_RG1616, {1,1}}},                            {VA_FOURCC_P012, VA_LSB_FIRST,   24, 0,0,0,0,0}},
    [NV_FORMAT_P016] = {2, 2, DRM_FORMAT_P016,     true,  false, {{1, DRM_FORMAT_R16,      {0,0}}, {2, DRM_FORMAT_RG1616, {1,1}}},                            {VA_FOURCC_P016, VA_LSB_FIRST,   24, 0,0,0,0,0}},
    [NV_FORMAT_ARGB] = {1, 1, DRM_FORMAT_ARGB8888, false, false, {{4, DRM_FORMAT_ARGB8888, {0,0}}},                                                      {VA_FOURCC_ARGB, VA_LSB_FIRST,   32, 32, 0x00ff0000, 0x0000ff00, 0x000000ff, 0xff000000}},
    [NV_FORMAT_444P] = {1, 3, DRM_FORMAT_YUV444,   false, true,  {{1, DRM_FORMAT_R8,       {0,0}}, {1, DRM_FORMAT_R8,     {0,0}}, {1, DRM_FORMAT_R8, {0,0}}}, {VA_FOURCC_444P, VA_LSB_FIRST,   24, 0,0,0,0,0}},
#if VA_CHECK_VERSION(1, 20, 0)
    [NV_FORMAT_Q416] = {2, 3, DRM_FORMAT_INVALID,  true,  true,  {{1, DRM_FORMAT_R16,      {0,0}}, {1, DRM_FORMAT_R16,    {0,0}}, {1, DRM_FORMAT_R16,{0,0}}}, {VA_FOURCC_Q416, VA_LSB_FIRST,   48, 0,0,0,0,0}},
#endif
};

static NVFormat nvFormatFromVaFormat(uint32_t fourcc) {
    for (uint32_t i = NV_FORMAT_NONE + 1; i < ARRAY_SIZE(formatsInfo); i++) {
        if (formatsInfo[i].numPlanes == 0) {
            continue;
        }
        if (formatsInfo[i].vaFormat.fourcc == fourcc) {
            return i;
        }
    }
    return NV_FORMAT_NONE;
}

static bool isRgbFourcc(uint32_t fourcc) {
    return fourcc == VA_FOURCC_ARGB ||
           fourcc == VA_FOURCC_XRGB ||
           fourcc == VA_FOURCC_ABGR ||
           fourcc == VA_FOURCC_XBGR ||
           fourcc == VA_FOURCC_RGBA ||
           fourcc == VA_FOURCC_RGBX ||
           fourcc == VA_FOURCC_BGRA ||
           fourcc == VA_FOURCC_BGRX;
}

static NVFormat nvFormatFromSurfaceFourcc(uint32_t fourcc) {
    if (isRgbFourcc(fourcc)) {
        return NV_FORMAT_ARGB;
    }
    return nvFormatFromVaFormat(fourcc);
}

static const char *fourccString(uint32_t fourcc, char out[5]) {
    out[0] = (char) (fourcc & 0xff);
    out[1] = (char) ((fourcc >> 8) & 0xff);
    out[2] = (char) ((fourcc >> 16) & 0xff);
    out[3] = (char) ((fourcc >> 24) & 0xff);
    out[4] = '\0';
    return out;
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

bool backingImageFdMatchesStat(const BackingImage *img, const struct stat *fdStat, int index) {
    return img->fds[index] >= 0 &&
           img->st_dev[index] == fdStat->st_dev &&
           img->st_ino[index] == fdStat->st_ino;
}

static bool backingImageFormatMatchesImport(NVFormat backingFormat, NVFormat importFormat) {
    if (backingFormat == importFormat) {
        return true;
    }
    // direct_fillExportDescriptor() exports 12-bit P012 surfaces under the
    // DRM_FORMAT_P016 fourcc (same 2-plane 16-bit semi-planar layout). Allow
    // clients to re-import them using that exported fourcc.
    return backingFormat == NV_FORMAT_P012 && importFormat == NV_FORMAT_P016;
}

static bool backingImageMatchesImport(BackingImage *img, const struct stat *fdStat, NVFormat format, uint32_t width, uint32_t height) {
    if (img == NULL || img->isExternalBuffer || img->borrowedCudaResources ||
        !backingImageFormatMatchesImport(img->format, format) ||
        img->width != width || img->height != height) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        if (backingImageFdMatchesStat(img, fdStat, i)) {
            return true;
        }
    }
    return false;
}

static BackingImage *retainBackingImageByFd(NVDriver *drv, int fd, NVFormat format, uint32_t width, uint32_t height) {
    struct stat fdStat;
    if (fd < 0 || fstat(fd, &fdStat) != 0) {
        return NULL;
    }

    BackingImage *ret = NULL;
    pthread_mutex_lock(&drv->imagesMutex);
    ARRAY_FOR_EACH(BackingImage*, img, &drv->images)
        if (backingImageMatchesImport(img, &fdStat, format, width, height)) {
            ret = img;
            atomic_fetch_add(&ret->borrowCount, 1);
            break;
        }
    END_FOR_EACH
    pthread_mutex_unlock(&drv->imagesMutex);

    return ret;
}

static NVFormat nvFormatFromSurface(const NVSurface *surface) {
    if (surface == NULL) {
        return NV_FORMAT_NONE;
    }

    if (surface->rtFormat == VA_RT_FORMAT_RGB32) {
        return NV_FORMAT_ARGB;
    }

    switch (surface->format) {
    case cudaVideoSurfaceFormat_NV12:
        return NV_FORMAT_NV12;
#if NVENCAPI_MAJOR_VERSION >= 13
    case cudaVideoSurfaceFormat_NV16:
        return NV_FORMAT_NV16;
    case cudaVideoSurfaceFormat_P216:
        return NV_FORMAT_P210;
#endif
    case cudaVideoSurfaceFormat_P016:
        if (surface->chromaFormat == cudaVideoChromaFormat_422) {
            return NV_FORMAT_P210;
        }
        if (surface->bitDepth <= 10) {
            return NV_FORMAT_P010;
        }
        if (surface->bitDepth <= 12) {
            return NV_FORMAT_P012;
        }
        return NV_FORMAT_P016;
    case cudaVideoSurfaceFormat_YUV444:
        return NV_FORMAT_444P;
    case cudaVideoSurfaceFormat_YUV444_16Bit:
#if VA_CHECK_VERSION(1, 20, 0)
        return NV_FORMAT_Q416;
#else
        return NV_FORMAT_NONE;
#endif
    default:
        return NV_FORMAT_NONE;
    }
}

__attribute__ ((constructor))
static void init() {
    char *nvdLog = getenv("NVD_LOG");
    if (nvdLog != NULL) {
        if (strcmp(nvdLog, "1") == 0) {
            LOG_OUTPUT = stdout;
        } else {
            LOG_OUTPUT = fopen(nvdLog, "a");
            if (LOG_OUTPUT == NULL) {
                LOG_OUTPUT = stdout;
            }
        }
    }
    char *nvdLogVerbose = getenv("NVD_LOG_VERBOSE");
    LOG_DEBUG_ENABLED = nvdLogVerbose != NULL && strcmp(nvdLogVerbose, "0") != 0;
    // Global toggle read once here (like every other NVD_* env) instead of via a
    // getenv on each surface allocation in the direct backend.
    SINGLE_BUFFER_FORCED = getenv("NVD_SINGLE_BUFFER") != NULL;
    char *nvdWaitOnEndPicture = getenv("NVD_WAIT_ON_END_PICTURE");
    WAIT_ON_END_PICTURE = nvdWaitOnEndPicture != NULL && strcmp(nvdWaitOnEndPicture, "0") != 0;
    char *nvdStats = getenv("NVD_STATS");
    if (nvdStats != NULL && strcmp(nvdStats, "0") != 0) {
        char *nvdStatsLog = getenv("NVD_STATS_LOG");
        if (nvdStatsLog != NULL) {
            STATS_OUTPUT = fopen(nvdStatsLog, "a");
            if (STATS_OUTPUT == NULL) {
                STATS_OUTPUT = stdout;
            }
        } else if (LOG_OUTPUT != NULL) {
            STATS_OUTPUT = LOG_OUTPUT;
        } else {
            STATS_OUTPUT = stdout;
        }
    }

    char *nvdGpu = getenv("NVD_GPU");
    if (nvdGpu != NULL) {
        gpu = atoi(nvdGpu);
    }

    char *nvdMaxInstances = getenv("NVD_MAX_INSTANCES");
    if (nvdMaxInstances != NULL) {
        max_instances = atoi(nvdMaxInstances);
    }

    char *nvdBackend = getenv("NVD_BACKEND");
    if (nvdBackend != NULL) {
        if (strncmp(nvdBackend, "direct", 6) == 0) {
            backend = DIRECT;
        } else if (strncmp(nvdBackend, "egl", 6) == 0) {
            backend = EGL;
        }
    }

#ifdef __linux__
    //try to detect the Firefox sandbox and skip loading CUDA if detected
    int fd = open("/proc/version", O_RDONLY);
    if (fd < 0) {
        LOG("ERROR: Potential Firefox sandbox detected, failing to init!");
        LOG("If running in Firefox, set env var MOZ_DISABLE_RDD_SANDBOX=1 to disable sandbox.");
        //exit here so we don't init CUDA, unless an env var has been set to force us to init even though we've detected a sandbox
        if (getenv("NVD_FORCE_INIT") == NULL) {
            return;
        }
    } else {
        //we're not in a sandbox
        //continue as normal
        close(fd);
    }
#endif

    if (!ensureGlobalCodecFunctionsLoaded()) {
        return;
    }
}

__attribute__ ((destructor))
static void cleanup() {
    releaseGlobalCodecFunctions();
}

#ifndef __has_attribute
#define __has_attribute(x) 0
#endif

#if __has_attribute(gnu_printf) || (defined(__GNUC__) && !defined(__clang__))
__attribute((format(gnu_printf, 4, 5)))
#endif
void logger(const char *filename, const char *function, int line, const char *msg, ...) {
    if (LOG_OUTPUT == 0) {
        return;
    }

    va_list argList;
    char formattedMessage[1024];

    va_start(argList, msg);
    vsnprintf(formattedMessage, 1024, msg, argList);
    va_end(argList);

    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);

    fprintf(
        LOG_OUTPUT,
        "[%s] %10ld.%09ld [%d-%d] %s:%4d %24s %s\n",
        LOG_SIGNATURE,
        (long)tp.tv_sec,
        tp.tv_nsec,
        getpid(),
        nv_gettid(),
        filename,
        line,
        function,
        formattedMessage
    );
    fflush(LOG_OUTPUT);
}

bool nvdLogDebugEnabled(void) {
    return LOG_DEBUG_ENABLED;
}

bool nvdSingleBufferForced(void) {
    return SINGLE_BUFFER_FORCED;
}

static uint64_t parseEnvU64(const char *name, uint64_t fallback) {
    const char *value = getenv(name);
    if (value == NULL || value[0] == '\0') {
        return fallback;
    }

    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 10);
    if (end == value || *end != '\0') {
        LOG("Ignoring invalid %s=%s", name, value);
        return fallback;
    }

    return parsed;
}

// Default byte ceiling for the detached backing-image cache, derived from the
// GPU's total VRAM: totalVram/64 clamped to [64 MiB, 512 MiB]. Computed once at
// init (deterministic per machine) -- deliberately NOT from *free* VRAM, which
// is a device-wide value shared with every other process and would make the
// cache size race with whatever else the GPU is running. ffnvcodec's loader
// doesn't expose cuDeviceTotalMem, so resolve it from the already-loaded
// libcuda; if anything fails, fall back to the fixed default.
static uint64_t defaultMaxDetachedBackingImageBytes(int cudaGpuId) {
    typedef CUresult CUDAAPI tcuDeviceTotalMem_l(size_t *bytes, CUdevice dev);

    if (cu == NULL || cu->cuDeviceGet == NULL) {
        return DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES;
    }

    // libcuda is already loaded by cuda_load_functions; RTLD_NOLOAD just takes
    // another reference to it without touching the filesystem.
    void *libcuda = dlopen("libcuda.so.1", RTLD_NOW | RTLD_NOLOAD);
    if (libcuda == NULL) {
        libcuda = dlopen("libcuda.so.1", RTLD_NOW);
    }
    if (libcuda == NULL) {
        return DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES;
    }

    uint64_t ret = DEFAULT_MAX_DETACHED_BACKING_IMAGE_BYTES;
    tcuDeviceTotalMem_l *deviceTotalMem = (tcuDeviceTotalMem_l *) dlsym(libcuda, "cuDeviceTotalMem_v2");
    CUdevice dev = 0;
    size_t totalVram = 0;
    if (deviceTotalMem != NULL &&
        cu->cuDeviceGet(&dev, cudaGpuId >= 0 ? cudaGpuId : 0) == CUDA_SUCCESS &&
        deviceTotalMem(&totalVram, dev) == CUDA_SUCCESS && totalVram > 0) {
        ret = totalVram / 64;
        if (ret < MIN_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES) {
            ret = MIN_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES;
        } else if (ret > MAX_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES) {
            ret = MAX_DYNAMIC_DETACHED_BACKING_IMAGE_BYTES;
        }
        LOG("Detached backing-image cache ceiling: %llu bytes (total VRAM %zu bytes)",
            (unsigned long long) ret, totalVram);
    }

    dlclose(libcuda);
    return ret;
}

bool checkCudaErrors(CUresult err, const char *file, const char *function, const int line) {
    if (CUDA_SUCCESS != err) {
        const char *errStr = NULL;
        cu->cuGetErrorString(err, &errStr);
        logger(file, function, line, "CUDA ERROR '%s' (%d)\n", errStr, err);
        return true;
    }
    return false;
}

static uint64_t monotonicNowNs(void) {
    struct timespec tp;
    clock_gettime(CLOCK_MONOTONIC, &tp);
    return ((uint64_t) tp.tv_sec * 1000000000ull) + (uint64_t) tp.tv_nsec;
}

static bool isCudaFatalContextInitError(CUresult err) {
    return err == (CUresult) 719 || err == (CUresult) 999;
}

static void noteCudaInitBackoff(uint64_t backoffNs, const char *reason, CUresult err) {
    const uint64_t nowNs = monotonicNowNs();
    const uint64_t candidateRetryNs = nowNs + backoffNs;
    bool shouldLog = false;
    const bool forceHard = isCudaFatalContextInitError(err);

    pthread_mutex_lock(&cuda_init_backoff_mutex);
    if (candidateRetryNs > cuda_init_retry_not_before_ns) {
        cuda_init_retry_not_before_ns = candidateRetryNs;
    }
    if (forceHard) {
        cuda_init_backoff_force_hard = true;
    }
    if (nowNs - cuda_init_backoff_last_log_ns > 500000000ull) {
        cuda_init_backoff_last_log_ns = nowNs;
        shouldLog = true;
    }
    pthread_mutex_unlock(&cuda_init_backoff_mutex);

    if (shouldLog) {
        LOG(
            "CUDA init backoff armed reason=%s err=%d backoff_ms=%llu",
            reason,
            (int) err,
            (unsigned long long) (backoffNs / 1000000ull)
        );
    }
}

static bool cudaInitBackoffActive(uint64_t *remainingNs) {
    const uint64_t nowNs = monotonicNowNs();
    bool active = false;
    uint64_t remaining = 0;

    pthread_mutex_lock(&cuda_init_backoff_mutex);
    if (nowNs < cuda_init_retry_not_before_ns) {
        active = true;
        remaining = cuda_init_retry_not_before_ns - nowNs;
    } else {
        cuda_init_retry_not_before_ns = 0;
        cuda_init_backoff_force_hard = false;
    }
    pthread_mutex_unlock(&cuda_init_backoff_mutex);

    if (remainingNs != NULL) {
        *remainingNs = remaining;
    }

    return active;
}

static bool cudaInitBackoffForced(void) {
    return __atomic_load_n(&cuda_init_backoff_force_hard, __ATOMIC_RELAXED);
}

static bool isCudaOutOfMemory(CUresult err) {
    return err == (CUresult) 2;
}

static bool tryCudaInitRecoveryReset(NVDriver *drv, CUresult err, const char *reason) {
    const uint64_t nowNs = monotonicNowNs();
    CUresult resetResult;

    if (!isCudaFatalContextInitError(err)) {
        return false;
    }
    if (drv == NULL || drv->cu == NULL || drv->cu->cuDevicePrimaryCtxReset == NULL) {
        return false;
    }
    if (!trackedCudaInitResourcesIdle()) {
        LOG(
            "Skipping CUDA init recovery reset reason=%s err=%d because tracked resources are still live",
            reason,
            (int) err
        );
        return false;
    }

    pthread_mutex_lock(&cuda_init_recovery_mutex);
    if (nowNs - cuda_init_recovery_last_attempt_ns < 500000000ull) {
        pthread_mutex_unlock(&cuda_init_recovery_mutex);
        LOG(
            "Skipping CUDA init recovery reset reason=%s err=%d because reset retry window is active",
            reason,
            (int) err
        );
        return false;
    }
    cuda_init_recovery_last_attempt_ns = nowNs;
    pthread_mutex_unlock(&cuda_init_recovery_mutex);

    LOG(
        "Attempting CUDA primary context reset reason=%s err=%d gpu_id=%d",
        reason,
        (int) err,
        drv->cudaGpuId
    );

    resetResult = drv->cu->cuDevicePrimaryCtxReset(drv->cudaGpuId);
    if (CHECK_CUDA_RESULT(resetResult)) {
        LOG(
            "CUDA primary context reset failed reason=%s err=%d gpu_id=%d",
            reason,
            (int) err,
            drv->cudaGpuId
        );
        noteCudaInitBackoff(300000000ull, "cuDevicePrimaryCtxReset", resetResult);
        return false;
    }

    LOG(
        "CUDA primary context reset succeeded reason=%s err=%d gpu_id=%d",
        reason,
        (int) err,
        drv->cudaGpuId
    );
    return true;
}

static bool retainPrimaryCudaContext(NVDriver *drv, const char *reason) {
    drv->cudaContext = NULL;
    CUresult retainResult =
        drv->cu->cuDevicePrimaryCtxRetain(&drv->cudaContext, drv->cudaGpuId);
    if (CHECK_CUDA_RESULT(retainResult)) {
        drv->cudaContext = NULL;
        noteCudaInitBackoff(
            isCudaOutOfMemory(retainResult) ? 2000000000ull : 300000000ull,
            reason,
            retainResult
        );
        if (tryCudaInitRecoveryReset(drv, retainResult, reason)) {
            retainResult = drv->cu->cuDevicePrimaryCtxRetain(&drv->cudaContext, drv->cudaGpuId);
            if (retainResult == CUDA_SUCCESS) {
                drv->usesPrimaryCudaContext = true;
                __atomic_store_n(&cuda_init_backoff_force_hard, false, __ATOMIC_RELAXED);
                LOG(
                    "Using CUDA primary context after reset (gpu_id=%d reason=%s)",
                    drv->cudaGpuId,
                    reason
                );
                return true;
            }
            CHECK_CUDA_RESULT(retainResult);
            drv->cudaContext = NULL;
            noteCudaInitBackoff(
                isCudaOutOfMemory(retainResult) ? 2000000000ull : 300000000ull,
                "cuDevicePrimaryCtxRetain_after_reset",
                retainResult
            );
        }
        LOG("Unable to retain CUDA primary context (reason=%s)", reason);
        return false;
    }

    drv->usesPrimaryCudaContext = true;
    __atomic_store_n(&cuda_init_backoff_force_hard, false, __ATOMIC_RELAXED);
    LOG("Using CUDA primary context (gpu_id=%d reason=%s)", drv->cudaGpuId, reason);
    return true;
}

static bool initCudaContext(NVDriver *drv) {
    if (!drv->enableNvenc) {
        return !CHECK_CUDA_RESULT(drv->cu->cuCtxCreate(
            &drv->cudaContext, CU_CTX_SCHED_BLOCKING_SYNC, drv->cudaGpuId));
    }
    const bool preferPrimaryContext = isTruthyEnv(getenv("NVD_USE_PRIMARY_CUDA_CONTEXT"));
    drv->usesPrimaryCudaContext = false;

    if (preferPrimaryContext) {
        if (retainPrimaryCudaContext(drv, "NVD_USE_PRIMARY_CUDA_CONTEXT")) {
            return true;
        }
        LOG("Primary context requested but unavailable; falling back to cuCtxCreate");
    }

    drv->cudaContext = NULL;
    CUresult createResult =
        drv->cu->cuCtxCreate(
            &drv->cudaContext,
            CU_CTX_SCHED_BLOCKING_SYNC,
            drv->cudaGpuId
        );
    if (createResult == CUDA_SUCCESS) {
        __atomic_store_n(&cuda_init_backoff_force_hard, false, __ATOMIC_RELAXED);
        return true;
    }
    CHECK_CUDA_RESULT(createResult);
    noteCudaInitBackoff(
        isCudaOutOfMemory(createResult) ? 2000000000ull : 300000000ull,
        "cuCtxCreate",
        createResult
    );
    if (drv->cudaContext != NULL) {
        LOG("cuCtxCreate returned error but left a non-null context; destroying partial context");
        CHECK_CUDA_RESULT(drv->cu->cuCtxDestroy(drv->cudaContext));
        drv->cudaContext = NULL;
    }

    if (tryCudaInitRecoveryReset(drv, createResult, "cuCtxCreate")) {
        createResult =
            drv->cu->cuCtxCreate(
                &drv->cudaContext,
                CU_CTX_SCHED_BLOCKING_SYNC,
                drv->cudaGpuId
            );
        if (createResult == CUDA_SUCCESS) {
            __atomic_store_n(&cuda_init_backoff_force_hard, false, __ATOMIC_RELAXED);
            LOG("cuCtxCreate succeeded after CUDA primary context reset (gpu_id=%d)", drv->cudaGpuId);
            return true;
        }
        CHECK_CUDA_RESULT(createResult);
        noteCudaInitBackoff(
            isCudaOutOfMemory(createResult) ? 2000000000ull : 300000000ull,
            "cuCtxCreate_after_reset",
            createResult
        );
        if (drv->cudaContext != NULL) {
            LOG("cuCtxCreate after reset returned error but left a non-null context; destroying partial context");
            CHECK_CUDA_RESULT(drv->cu->cuCtxDestroy(drv->cudaContext));
            drv->cudaContext = NULL;
        }
    }

    if (preferPrimaryContext) {
        return false;
    }

    LOG("cuCtxCreate failed for gpu_id=%d; trying CUDA primary context fallback", drv->cudaGpuId);
    return retainPrimaryCudaContext(drv, "cuCtxCreate_failed");
}

bool recycleCudaContextAfterLastSession(NVDriver *drv, const char *reason) {
    if (drv == NULL || drv->cu == NULL) {
        return false;
    }
    if (!isTruthyEnv(getenv("NVD_EXPERIMENTAL_RECYCLE_CUDA_ON_LAST_SESSION_DESTROY"))) {
        return false;
    }
    if (!directResourcesIdle()) {
        LOG(
            "Skipping CUDA recycle after last session reason=%s because tracked resources are still live",
            reason != NULL ? reason : "(null)"
        );
        return false;
    }

    LOG(
        "Recycling CUDA context after last session reason=%s uses_primary=%d ctx=%p",
        reason != NULL ? reason : "(null)",
        drv->usesPrimaryCudaContext ? 1 : 0,
        drv->cudaContext
    );

    if (drv->cudaContext != NULL) {
        if (drv->usesPrimaryCudaContext) {
            if (drv->cu->cuDevicePrimaryCtxReset == NULL) {
                LOG("Skipping CUDA recycle after last session because cuDevicePrimaryCtxReset is unavailable");
                return false;
            }
            if (CHECK_CUDA_RESULT(drv->cu->cuDevicePrimaryCtxReset(drv->cudaGpuId))) {
                LOG("CUDA recycle after last session failed during primary context reset");
                return false;
            }
        } else {
            if (CHECK_CUDA_RESULT(drv->cu->cuCtxDestroy(drv->cudaContext))) {
                LOG("CUDA recycle after last session failed during cuCtxDestroy");
                return false;
            }
        }
    }

    drv->cudaContext = NULL;
    drv->usesPrimaryCudaContext = false;

    if (!initCudaContext(drv)) {
        LOG("CUDA recycle after last session failed to reinitialize context");
        return false;
    }

    LOG(
        "CUDA recycle after last session succeeded uses_primary=%d ctx=%p",
        drv->usesPrimaryCudaContext ? 1 : 0,
        drv->cudaContext
    );
    return true;
}

void appendBuffer(AppendableBuffer *ab, const void *buf, uint64_t size) {
  if (ab->buf == NULL) {
      ab->allocated = size*2;
      ab->buf = memalign(16, ab->allocated);
      ab->size = 0;
  } else if (ab->size + size > ab->allocated) {
      while (ab->size + size > ab->allocated) {
        ab->allocated += ab->allocated >> 1;
      }
      void *nb = memalign(16, ab->allocated);
      memcpy(nb, ab->buf, ab->size);
      free(ab->buf);
      ab->buf = nb;
  }
  memcpy(PTROFF(ab->buf, ab->size), buf, size);
  ab->size += size;
}

void freeBuffer(AppendableBuffer *ab) {
  if (ab->buf != NULL) {
      free(ab->buf);
      ab->buf = NULL;
      ab->size = 0;
      ab->allocated = 0;
  }
}

Object allocateObject(NVDriver *drv, ObjectType type, size_t allocatePtrSize) {
    Object newObj = (Object) calloc(1, sizeof(struct Object_t));

    newObj->type = type;

    if (allocatePtrSize > 0) {
        newObj->obj = calloc(1, allocatePtrSize);
    }

    pthread_mutex_lock(&drv->objectCreationMutex);
    newObj->id = (++drv->nextObjId);
    add_element(&drv->objects, newObj);
    pthread_mutex_unlock(&drv->objectCreationMutex);

    return newObj;
}

static Object getObject(NVDriver *drv, ObjectType type, VAGenericID id) {
    Object ret = NULL;
    if (id != VA_INVALID_ID) {
        pthread_mutex_lock(&drv->objectCreationMutex);
        ARRAY_FOR_EACH(Object, o, &drv->objects)
            if (o->id == id && o->type == type) {
                ret = o;
                break;
            }
        END_FOR_EACH
        pthread_mutex_unlock(&drv->objectCreationMutex);
    }
    return ret;
}

void* getObjectPtr(NVDriver *drv, ObjectType type, VAGenericID id) {
    if (id != VA_INVALID_ID) {
        Object o = getObject(drv, type, id);
        if (o != NULL) {
            return o->obj;
        }
    }
    return NULL;
}

NVSurface *nvGetSurface(NVDriver *drv, VASurfaceID id) {
    return getObjectPtr(drv, OBJECT_TYPE_SURFACE, id);
}

NVBuffer *nvGetBuffer(NVDriver *drv, VABufferID id) {
    return getObjectPtr(drv, OBJECT_TYPE_BUFFER, id);
}

static Object getObjectByPtr(NVDriver *drv, ObjectType type, void *ptr) {
    Object ret = NULL;
    if (ptr != NULL) {
        pthread_mutex_lock(&drv->objectCreationMutex);
        ARRAY_FOR_EACH(Object, o, &drv->objects)
            if (o->obj == ptr && o->type == type) {
                ret = o;
                break;
            }
        END_FOR_EACH
        pthread_mutex_unlock(&drv->objectCreationMutex);
    }
    return ret;
}
static void setSurfaceResolving(NVSurface *surface, bool resolving);

// Requires drv->objectCreationMutex to be held by the caller.
//
// This used to take the lock itself, but every caller already held it, so the
// nested acquisition only worked because objectCreationMutex is
// PTHREAD_MUTEX_RECURSIVE. Make that mutex an ordinary one and the next
// self-deadlock would hang a vaDestroyContext/vaTerminate. Naming the
// requirement and keeping the body lock-free makes the constraint visible and
// keeps the function usable if the mutex type is ever changed. deleteObject()
// below has the same contract.
static void finishContextSurfacesLocked(NVDriver *drv, VAContextID context) {
    // A resolver can exit without publishing a frame. Once it has joined,
    // release every remaining waiter through the normal condition broadcasts.
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->type == OBJECT_TYPE_SURFACE) {
            NVSurface *surface = (NVSurface*) o->obj;
            if (surface->contextId == context) {
                setSurfaceResolving(surface, false);
            }
        }
    END_FOR_EACH
}

void deleteObject(NVDriver *drv, VAGenericID id) {
    if (id == VA_INVALID_ID) {
        return;
    }

    pthread_mutex_lock(&drv->objectCreationMutex);
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->id == id) {
            remove_element_at(&drv->objects, o_idx);
            free(o->obj);
            free(o);
            //we've found the object, no need to continue
            break;
        }
    END_FOR_EACH
    pthread_mutex_unlock(&drv->objectCreationMutex);
}

static void destroyBufferObject(NVBuffer *buf) {
    if (buf == NULL) {
        return;
    }

    if (buf->ptr != NULL) {
        free(buf->ptr);
        buf->ptr = NULL;
    }

    if (buf->codedData != NULL) {
        free(buf->codedData);
        buf->codedData = NULL;
    }
}

static void destroyImageObject(NVDriver *drv, VAGenericID imageId, NVImage *img) {
    if (img == NULL) {
        return;
    }

    Object imageBufferObj = getObjectByPtr(drv, OBJECT_TYPE_BUFFER, img->imageBuffer);
    if (imageBufferObj != NULL) {
        const size_t imageBufferSize = img->imageBuffer != NULL ? img->imageBuffer->size : 0;
        noteVaImageDestroy(imageBufferSize, imageId);
        destroyBufferObject((NVBuffer *) imageBufferObj->obj);
        deleteObject(drv, imageBufferObj->id);
    }
}

static __attribute__((unused)) void destroySurfaceObject(NVDriver *drv, VAGenericID surfaceId, NVSurface *surface) {
    if (surface == NULL) {
        return;
    }

    LOG(
        "deleteAllObjects destroying surface %d (%p) context_id=%u size=%ux%u rt_format=0x%x resolving=%d decode_failed=%d",
        surface->pictureIdx,
        surface,
        surface->contextId,
        surface->width,
        surface->height,
        surface->rtFormat,
        surface->resolving,
        surface->decodeFailed
    );
    drv->backend->detachBackingImageFromSurface(drv, surface);
    deleteObject(drv, surfaceId);
}

static bool isDecodeProfileSupportedByDriver(const NVDriver *drv, VAProfile profile) {
    for (int i = 0; i < drv->decodeProfileCount; i++) {
        if (drv->decodeProfiles[i] == profile) {
            return true;
        }
    }

    return false;
}

bool isVideoProcEntrypoint(VAEntrypoint entrypoint) {
    return entrypoint == VAEntrypointVideoProc;
}

static uint32_t getVideoProcRtFormatMask(NVDriver *drv) {
    uint32_t mask = VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_RGB32;

    if (!drv->enableNvenc) {
        return mask | (drv->supports16BitSurface ? VA_RT_FORMAT_YUV420_10 : 0);
    }

#if NVENCAPI_MAJOR_VERSION >= 13
    mask |= VA_RT_FORMAT_YUV422;
#endif

    if (drv->supports16BitSurface) {
        mask |= VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12;
#if NVENCAPI_MAJOR_VERSION >= 13
        mask |= VA_RT_FORMAT_YUV422_10 | VA_RT_FORMAT_YUV422_12;
#endif
    }

    if (drv->supports444Surface) {
        mask |= VA_RT_FORMAT_YUV444;
        if (drv->supports16BitSurface) {
            mask |= VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12;
        }
    }

    return mask;
}

static bool destroyContext(NVDriver *drv, NVContext *nvCtx) {
    if (isEncodeEntrypoint(nvCtx->entrypoint)) {
        return nvEncodeDestroyContext(nvCtx);
    }

    const bool needsCudaContext = !isVideoProcEntrypoint(nvCtx->entrypoint);
    if (needsCudaContext) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), false);
    }

    // Join on whether the resolve thread was actually started, not on decoder !=
    // NULL: a decode context whose decoder was destroyed and failed to recreate
    // (recreateDecoderForSurface) leaves decoder == NULL with the resolve thread
    // still running. Guarding on decoder would skip the join and free nvCtx out
    // from under the live thread. VideoProc contexts never start the thread, so
    // the flag stays false for them.
    if (nvCtx->resolveThreadStarted) {
        LOG("Signaling resolve thread to exit");
        struct timespec timeout;
        clock_gettime(CLOCK_REALTIME, &timeout);
        timeout.tv_sec += 5;
        pthread_mutex_lock(&nvCtx->resolveMutex);
        nvCtx->exiting = true;
        pthread_cond_signal(&nvCtx->resolveCondition);
        pthread_mutex_unlock(&nvCtx->resolveMutex);

        // The thread now drains whatever is still queued before it exits, so a
        // single 5s wait can be shorter than the remaining work on a loaded
        // GPU. Give it several attempts: bailing out here is expensive, because
        // nvTerminate() cannot free anything while the thread is still running
        // and has to abandon the whole driver instance instead.
        int ret;
        int attempts = 0;
        do {
            LOG("Waiting for resolve thread to exit");
            ret = pthread_timedjoin_np(nvCtx->resolveThread, NULL, &timeout);
            if (ret != 0) {
                clock_gettime(CLOCK_REALTIME, &timeout);
                timeout.tv_sec += 5;
            }
            attempts++;
        } while (ret != 0 && attempts < RESOLVE_THREAD_JOIN_ATTEMPTS);

        LOG("Finished waiting for resolve thread with %d after %d attempt(s)", ret, attempts);
        if (ret != 0) {
            // Keep the context and its buffers alive while the resolver may
            // still be using them. A later destroy attempt can retry the join.
            return false;
        }
        nvCtx->resolveThreadStarted = false;
    }
    free(nvCtx->surfaceQueue);
    nvCtx->surfaceQueue = NULL;

    free(nvCtx->codecData);
    nvCtx->codecData = NULL;

    freeBuffer(&nvCtx->sliceOffsets);
    freeBuffer(&nvCtx->bitstreamBuffer);
    // videoProcCondition is initialised for every context, so destroy it for
    // every context. Destroying it only for VideoProc entries leaked one
    // condition variable per decode context.
    pthread_cond_destroy(&nvCtx->videoProcCondition);

    if (needsCudaContext) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), false);
    }

    return true;
}

// Called with objectCreationMutex held. A VideoProc call can wait for a source
// produced by another context, so it must not hold that mutex while running.
static void finishVideoProcCalls(NVDriver *drv, NVContext *nvCtx, VAContextID context) {
    if (nvCtx->entrypoint != VAEntrypointVideoProc) {
        return;
    }
    nvCtx->videoProcDestroying = true;
    // Let an active blit finish before clearing its target. Then wake any
    // BeginPicture call waiting for an earlier, unrendered VideoProc picture.
    while (nvCtx->activeVideoProcRenders != 0) {
        pthread_cond_wait(&nvCtx->videoProcCondition, &drv->objectCreationMutex);
    }
    finishContextSurfacesLocked(drv, context);
    while (nvCtx->activeVideoProcCalls != 0) {
        pthread_cond_wait(&nvCtx->videoProcCondition, &drv->objectCreationMutex);
    }
}

static void endVideoProcCall(NVDriver *drv, NVContext *nvCtx, bool rendered) {
    pthread_mutex_lock(&drv->objectCreationMutex);
    if (rendered) {
        nvCtx->activeVideoProcRenders--;
    }
    nvCtx->activeVideoProcCalls--;
    pthread_cond_broadcast(&nvCtx->videoProcCondition);
    pthread_mutex_unlock(&drv->objectCreationMutex);
}

static void finishDecodeCalls(NVDriver *drv, NVContext *nvCtx) {
    nvCtx->decodeDestroying = true;
    while (nvCtx->activeDecodeCalls != 0) {
        pthread_cond_wait(&nvCtx->videoProcCondition, &drv->objectCreationMutex);
    }
}

static void endDecodeCall(NVDriver *drv, NVContext *nvCtx) {
    pthread_mutex_lock(&drv->objectCreationMutex);
    nvCtx->activeDecodeCalls--;
    pthread_cond_broadcast(&nvCtx->videoProcCondition);
    pthread_mutex_unlock(&drv->objectCreationMutex);
}

static void destroyObjectPayload(NVDriver *drv, Object o) {
    if (o == NULL) {
        return;
    }

    switch (o->type) {
        case OBJECT_TYPE_BUFFER:
            destroyBufferObject((NVBuffer *) o->obj);
            break;
        case OBJECT_TYPE_IMAGE:
            destroyImageObject(drv, o->id, (NVImage *) o->obj);
            break;
        case OBJECT_TYPE_SURFACE:
            // Backing images were already released by destroyAllBackingImage().
            break;
        case OBJECT_TYPE_CONTEXT:
        case OBJECT_TYPE_CONFIG:
            break;
    }
}

static bool deleteAllObjects(NVDriver *drv) {
    pthread_mutex_lock(&drv->objectCreationMutex);
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->type == OBJECT_TYPE_CONTEXT) {
            NVContext *nvCtx = (NVContext*) o->obj;
            finishVideoProcCalls(drv, nvCtx, o->id);
            if (nvCtx->entrypoint != VAEntrypointVideoProc) {
                finishDecodeCalls(drv, nvCtx);
            }
            if (!destroyContext(drv, nvCtx)) {
                pthread_mutex_unlock(&drv->objectCreationMutex);
                return false;
            }
            if (nvCtx->entrypoint != VAEntrypointVideoProc) {
                finishContextSurfacesLocked(drv, o->id);
            }
        }
    END_FOR_EACH

    // Backing images still point to their surfaces. Release them only after all
    // resolver threads have stopped, and before freeing the surface objects.
    drv->backend->destroyAllBackingImage(drv);
    while (drv->objects.size > 0) {
        Object o = get_element_at(&drv->objects, 0);
        destroyObjectPayload(drv, o);
        deleteObject(drv, o->id);
    }
    pthread_mutex_unlock(&drv->objectCreationMutex);
    return true;
}

NVSurface* nvSurfaceFromSurfaceId(NVDriver *drv, VASurfaceID surf) {
    Object obj = getObject(drv, OBJECT_TYPE_SURFACE, surf);
    if (obj != NULL) {
        NVSurface *suf = (NVSurface*) obj->obj;
        return suf;
    }
    return NULL;
}

static void touchPictureIdx(NVDriver *drv, NVSurface *surface) {
    __atomic_store_n(&surface->pictureIdxLastUsed,
                     __atomic_add_fetch(&drv->pictureIdxUseCounter, 1, __ATOMIC_RELAXED),
                     __ATOMIC_RELAXED);
}

int pictureIdxFromSurfaceId(NVDriver *drv, VASurfaceID surfId) {
    NVSurface *surf = nvSurfaceFromSurfaceId(drv, surfId);
    if (surf != NULL) {
        //a reference frame counts as a use, so it isn't the first index reclaimed
        if (surf->pictureIdx >= 0) {
            touchPictureIdx(drv, surf);
        }
        return surf->pictureIdx;
    }
    return -1;
}

// Requires drv->objectCreationMutex. Hands the surface's picture index back to
// the context that assigned it. That isn't necessarily surface->contextId: a
// VideoProc blit into the surface moves contextId without touching the index.
static void releasePictureIdxLocked(NVDriver *drv, NVSurface *surface) {
    if (surface->pictureIdx < 0) {
        return;
    }
    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->type == OBJECT_TYPE_CONTEXT) {
            NVContext *nvCtx = (NVContext*) o->obj;
            if (nvCtx->pictureIdxOwners[surface->pictureIdx] == surface) {
                nvCtx->pictureIdxOwners[surface->pictureIdx] = NULL;
            }
        }
    END_FOR_EACH
    surface->pictureIdx = -1;
}

static bool isSurfaceResolving(NVSurface *surface) {
    pthread_mutex_lock(&surface->mutex);
    bool resolving = surface->resolving != 0;
    pthread_mutex_unlock(&surface->mutex);
    return resolving;
}

// Requires drv->objectCreationMutex. Gives the surface a picture index on nvCtx:
// a free one if there is one, otherwise the one held longest without being
// decoded into or referenced. VA-API doesn't say which surfaces a client still
// needs, so the least recently used index is the one least likely to be
// referenced again. A surface whose resolve is still pending keeps its index,
// since the resolve thread maps the frame through it.
static bool acquirePictureIdxLocked(NVDriver *drv, NVContext *nvCtx, NVSurface *surface) {
    int idx = -1;
    NVSurface *victim = NULL;
    for (int i = 0; i < nvCtx->surfaceCount; i++) {
        NVSurface *holder = nvCtx->pictureIdxOwners[i];
        if (holder == NULL) {
            idx = i;
            victim = NULL;
            break;
        }
        if ((victim == NULL || holder->pictureIdxLastUsed < victim->pictureIdxLastUsed) &&
            !isSurfaceResolving(holder)) {
            idx = i;
            victim = holder;
        }
    }
    if (idx < 0) {
        return false;
    }
    if (victim != NULL) {
        LOG_DEBUG("Reassigning picture index %d from surface %p to %p", idx, victim, surface);
        victim->pictureIdx = -1;
    }
    nvCtx->pictureIdxOwners[idx] = surface;
    nvCtx->pictureIdxAssigned = true;
    surface->pictureIdx = idx;
    touchPictureIdx(drv, surface);
    return true;
}

// Gives a picture index on nvCtx to a surface the decoder writes to that was
// never a render target, so nvBeginPicture never gave it one.
bool nvAcquirePictureIdx(NVContext *nvCtx, NVSurface *surface) {
    NVDriver *drv = nvCtx->drv;
    pthread_mutex_lock(&drv->objectCreationMutex);
    bool acquired = surface->pictureIdx >= 0 || acquirePictureIdxLocked(drv, nvCtx, surface);
    if (acquired) {
        touchPictureIdx(drv, surface);
    }
    pthread_mutex_unlock(&drv->objectCreationMutex);
    return acquired;
}

static void waitSurfaceResolved(NVDriver *drv, NVSurface *surface);

static cudaVideoCodec vaToCuCodec(VAProfile profile) {
    for (const NVCodec *c = __start_nvd_codecs; c < __stop_nvd_codecs; c++) {
        cudaVideoCodec cvc = c->computeCudaCodec(profile);
        if (cvc != cudaVideoCodec_NONE) {
            return cvc;
        }
    }

    return cudaVideoCodec_NONE;
}

static void resetProcessTransientState(void) {
    nvEncodeResetTransientState();

    pthread_mutex_lock(&cuda_init_backoff_mutex);
    cuda_init_retry_not_before_ns = 0;
    cuda_init_backoff_last_log_ns = 0;
    cuda_init_backoff_force_hard = false;
    pthread_mutex_unlock(&cuda_init_backoff_mutex);

    pthread_mutex_lock(&cuda_init_recovery_mutex);
    cuda_init_recovery_last_attempt_ns = 0;
    pthread_mutex_unlock(&cuda_init_recovery_mutex);

    __atomic_store_n(&vaImageCreateCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&vaImageDestroyCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&vaImageLiveBytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&vaImagePeakBytes, 0, __ATOMIC_RELAXED);

    eglResetProcessTransientState();
}

static void releaseGlobalCodecFunctionsLocked(void) {
    nvEncodeUnload();
    if (cv != NULL) {
        cuvid_free_functions(&cv);
        cv = NULL;
    }
    if (cu != NULL) {
        cuda_free_functions(&cu);
        cu = NULL;
    }
}

static void releaseGlobalCodecFunctions(void) {
    pthread_mutex_lock(&global_codec_loader_mutex);
    releaseGlobalCodecFunctionsLocked();
    pthread_mutex_unlock(&global_codec_loader_mutex);
}

static bool ensureGlobalCodecFunctionsLoaded(void) {
    pthread_mutex_lock(&global_codec_loader_mutex);

    if (cu != NULL && cv != NULL) {
        pthread_mutex_unlock(&global_codec_loader_mutex);
        return true;
    }

    if (cu != NULL || cv != NULL) {
        LOG("Releasing partially loaded global codec function tables before reload");
        releaseGlobalCodecFunctionsLocked();
    }

    int ret = cuda_load_functions(&cu, NULL);
    if (ret != 0) {
        cu = NULL;
        LOG("Failed to load CUDA functions");
        pthread_mutex_unlock(&global_codec_loader_mutex);
        return false;
    }

    ret = cuvid_load_functions(&cv, NULL);
    if (ret != 0) {
        cv = NULL;
        LOG("Failed to load NVDEC functions");
        releaseGlobalCodecFunctionsLocked();
        pthread_mutex_unlock(&global_codec_loader_mutex);
        return false;
    }

    CUresult cuInitRet = cu->cuInit(0);
    if (cuInitRet != CUDA_SUCCESS) {
        LOG("cuInit failed while loading global codec function tables: %d", cuInitRet);
        releaseGlobalCodecFunctionsLocked();
        pthread_mutex_unlock(&global_codec_loader_mutex);
        return false;
    }

    LOG("Global decode functions ready (cu=%p cv=%p)", cu, cv);
    pthread_mutex_unlock(&global_codec_loader_mutex);
    return true;
}

static bool doesGPUSupportCodec(cudaVideoCodec codec, int bitDepth, cudaVideoChromaFormat chromaFormat, uint32_t *width, uint32_t *height)
{
    CUVIDDECODECAPS videoDecodeCaps = {
        .eCodecType      = codec,
        .eChromaFormat   = chromaFormat,
        .nBitDepthMinus8 = bitDepth - 8
    };

    CHECK_CUDA_RESULT_RETURN(cv->cuvidGetDecoderCaps(&videoDecodeCaps), false);

    if (width != NULL) {
        *width = videoDecodeCaps.nMaxWidth;
    }
    if (height != NULL) {
        *height = videoDecodeCaps.nMaxHeight;
    }
    return (videoDecodeCaps.bIsSupported == 1);
}

static void* resolveSurfaces(void *param) {
    NVContext *ctx = (NVContext*) param;
    NVDriver *drv = ctx->drv;
    if (CHECK_CUDA_RESULT(cu->cuCtxPushCurrent(drv->cudaContext))) {
        pthread_mutex_lock(&ctx->resolveMutex);
        ctx->resolveThreadFailed = true;
        while (ctx->surfaceQueueReadIdx != ctx->surfaceQueueWriteIdx) {
            NVSurface *surface = ctx->surfaceQueue[ctx->surfaceQueueReadIdx];
            ctx->surfaceQueueReadIdx = (ctx->surfaceQueueReadIdx + 1) % ctx->surfaceQueueCapacity;
            setSurfaceResolving(surface, false);
        }
        pthread_cond_broadcast(&ctx->resolveCondition);
        pthread_mutex_unlock(&ctx->resolveMutex);
        return NULL;
    }

    LOG("[RT] Resolve thread for %p started", ctx);
    for (;;) {
        //wait for frame on queue
        pthread_mutex_lock(&ctx->resolveMutex);
        while (ctx->surfaceQueueReadIdx == ctx->surfaceQueueWriteIdx && !ctx->exiting) {
            pthread_cond_wait(&ctx->resolveCondition, &ctx->resolveMutex);
        }
        //A context can be destroyed while FFmpeg still holds decoded frames.
        //Resolve every queued surface before the decoder is destroyed so those
        //frames retain their backing images for a later vaGetImage call.
        if (ctx->surfaceQueueReadIdx == ctx->surfaceQueueWriteIdx) {
            pthread_mutex_unlock(&ctx->resolveMutex);
            goto out;
        }
        NVSurface *surface = ctx->surfaceQueue[ctx->surfaceQueueReadIdx++];
        if (ctx->surfaceQueueReadIdx >= ctx->surfaceQueueCapacity) {
            ctx->surfaceQueueReadIdx = 0;
        }
        pthread_mutex_unlock(&ctx->resolveMutex);
        LOG(
            "[DECODE][RT] dequeued surface=%p pictureIdx=%d read_idx=%zu write_idx=%zu decode_failed=%d",
            (void*)surface,
            surface != NULL ? surface->pictureIdx : -1,
            ctx->surfaceQueueReadIdx,
            ctx->surfaceQueueWriteIdx,
            surface != NULL ? surface->decodeFailed : 1
        );

        if (surface == NULL) {
            LOG("[DECODE][RT] dequeued NULL surface, skipping");
            continue;
        }

        CUdeviceptr deviceMemory = (CUdeviceptr) NULL;
        unsigned int pitch = 0;

        //map frame
        CUVIDPROCPARAMS procParams = {
            .progressive_frame = surface->progressiveFrame,
            .top_field_first = surface->topFieldFirst,
            .second_field = surface->secondField
        };

        const unsigned long long mapStartUs = nv_getmonotonic_us();
        CUresult mapResult = CUDA_SUCCESS;
        if (!surface->decodeFailed) {
            mapResult = cv->cuvidMapVideoFrame(
                ctx->decoder, surface->pictureIdx, &deviceMemory, &pitch, &procParams);
        }

        if (surface->decodeFailed || mapResult != CUDA_SUCCESS) {
            if (mapResult != CUDA_SUCCESS) {
                CHECK_CUDA_RESULT(mapResult);
            }
            LOG(
                "[DECODE][RT] map failed pictureIdx=%d decode_failed=%d cuerr=%d elapsed_us=%llu",
                surface->pictureIdx,
                surface->decodeFailed,
                mapResult,
                nv_getmonotonic_us() - mapStartUs
            );
            pthread_mutex_lock(&surface->mutex);
            surface->resolving = 0;
            pthread_cond_signal(&surface->cond);
            pthread_mutex_unlock(&surface->mutex);
            continue;
        }
        LOG(
            "[DECODE][RT] map success pictureIdx=%d device_ptr=%p pitch=%u elapsed_us=%llu",
            surface->pictureIdx,
            (void*)deviceMemory,
            pitch,
            nv_getmonotonic_us() - mapStartUs
        );

        //update cuarray
        const bool exportOk = drv->backend->exportCudaPtr(drv, deviceMemory, surface, pitch);
        LOG(
            "[DECODE][RT] exportCudaPtr result=%d pictureIdx=%d",
            exportOk,
            surface->pictureIdx
        );
        //unmap frame

        CUresult unmapResult = cv->cuvidUnmapVideoFrame(ctx->decoder, deviceMemory);
        if (unmapResult != CUDA_SUCCESS) {
            CHECK_CUDA_RESULT(unmapResult);
            LOG("[DECODE][RT] unmap failed pictureIdx=%d cuerr=%d", surface->pictureIdx, unmapResult);
        } else {
            LOG("[DECODE][RT] unmap success pictureIdx=%d", surface->pictureIdx);
        }
    }
out:
    // Clear resolving flag on any surfaces still in the queue so that
    // waitSurfaceResolved() doesn't hang if called after this thread exits.
    // This can happen when the context is destroyed while surfaces are still
    // in the resolve queue, then those surfaces are destroyed afterward.
    pthread_mutex_lock(&ctx->resolveMutex);
    while (ctx->surfaceQueueReadIdx != ctx->surfaceQueueWriteIdx) {
        NVSurface *surface = ctx->surfaceQueue[ctx->surfaceQueueReadIdx++];
        if (ctx->surfaceQueueReadIdx >= ctx->surfaceQueueCapacity) {
            ctx->surfaceQueueReadIdx = 0;
        }
        setSurfaceResolving(surface, false);
    }
    pthread_mutex_unlock(&ctx->resolveMutex);

    //release the decoder here to prevent multiple threads attempting it
    if (ctx->decoder != NULL) {
        CUresult result = cv->cuvidDestroyDecoder(ctx->decoder);
        ctx->decoder = NULL;
        if (result != CUDA_SUCCESS) {
            LOG("cuvidDestroyDecoder failed: %d", result);
        }
    }

    // resolve thread owns one pushed CUDA context for its lifetime.
    // Pop it on thread exit to avoid leaking context references.
    CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));

    LOG("[RT] Resolve thread for %p exiting", ctx);
    return NULL;
}

static VAStatus nvQueryConfigProfiles(
        VADriverContextP ctx,
        VAProfile *profile_list,	/* out */
        int *num_profiles			/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    //now filter out the codecs we don't support
    for (int i = 0; i < drv->profileCount; i++) {
        profile_list[i] = drv->profiles[i];
    }

    *num_profiles = drv->profileCount;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvQueryConfigProfiles2(
        VADriverContextP ctx,
        VAProfile *profile_list,	/* out */
        int *num_profiles			/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    int profiles = 0;
    if (doesGPUSupportCodec(cudaVideoCodec_MPEG2, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileMPEG2Simple;
        profile_list[profiles++] = VAProfileMPEG2Main;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_MPEG4, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileMPEG4Simple;
        profile_list[profiles++] = VAProfileMPEG4AdvancedSimple;
        profile_list[profiles++] = VAProfileMPEG4Main;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_VC1, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileVC1Simple;
        profile_list[profiles++] = VAProfileVC1Main;
        profile_list[profiles++] = VAProfileVC1Advanced;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_H264, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileH264Main;
        profile_list[profiles++] = VAProfileH264High;
        profile_list[profiles++] = VAProfileH264ConstrainedBaseline;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_JPEG, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileJPEGBaseline;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_H264_SVC, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileH264StereoHigh;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_H264_MVC, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileH264MultiviewHigh;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileHEVCMain;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_VP8, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileVP8Version0_3;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_VP9, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileVP9Profile0; //color depth: 8 bit, 4:2:0
    }
    if (doesGPUSupportCodec(cudaVideoCodec_AV1, 8, cudaVideoChromaFormat_420, NULL, NULL)) {
        profile_list[profiles++] = VAProfileAV1Profile0;
    }

    if (drv->supports16BitSurface) {
        if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 10, cudaVideoChromaFormat_420, NULL, NULL)) {
            profile_list[profiles++] = VAProfileHEVCMain10;
        }
        if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 12, cudaVideoChromaFormat_420, NULL, NULL)) {
            profile_list[profiles++] = VAProfileHEVCMain12;
        }
        if (doesGPUSupportCodec(cudaVideoCodec_VP9, 10, cudaVideoChromaFormat_420, NULL, NULL)) {
            profile_list[profiles++] = VAProfileVP9Profile2; //color depth: 10–12 bit, 4:2:0
        }
    }

    if (drv->supports444Surface) {
        if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 8, cudaVideoChromaFormat_444, NULL, NULL)) {
            profile_list[profiles++] = VAProfileHEVCMain444;
        }
        if (doesGPUSupportCodec(cudaVideoCodec_VP9, 8, cudaVideoChromaFormat_444, NULL, NULL)) {
            profile_list[profiles++] = VAProfileVP9Profile1; //color depth: 8 bit, 4:2:2, 4:4:0, 4:4:4
        }
        if (doesGPUSupportCodec(cudaVideoCodec_AV1, 8, cudaVideoChromaFormat_444, NULL, NULL)) {
            profile_list[profiles++] = VAProfileAV1Profile1;
        }

#if VA_CHECK_VERSION(1, 20, 0)
        if (drv->supports16BitSurface) {
            if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 10, cudaVideoChromaFormat_444, NULL, NULL)) {
                profile_list[profiles++] = VAProfileHEVCMain444_10;
            }
            if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 12, cudaVideoChromaFormat_444, NULL, NULL)) {
                profile_list[profiles++] = VAProfileHEVCMain444_12;
            }
            if (doesGPUSupportCodec(cudaVideoCodec_VP9, 10, cudaVideoChromaFormat_444, NULL, NULL)) {
                profile_list[profiles++] = VAProfileVP9Profile3; //color depth: 10–12 bit, 4:2:2, 4:4:0, 4:4:4
            }
        }
#endif
    }

    // Nvidia decoder doesn't support 422 chroma layout
#if 0
    if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 10, cudaVideoChromaFormat_422, NULL, NULL)) {
        profile_list[profiles++] = VAProfileHEVCMain422_10;
    }
    if (doesGPUSupportCodec(cudaVideoCodec_HEVC, 12, cudaVideoChromaFormat_422, NULL, NULL)) {
        profile_list[profiles++] = VAProfileHEVCMain422_12;
    }
#endif

    // Preserve the profiles confirmed by NVDEC before adding profiles that
    // may only be supported by NVENC. The public profile list is the union of
    // both capabilities, while entrypoint queries must keep them distinct.
    int decodeProfiles = 0;
    for (int i = 0; i < profiles; i++) {
        if (vaToCuCodec(profile_list[i]) != cudaVideoCodec_NONE) {
            profile_list[decodeProfiles++] = profile_list[i];
        }
    }
    profiles = decodeProfiles;
    drv->decodeProfileCount = profiles;
    memcpy(drv->decodeProfiles, profile_list, (size_t) profiles * sizeof(*profile_list));

    if (drv->supportsEncodeH264) {
        bool haveBaseline = false;
        bool haveMain = false;
        bool haveHigh = false;
        bool haveHigh10 = false;
        for (int i = 0; i < profiles; i++) {
            haveBaseline |= profile_list[i] == VAProfileH264ConstrainedBaseline;
            haveMain |= profile_list[i] == VAProfileH264Main;
            haveHigh |= profile_list[i] == VAProfileH264High;
            haveHigh10 |= profile_list[i] == NV_VA_PROFILE_H264_HIGH10;
        }
        if (!haveBaseline) {
            profile_list[profiles++] = VAProfileH264ConstrainedBaseline;
        }
        if (!haveMain) {
            profile_list[profiles++] = VAProfileH264Main;
        }
        if (!haveHigh) {
            profile_list[profiles++] = VAProfileH264High;
        }
        if (drv->supportsEncodeH26410Bit && !haveHigh10) {
            profile_list[profiles++] = NV_VA_PROFILE_H264_HIGH10;
        }
    }
    if (drv->supportsEncodeHEVC) {
        bool haveMain = false;
        bool haveMain10 = false;
        bool haveMain422_10 = false;
        bool haveMain444 = false;
        bool haveMain444_10 = false;
        for (int i = 0; i < profiles; i++) {
            haveMain |= profile_list[i] == VAProfileHEVCMain;
            haveMain10 |= profile_list[i] == VAProfileHEVCMain10;
            haveMain422_10 |= profile_list[i] == VAProfileHEVCMain422_10;
            haveMain444 |= profile_list[i] == VAProfileHEVCMain444;
            haveMain444_10 |= profile_list[i] == VAProfileHEVCMain444_10;
        }
        if (!haveMain) {
            profile_list[profiles++] = VAProfileHEVCMain;
        }
        if (drv->supportsEncodeHEVC10Bit && !haveMain10) {
            profile_list[profiles++] = VAProfileHEVCMain10;
        }
        if (drv->supportsEncodeHEVC10Bit && drv->supportsEncodeHEVC422 && !haveMain422_10) {
            profile_list[profiles++] = VAProfileHEVCMain422_10;
        }
        if (drv->supportsEncodeHEVC444 && !haveMain444) {
            profile_list[profiles++] = VAProfileHEVCMain444;
        }
        if (drv->supportsEncodeHEVC444 && drv->supportsEncodeHEVC10Bit && !haveMain444_10) {
            profile_list[profiles++] = VAProfileHEVCMain444_10;
        }
    }
    if (drv->supportsEncodeAV1) {
        bool haveProfile0 = false;
        for (int i = 0; i < profiles; i++) {
            haveProfile0 |= profile_list[i] == VAProfileAV1Profile0;
        }
        if (!haveProfile0) {
            profile_list[profiles++] = VAProfileAV1Profile0;
        }
    }

    profile_list[profiles++] = VAProfileNone;

    //now filter out the codecs we don't support
    for (int i = 0; i < profiles; i++) {
        bool supportedByDecode = isDecodeProfileSupportedByDriver(drv, profile_list[i]);
        bool supportedByEncode = isEncodeProfileSupportedByDriver(drv, profile_list[i]);
        bool supportedByVpp = profile_list[i] == VAProfileNone;
        if (!supportedByDecode && !supportedByEncode && !supportedByVpp) {
            for (int x = i; x < profiles-1; x++) {
                profile_list[x] = profile_list[x+1];
            }
            profiles--;
            i--;
        }
    }

    *num_profiles = profiles;

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvQueryConfigEntrypoints(
        VADriverContextP ctx,
        VAProfile profile,
        VAEntrypoint  *entrypoint_list,	/* out */
        int *num_entrypoints			/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    int count = 0;

    *num_entrypoints = 0;
    if (profile == VAProfileNone) {
        entrypoint_list[0] = VAEntrypointVideoProc;
        *num_entrypoints = 1;
        return VA_STATUS_SUCCESS;
    }

    if (isDecodeProfileSupportedByDriver(drv, profile)) {
        entrypoint_list[count++] = VAEntrypointVLD;
    }

    if (isEncodeProfileSupportedByDriver(drv, profile)) {
        entrypoint_list[count++] = VAEntrypointEncSlice;
    }

    if (count == 0) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    *num_entrypoints = count;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvGetConfigAttributes(
        VADriverContextP ctx,
        VAProfile profile,
        VAEntrypoint entrypoint,
        VAConfigAttrib *attrib_list,	/* in/out */
        int num_attribs
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    if (isVideoProcEntrypoint(entrypoint)) {
        if (profile != VAProfileNone) {
            return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
        }

        for (int i = 0; i < num_attribs; i++) {
            switch (attrib_list[i].type) {
            case VAConfigAttribRTFormat:
                attrib_list[i].value = getVideoProcRtFormatMask(drv);
                break;
            case VAConfigAttribMaxPictureWidth:
            case VAConfigAttribMaxPictureHeight:
                attrib_list[i].value = 16384;
                break;
            default:
                attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
                break;
            }
        }

        return VA_STATUS_SUCCESS;
    }

    if (isEncodeEntrypoint(entrypoint)) {
        return nvEncodeGetConfigAttributes(drv, profile, attrib_list, num_attribs);
    }

    if (entrypoint != VAEntrypointVLD || !isDecodeProfileSupportedByDriver(drv, profile)) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    for (int i = 0; i < num_attribs; i++)
    {
        if (attrib_list[i].type == VAConfigAttribRTFormat)
        {
            attrib_list[i].value = VA_RT_FORMAT_YUV420;
            switch (profile) {
            case VAProfileHEVCMain12:
            case VAProfileVP9Profile2:
                attrib_list[i].value |= VA_RT_FORMAT_YUV420_12;
                // Fall-through
            case VAProfileHEVCMain10:
            case VAProfileAV1Profile0:
                attrib_list[i].value |= VA_RT_FORMAT_YUV420_10;
                break;

            case VAProfileHEVCMain444_12:
            case VAProfileVP9Profile3:
                attrib_list[i].value |= VA_RT_FORMAT_YUV444_12 | VA_RT_FORMAT_YUV420_12;
                // Fall-through
            case VAProfileHEVCMain444_10:
            case VAProfileAV1Profile1:
                attrib_list[i].value |= VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV420_10;
                // Fall-through
            case VAProfileHEVCMain444:
            case VAProfileVP9Profile1:
                attrib_list[i].value |= VA_RT_FORMAT_YUV444;
                break;
            default:
                //do nothing
                break;
            }

            if (!drv->supports16BitSurface) {
                attrib_list[i].value &= ~(VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12);
            }
            if (!drv->supports444Surface) {
                attrib_list[i].value &= ~(VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12);
            }
        }
        else if (attrib_list[i].type == VAConfigAttribMaxPictureWidth)
        {
            doesGPUSupportCodec(vaToCuCodec(profile), 8, cudaVideoChromaFormat_420, &attrib_list[i].value, NULL);
        }
        else if (attrib_list[i].type == VAConfigAttribMaxPictureHeight)
        {
            doesGPUSupportCodec(vaToCuCodec(profile), 8, cudaVideoChromaFormat_420, NULL, &attrib_list[i].value);
        }
        else
        {
            attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
        }
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateConfig(
        VADriverContextP ctx,
        VAProfile profile,
        VAEntrypoint entrypoint,
        VAConfigAttrib *attrib_list,
        int num_attribs,
        VAConfigID *config_id		/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    if (isVideoProcEntrypoint(entrypoint)) {
        if (profile != VAProfileNone) {
            LOG("VideoProc requires VAProfileNone, got: %d", profile);
            return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
        }

        uint32_t selectedRtFormat = VA_RT_FORMAT_YUV420;
        const uint32_t supportedRtMask = getVideoProcRtFormatMask(drv);
        for (int i = 0; i < num_attribs; i++) {
            if (attrib_list[i].type != VAConfigAttribRTFormat) {
                continue;
            }
            const uint32_t requestedMask = attrib_list[i].value & supportedRtMask;
            if (requestedMask == 0) {
                return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
            }
            if (requestedMask & VA_RT_FORMAT_YUV420) {
                selectedRtFormat = VA_RT_FORMAT_YUV420;
#if NVENCAPI_MAJOR_VERSION >= 13
            } else if (requestedMask & VA_RT_FORMAT_YUV422) {
                selectedRtFormat = VA_RT_FORMAT_YUV422;
#endif
            } else if (requestedMask & VA_RT_FORMAT_YUV444) {
                selectedRtFormat = VA_RT_FORMAT_YUV444;
            } else if (requestedMask & VA_RT_FORMAT_YUV420_10) {
                selectedRtFormat = VA_RT_FORMAT_YUV420_10;
            } else if (requestedMask & VA_RT_FORMAT_YUV420_12) {
                selectedRtFormat = VA_RT_FORMAT_YUV420_12;
#if NVENCAPI_MAJOR_VERSION >= 13
            } else if (requestedMask & VA_RT_FORMAT_YUV422_10) {
                selectedRtFormat = VA_RT_FORMAT_YUV422_10;
            } else if (requestedMask & VA_RT_FORMAT_YUV422_12) {
                selectedRtFormat = VA_RT_FORMAT_YUV422_12;
#endif
            } else if (requestedMask & VA_RT_FORMAT_YUV444_10) {
                selectedRtFormat = VA_RT_FORMAT_YUV444_10;
            } else if (requestedMask & VA_RT_FORMAT_YUV444_12) {
                selectedRtFormat = VA_RT_FORMAT_YUV444_12;
            } else if (requestedMask & VA_RT_FORMAT_RGB32) {
                selectedRtFormat = VA_RT_FORMAT_RGB32;
            }
            break;
        }

        Object obj = allocateObject(drv, OBJECT_TYPE_CONFIG, sizeof(NVConfig));
        NVConfig *cfg = (NVConfig*) obj->obj;
        cfg->profile = profile;
        cfg->entrypoint = entrypoint;
        cfg->cudaCodec = cudaVideoCodec_NONE;
        cfg->rateControl = 0;

        switch (selectedRtFormat) {
        case VA_RT_FORMAT_YUV420:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
            cfg->chromaFormat = cudaVideoChromaFormat_420;
            cfg->bitDepth = 8;
            break;
#if NVENCAPI_MAJOR_VERSION >= 13
        case VA_RT_FORMAT_YUV422:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_NV16;
            cfg->chromaFormat = cudaVideoChromaFormat_422;
            cfg->bitDepth = 8;
            break;
#endif
        case VA_RT_FORMAT_YUV420_10:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->chromaFormat = cudaVideoChromaFormat_420;
            cfg->bitDepth = 10;
            break;
        case VA_RT_FORMAT_YUV420_12:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->chromaFormat = cudaVideoChromaFormat_420;
            cfg->bitDepth = 12;
            break;
#if NVENCAPI_MAJOR_VERSION >= 13
        case VA_RT_FORMAT_YUV422_10:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P216;
            cfg->chromaFormat = cudaVideoChromaFormat_422;
            cfg->bitDepth = 10;
            break;
        case VA_RT_FORMAT_YUV422_12:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P216;
            cfg->chromaFormat = cudaVideoChromaFormat_422;
            cfg->bitDepth = 12;
            break;
#endif
        case VA_RT_FORMAT_YUV444:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 8;
            break;
        case VA_RT_FORMAT_YUV444_10:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 10;
            break;
        case VA_RT_FORMAT_YUV444_12:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 12;
            break;
        case VA_RT_FORMAT_RGB32:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 8;
            break;
        default:
            deleteObject(drv, obj->id);
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        }

        *config_id = obj->id;
        return VA_STATUS_SUCCESS;
    }

    if (isEncodeEntrypoint(entrypoint)) {
        return nvEncodeCreateConfig(drv, profile, entrypoint, attrib_list, num_attribs, config_id);
    }

    cudaVideoCodec cudaCodec = vaToCuCodec(profile);
    if (cudaCodec == cudaVideoCodec_NONE || !isDecodeProfileSupportedByDriver(drv, profile)) {
        LOG("Profile not supported: %d", profile);
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    if (entrypoint != VAEntrypointVLD) {
        LOG("Entrypoint not supported: %d", entrypoint);
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }

    Object obj = allocateObject(drv, OBJECT_TYPE_CONFIG, sizeof(NVConfig));
    NVConfig *cfg = (NVConfig*) obj->obj;
    cfg->profile = profile;
    cfg->entrypoint = entrypoint;

    //this will contain all the attributes the client cares about
    //for (int i = 0; i < num_attribs; i++) {
    //  LOG("got config attrib: %d %d %d", i, attrib_list[i].type, attrib_list[i].value);
    //}

    cfg->cudaCodec = cudaCodec;
    cfg->chromaFormat = cudaVideoChromaFormat_420;
    cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
    cfg->bitDepth = 8;
    cfg->rateControl = 0;
    uint32_t rtFormat = 0;
    for (int i = 0; i < num_attribs; i++) {
        if (attrib_list[i].type == VAConfigAttribRTFormat) {
            rtFormat = attrib_list[i].value;
            break;
        }
    }

    if (drv->supports16BitSurface) {
        switch(cfg->profile) {
        case VAProfileHEVCMain10:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->bitDepth = 10;
            break;
        case VAProfileHEVCMain12:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->bitDepth = 12;
            break;
        case VAProfileVP9Profile2:
        case VAProfileAV1Profile0:
            // If the user provides an RTFormat, we can use that to identify which decoder
            // configuration is appropriate. If a format is not required here, the caller
            // must pass render targets to createContext so we can use those to establish
            // the surface format and bit depth.
            if (rtFormat != 0) {
                if ((rtFormat & VA_RT_FORMAT_YUV420_12) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
                    cfg->bitDepth = 12;
                } else if ((rtFormat & VA_RT_FORMAT_YUV420_10) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
                    cfg->bitDepth = 10;
                }
            } else {
                if (cfg->profile == VAProfileVP9Profile2) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
                    cfg->bitDepth = 10;
                } else {
                    LOG("Unable to determine surface type for VP9/AV1 codec due to no RTFormat specified.");
                }
            }
        default:
            break;
        }
    }

    if (drv->supports444Surface) {
        switch(cfg->profile) {
        case VAProfileHEVCMain444:
        case VAProfileVP9Profile1:
        case VAProfileAV1Profile1:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 8;
            break;
        default:
            break;
        }
    }

    if (drv->supports444Surface && drv->supports16BitSurface) {
        switch(cfg->profile) {
        case VAProfileHEVCMain444_10:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 10;
            break;
        case VAProfileHEVCMain444_12:
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 12;
            break;
        case VAProfileVP9Profile3:
        case VAProfileAV1Profile1:
            // If the user provides an RTFormat, we can use that to identify which decoder
            // configuration is appropriate. If a format is not required here, the caller
            // must pass render targets to createContext so we can use those to establish
            // the surface format and bit depth.
            if (rtFormat != 0) {
                if ((rtFormat & VA_RT_FORMAT_YUV444_12) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
                    cfg->chromaFormat = cudaVideoChromaFormat_444;
                    cfg->bitDepth = 12;
                } else if ((rtFormat & VA_RT_FORMAT_YUV444_10) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
                    cfg->chromaFormat = cudaVideoChromaFormat_444;
                    cfg->bitDepth = 10;
                } else if ((rtFormat & VA_RT_FORMAT_YUV444) != 0) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444;
                    cfg->chromaFormat = cudaVideoChromaFormat_444;
                    cfg->bitDepth = 8;
                }
            } else {
                if (cfg->profile == VAProfileVP9Profile3) {
                    cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
                    cfg->chromaFormat = cudaVideoChromaFormat_444;
                    cfg->bitDepth = 10;
                }
            }
        default:
            break;
        }
    }

    *config_id = obj->id;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvDestroyConfig(
        VADriverContextP ctx,
        VAConfigID config_id
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    deleteObject(drv, config_id);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvQueryConfigAttributes(
        VADriverContextP ctx,
        VAConfigID config_id,
        VAProfile *profile,		/* out */
        VAEntrypoint *entrypoint, 	/* out */
        VAConfigAttrib *attrib_list,	/* out */
        int *num_attribs		/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVConfig *cfg = (NVConfig*) getObjectPtr(drv, OBJECT_TYPE_CONFIG, config_id);

    if (cfg == NULL) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if (cfg->entrypoint == VAEntrypointVideoProc) {
        *profile = cfg->profile;
        *entrypoint = cfg->entrypoint;
        int i = 0;
        attrib_list[i].value = VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_RGB32;
        attrib_list[i].type = VAConfigAttribRTFormat;
        if (drv->supports16BitSurface) {
            attrib_list[i].value |= VA_RT_FORMAT_YUV420_10;
        }
        i++;
        *num_attribs = i;
        return VA_STATUS_SUCCESS;
    }

    *profile = cfg->profile;
    *entrypoint = cfg->entrypoint;
    int i = 0;

    if (isVideoProcEntrypoint(cfg->entrypoint)) {
        attrib_list[i].value = getVideoProcRtFormatMask(drv);
        attrib_list[i].type = VAConfigAttribRTFormat;
        i++;
        attrib_list[i].value = 16384;
        attrib_list[i].type = VAConfigAttribMaxPictureWidth;
        i++;
        attrib_list[i].value = 16384;
        attrib_list[i].type = VAConfigAttribMaxPictureHeight;
        i++;
        *num_attribs = i;
        return VA_STATUS_SUCCESS;
    }

    if (isEncodeEntrypoint(cfg->entrypoint)) {
        return nvEncodeQueryConfigAttributes(drv, cfg, attrib_list, num_attribs);
    }

    attrib_list[i].value = VA_RT_FORMAT_YUV420;
    attrib_list[i].type = VAConfigAttribRTFormat;
    switch (cfg->profile) {
    case VAProfileHEVCMain12:
    case VAProfileVP9Profile2:
        attrib_list[i].value |= VA_RT_FORMAT_YUV420_12;
        // Fall-through
    case VAProfileHEVCMain10:
    case VAProfileAV1Profile0:
        attrib_list[i].value |= VA_RT_FORMAT_YUV420_10;
        break;

    case VAProfileHEVCMain444_12:
    case VAProfileVP9Profile3:
        attrib_list[i].value |= VA_RT_FORMAT_YUV444_12 | VA_RT_FORMAT_YUV420_12;
        // Fall-through
    case VAProfileHEVCMain444_10:
    case VAProfileAV1Profile1:
        attrib_list[i].value |= VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV420_10;
        // Fall-through
    case VAProfileHEVCMain444:
    case VAProfileVP9Profile1:
        attrib_list[i].value |= VA_RT_FORMAT_YUV444;
        break;
    default:
        //do nothing
        break;
    }

    if (!drv->supports16BitSurface) {
        attrib_list[i].value &= ~(VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12);
    }
    if (!drv->supports444Surface) {
        attrib_list[i].value &= ~(VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12);
    }

    i++;
    *num_attribs = i;
    return VA_STATUS_SUCCESS;
}

typedef struct {
    bool valid;
    uint32_t memoryType;
    uint32_t pixelFormat;
    uint32_t width;
    uint32_t height;
    uint32_t dataSize;
    uint32_t numPlanes;
    uint32_t pitches[4];
    uint32_t offsets[4];
    int fds[4];
    uint32_t numFds;
} ImportedSurface;

static void initImportedSurface(ImportedSurface *imported) {
    memset(imported, 0, sizeof(*imported));
    for (int i = 0; i < 4; i++) {
        imported->fds[i] = -1;
    }
}

static __attribute__((unused)) void parseSurfaceImportAttributes(VASurfaceAttrib *attribList, unsigned int numAttribs, ImportedSurface *imported) {
    initImportedSurface(imported);
    void *externalDescriptor = NULL;

    for (unsigned int i = 0; i < numAttribs; i++) {
        switch (attribList[i].type) {
        case VASurfaceAttribMemoryType:
            imported->memoryType = (uint32_t) attribList[i].value.value.i;
            break;
        case VASurfaceAttribExternalBufferDescriptor:
            externalDescriptor = attribList[i].value.value.p;
            break;
        case VASurfaceAttribPixelFormat:
            imported->pixelFormat = (uint32_t) attribList[i].value.value.i;
            break;
        default:
            break;
        }
    }

    if (externalDescriptor == NULL) {
        return;
    }

    if ((imported->memoryType & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME) != 0) {
        VASurfaceAttribExternalBuffers *ext = (VASurfaceAttribExternalBuffers*) externalDescriptor;
        imported->pixelFormat = ext->pixel_format != 0 ? ext->pixel_format : imported->pixelFormat;
        imported->width = ext->width;
        imported->height = ext->height;
        imported->dataSize = ext->data_size;
        imported->numPlanes = ext->num_planes;
        imported->numFds = ext->num_buffers;
        if (imported->numPlanes > 4 || imported->numFds == 0 || imported->numFds > 4 || ext->buffers == NULL) {
            imported->valid = false;
            return;
        }
        for (uint32_t i = 0; i < imported->numPlanes; i++) {
            imported->pitches[i] = ext->pitches[i];
            imported->offsets[i] = ext->offsets[i];
        }
        for (uint32_t i = 0; i < imported->numFds; i++) {
            imported->fds[i] = (int) ext->buffers[i];
        }
        imported->valid = true;
    } else if ((imported->memoryType & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) != 0) {
        VADRMPRIMESurfaceDescriptor *desc = (VADRMPRIMESurfaceDescriptor*) externalDescriptor;
        imported->pixelFormat = desc->fourcc;
        imported->width = desc->width;
        imported->height = desc->height;
        imported->numFds = desc->num_objects;
        if (desc->num_layers == 0 || imported->numFds == 0 || imported->numFds > 4) {
            imported->valid = false;
            return;
        }
        for (uint32_t i = 0; i < imported->numFds; i++) {
            imported->fds[i] = desc->objects[i].fd;
            imported->dataSize += desc->objects[i].size;
        }
        // A planar surface may be described either as one layer holding every
        // plane, or as several single-plane layers (e.g. NV12 as separate Y and
        // UV layers). Flatten all layers into one plane list so chroma isn't
        // dropped when the client uses the multi-layer form.
        uint32_t planeIdx = 0;
        for (uint32_t l = 0; l < desc->num_layers; l++) {
            for (uint32_t p = 0; p < desc->layers[l].num_planes; p++) {
                if (planeIdx >= 4) {
                    imported->valid = false;
                    return;
                }
                imported->pitches[planeIdx] = desc->layers[l].pitch[p];
                imported->offsets[planeIdx] = desc->layers[l].offset[p];
                planeIdx++;
            }
        }
        imported->numPlanes = planeIdx;
        imported->valid = planeIdx > 0;
    }
}

static bool importExternalBackingToCuda(NVDriver *drv, BackingImage *img) {
    if (img->fds[0] < 0 || img->totalSize == 0) {
        return false;
    }

    int importFd = dup(img->fds[0]);
    if (importFd < 0) {
        return false;
    }

    CUDA_EXTERNAL_MEMORY_HANDLE_DESC extMemDesc = {
        .type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD,
        .handle.fd = importFd,
        .flags = 0,
        .size = img->totalSize
    };
    LOG_DEBUG("Importing external memory to CUDA: fd=%d size=%u", importFd, img->totalSize);
    if (CHECK_CUDA_RESULT(drv->cu->cuImportExternalMemory(&img->extMem, &extMemDesc))) {
        // libcuda takes ownership of importFd and closes it even when the import
        // fails (observed with 615.71.09). Closing it again here races with other
        // threads that may already have reused the descriptor number.
        return false;
    }
    img->isSingleBuffer = true;

    const NVFormatInfo *fmtInfo = &formatsInfo[img->format];
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mipmapArrayDesc = {
            .arrayDesc = {
                .Width = img->width >> fmtInfo->plane[i].ss.x,
                .Height = img->height >> fmtInfo->plane[i].ss.y,
                .Depth = 0,
                .Format = fmtInfo->bppc == 1 ? CU_AD_FORMAT_UNSIGNED_INT8 : CU_AD_FORMAT_UNSIGNED_INT16,
                .NumChannels = fmtInfo->plane[i].channelCount,
                .Flags = 0
            },
            .numLevels = 1,
            .offset = (unsigned long long) img->offsets[i]
        };
        if (CHECK_CUDA_RESULT(drv->cu->cuExternalMemoryGetMappedMipmappedArray(&img->cudaImages[i].mipmapArray, img->extMem, &mipmapArrayDesc)) ||
            CHECK_CUDA_RESULT(drv->cu->cuMipmappedArrayGetLevel(&img->arrays[i], img->cudaImages[i].mipmapArray, 0))) {
            goto fail;
        }
    }

    return true;

fail:
    // Release the CUDA arrays/mipmaps created so far and the external memory
    // object; the caller only frees the BackingImage struct and its fds.
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (img->arrays[i] != NULL) {
            CHECK_CUDA_RESULT(drv->cu->cuArrayDestroy(img->arrays[i]));
            img->arrays[i] = NULL;
        }
        if (img->cudaImages[i].mipmapArray != NULL) {
            CHECK_CUDA_RESULT(drv->cu->cuMipmappedArrayDestroy(img->cudaImages[i].mipmapArray));
            img->cudaImages[i].mipmapArray = NULL;
        }
    }
    if (img->extMem != NULL) {
        CHECK_CUDA_RESULT(drv->cu->cuDestroyExternalMemory(img->extMem));
        img->extMem = NULL;
    }
    return false;
}

static bool importExternalBufferToCuda(NVDriver *drv, BackingImage *img) {
    if (img->fds[0] < 0 || img->totalSize == 0 || drv->cu->cuExternalMemoryGetMappedBuffer == NULL) {
        return false;
    }

    int importFd = dup(img->fds[0]);
    if (importFd < 0) {
        return false;
    }

    CUDA_EXTERNAL_MEMORY_HANDLE_DESC extMemDesc = {
        .type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD,
        .handle.fd = importFd,
        .flags = 0,
        .size = img->totalSize
    };
    if (CHECK_CUDA_RESULT(drv->cu->cuImportExternalMemory(&img->extMem, &extMemDesc))) {
        // libcuda takes ownership of importFd and closes it even when the import
        // fails (observed with 615.71.09). Closing it again here races with other
        // threads that may already have reused the descriptor number.
        return false;
    }

    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bufferDesc = {
        .offset = 0,
        .size = img->totalSize,
        .flags = 0
    };
    if (CHECK_CUDA_RESULT(drv->cu->cuExternalMemoryGetMappedBuffer(&img->externalDevicePtr, img->extMem, &bufferDesc))) {
        CHECK_CUDA_RESULT(drv->cu->cuDestroyExternalMemory(img->extMem));
        img->extMem = NULL;
        return false;
    }

    img->externalDeviceSize = img->totalSize;
    img->isSingleBuffer = true;
    char fourcc[5];
    LOG_DEBUG("Imported external %s surface as CUDA mapped buffer", fourccString((uint32_t) img->fourcc, fourcc));
    return true;
}

static bool mapExternalBacking(BackingImage *img) {
    if (img->fds[0] < 0 || img->totalSize == 0) {
        return false;
    }

    img->externalMapping = mmap(NULL, img->totalSize, PROT_READ | PROT_WRITE, MAP_SHARED, img->fds[0], 0);
    if (img->externalMapping == MAP_FAILED) {
        img->externalMapping = NULL;
        return false;
    }
    img->externalMappingSize = img->totalSize;
    return true;
}

static __attribute__((unused)) BackingImage *createImportedBackingImage(NVDriver *drv, const ImportedSurface *imported, uint32_t width, uint32_t height) {
    NVFormat format = nvFormatFromSurfaceFourcc(imported->pixelFormat);
    if (format == NV_FORMAT_NONE || imported->numPlanes == 0 || imported->fds[0] < 0) {
        return NULL;
    }

    BackingImage *img = calloc(1, sizeof(BackingImage));
    if (img == NULL) {
        return NULL;
    }
    for (int i = 0; i < 4; i++) {
        img->fds[i] = -1;
    }

    img->isExternalBuffer = true;
    img->format = format;
    img->width = width;
    img->height = height;
    img->fourcc = (int) imported->pixelFormat;
    img->totalSize = imported->dataSize;
    for (uint32_t i = 0; i < imported->numFds && i < 4; i++) {
        img->fds[i] = dup(imported->fds[i]);
        if (img->fds[i] < 0) {
            goto fail;
        }
        cacheBackingImageFdStat(img, (int) i);
    }
    off_t realSize = lseek(img->fds[0], 0, SEEK_END);
    if (realSize > 0) {
        img->totalSize = (uint32_t) realSize;
        lseek(img->fds[0], 0, SEEK_SET);
    }
    for (uint32_t i = 0; i < imported->numPlanes && i < 4; i++) {
        img->strides[i] = (int) imported->pitches[i];
        img->offsets[i] = (int) imported->offsets[i];
        img->size[i] = imported->dataSize;
    }

    BackingImage *existing = retainBackingImageByFd(drv, imported->fds[0], format, width, height);
    if (existing != NULL) {
        nvBackingImageCopyColorMetadata(img, existing);
        const NVFormatInfo *fmtInfo = &formatsInfo[format];
        for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
            img->arrays[i] = existing->arrays[i];
            img->strides[i] = existing->strides[i];
            img->offsets[i] = existing->offsets[i];
            img->size[i] = existing->size[i];
            img->mods[i] = existing->mods[i];
        }
        img->totalSize = existing->totalSize != 0 ? existing->totalSize : existing->size[0];
        img->borrowedCudaResources = true;
        img->borrowedBackingImage = existing;
        LOG_DEBUG("Imported surface reused backing image color metadata: imported=%p backing=%p color_standard=%s(%d) full_range=%d",
            img, existing, nvColorStandardName(img->colorStandard), img->colorStandard, img->colorRangeFull);
        return img;
    }

    if (isRgbFourcc(imported->pixelFormat) && importExternalBufferToCuda(drv, img)) {
        return img;
    }

    if (mapExternalBacking(img)) {
        return img;
    }

    if (isRgbFourcc(imported->pixelFormat)) {
        char fourcc[5];
        LOG("Unable to mmap imported RGB surface %s", fourccString(imported->pixelFormat, fourcc));
        goto fail;
    }

    if (!importExternalBackingToCuda(drv, img)) {
        char fourcc[5];
        LOG("Unable to import external surface %s to CUDA", fourccString(imported->pixelFormat, fourcc));
        goto fail;
    }

    return img;

fail:
    for (int i = 0; i < 4; i++) {
        if (img->fds[i] >= 0) {
            close(img->fds[i]);
        }
    }
    if (img->externalMapping != NULL) {
        munmap(img->externalMapping, img->externalMappingSize);
    }
    free(img);
    return NULL;
}

static BackingImage *surfaceSyncBackingImage(NVSurface *surface) {
    if (surface == NULL || surface->backingImage == NULL) {
        return NULL;
    }
    if (surface->backingImage->borrowedBackingImage != NULL) {
        return surface->backingImage->borrowedBackingImage;
    }
    return surface->backingImage;
}

static void setSurfaceBackingImageResolving(NVSurface *surface, bool resolving) {
    BackingImage *img = surfaceSyncBackingImage(surface);
    if (img == NULL || !img->syncInitialized) {
        return;
    }

    pthread_mutex_lock(&img->mutex);
    img->resolving = resolving;
    if (!resolving) {
        pthread_cond_broadcast(&img->cond);
    }
    pthread_mutex_unlock(&img->mutex);
}

static void setSurfaceResolving(NVSurface *surface, bool resolving) {
    if (surface == NULL) {
        return;
    }

    setSurfaceBackingImageResolving(surface, resolving);

    pthread_mutex_lock(&surface->mutex);
    surface->resolving = resolving ? 1 : 0;
    if (!resolving) {
        pthread_cond_broadcast(&surface->cond);
    }
    pthread_mutex_unlock(&surface->mutex);
}

void nvSetSurfaceResolving(NVSurface *surface, bool resolving) {
    setSurfaceResolving(surface, resolving);
}

//call with the context current, after queueing the writes and before clearing the resolving flags
bool nvSurfaceRecordWrites(NVDriver *drv, NVSurface *surface) {
    BackingImage *img = surfaceSyncBackingImage(surface);
    bool recorded = false;
    if (img != NULL && img->syncInitialized) {
        pthread_mutex_lock(&img->mutex);
        if (img->writesDone == NULL &&
            CHECK_CUDA_RESULT(drv->cu->cuEventCreate(&img->writesDone, CU_EVENT_BLOCKING_SYNC | CU_EVENT_DISABLE_TIMING))) {
            img->writesDone = NULL;
        }
        recorded = img->writesDone != NULL && !CHECK_CUDA_RESULT(drv->cu->cuEventRecord(img->writesDone, 0));
        pthread_mutex_unlock(&img->mutex);
    }
    return recorded || !CHECK_CUDA_RESULT(drv->cu->cuStreamSynchronize(0));
}

static void waitSurfaceResolved(NVDriver *drv, NVSurface *surface) {
    if (surface == NULL) {
        return;
    }

    pthread_mutex_lock(&surface->mutex);
    while (surface->resolving) {
        pthread_cond_wait(&surface->cond, &surface->mutex);
    }
    pthread_mutex_unlock(&surface->mutex);

    BackingImage *img = surfaceSyncBackingImage(surface);
    if (img == NULL || !img->syncInitialized) {
        return;
    }

    pthread_mutex_lock(&img->mutex);
    while (img->resolving) {
        pthread_cond_wait(&img->cond, &img->mutex);
    }
    CUevent writesDone = img->writesDone;
    pthread_mutex_unlock(&img->mutex);

    //the flags only say the writes were queued, wait for them to finish
    if (writesDone != NULL && !CHECK_CUDA_RESULT(cu->cuCtxPushCurrent(drv->cudaContext))) {
        CHECK_CUDA_RESULT(cu->cuEventSynchronize(writesDone));
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
    }
}

static void detachBackingImageFromSurface(NVDriver *drv, NVSurface *surface) {
    waitSurfaceResolved(drv, surface);
    drv->backend->detachBackingImageFromSurface(drv, surface);
}

// The activeVideoProcCalls counter keeps a VideoProc *context* alive across
// vaDestroyContext(), but nothing kept its *surfaces* alive: nvRenderPicture()
// resolves pipeline->surface to an NVSurface and copySurfaceBackingImage() then
// dereferences it (src->backingImage, src->progressiveFrame, the colour metadata,
// and a full CUDA copy) with no pin. A vaDestroySurfaces() racing that blit
// freed the surface and detached the backing image the copy was reading.
// Call with objectCreationMutex held, so lookup, the destroy check and the
// reference acquisition are atomic with respect to vaDestroySurfaces().
static bool surfaceAcquireVideoProcRead(NVSurface *surface) {
    if (surface == NULL || surface->destroying) {
        return false;
    }
    atomic_fetch_add(&surface->videoProcReads, 1);
    return true;
}

static void surfaceReleaseVideoProcRead(NVSurface *surface) {
    if (surface == NULL) {
        return;
    }
    if (atomic_fetch_sub(&surface->videoProcReads, 1) == 1) {
        pthread_mutex_lock(&surface->mutex);
        pthread_cond_broadcast(&surface->cond);
        pthread_mutex_unlock(&surface->mutex);
    }
}

static void waitSurfaceUnusedByVideoProc(NVSurface *surface) {
    if (surface == NULL) {
        return;
    }

    pthread_mutex_lock(&surface->mutex);
    while (atomic_load(&surface->videoProcReads) != 0) {
        pthread_cond_wait(&surface->cond, &surface->mutex);
    }
    pthread_mutex_unlock(&surface->mutex);
}

static VAStatus nvCreateSurfaces2(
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
    if (drv->enableNvenc) {
        return nvCreateEncodeSurfaces(ctx, format, width, height, surfaces,
                                     num_surfaces, attrib_list, num_attribs);
    }
    ImportedSurface imported;
    parseSurfaceImportAttributes(attrib_list, num_attribs, &imported);
    const bool importSurface = imported.valid;
    uint32_t surfaceFourcc = importSurface ? imported.pixelFormat : 0;

    cudaVideoSurfaceFormat nvFormat;
    cudaVideoChromaFormat chromaFormat;
    int bitdepth;

    switch (format)
    {
    case VA_RT_FORMAT_YUV420:
        nvFormat = cudaVideoSurfaceFormat_NV12;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 8;
        break;
    case VA_RT_FORMAT_YUV420_10:
        nvFormat = cudaVideoSurfaceFormat_P016;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 10;
        break;
    case VA_RT_FORMAT_YUV420_12:
        nvFormat = cudaVideoSurfaceFormat_P016;
        chromaFormat = cudaVideoChromaFormat_420;
        bitdepth = 12;
        break;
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
        nvFormat = cudaVideoSurfaceFormat_NV12;
        chromaFormat = cudaVideoChromaFormat_444;
        bitdepth = 8;
        break;

    default:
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

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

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

        if (importSurface) {
            BackingImage *img = createImportedBackingImage(drv, &imported, width, height);
            if (img == NULL) {
                // Roll back every surface object allocated in this call, including
                // the current one, so a failed import doesn't leak them. The
                // earlier surfaces (j < i) already have a BackingImage attached;
                // detach it first so its fds/mmap/CUDA external memory are freed
                // and any borrowCount taken on a cached image is released --
                // deleteObject only frees the NVSurface struct itself.
                for (uint32_t j = 0; j <= i; j++) {
                    NVSurface *rollbackSurface = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, surfaces[j]);
                    if (rollbackSurface != NULL && rollbackSurface->backingImage != NULL) {
                        detachBackingImageFromSurface(drv, rollbackSurface);
                    }
                    deleteObject(drv, surfaces[j]);
                }
                CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
                return VA_STATUS_ERROR_ALLOCATION_FAILED;
            }
            suf->backingImage = img;
            img->surface = suf;
            nvSurfaceCopyColorMetadataFromBackingImage(suf, img);
            char fourcc[5];
            LOG_DEBUG("Importing surface %ux%u, format %X/%s (%p) color_standard=%s(%d) full_range=%d",
                width, height, format, fourccString(surfaceFourcc, fourcc), suf,
                nvColorStandardName(suf->colorStandard), suf->colorStandard, suf->colorRangeFull);
        } else {
            LOG_DEBUG("Creating surface %ux%u, format %X (%p)", width, height, format, suf);
        }
    }

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateSurfaces(
        VADriverContextP ctx,
        int width,
        int height,
        int format,
        int num_surfaces,
        VASurfaceID *surfaces		/* out */
    )
{
    return nvCreateSurfaces2(ctx, format, width, height, surfaces, num_surfaces, NULL, 0);
}

static VAStatus nvDestroySurfaces(
        VADriverContextP ctx,
        VASurfaceID *surface_list,
        int num_surfaces
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    VAStatus status = VA_STATUS_SUCCESS;

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    for (int i = 0; i < num_surfaces; i++) {
        pthread_mutex_lock(&drv->objectCreationMutex);
        NVSurface *surface = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, surface_list[i]);
        if (surface == NULL || surface->destroying) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            status = VA_STATUS_ERROR_INVALID_SURFACE;
            break;
        }

        // Close the lookup-to-pin window before waiting. A VideoProc context
        // can retain this pointer between BeginPicture and RenderPicture.
        surface->destroying = true;
        ARRAY_FOR_EACH(Object, o, &drv->objects)
            if (o->type == OBJECT_TYPE_CONTEXT) {
                NVContext *nvCtx = (NVContext*) o->obj;
                if (nvCtx->codec != NULL && nvCtx->codec->surfaceDestroyed != NULL) {
                    nvCtx->codec->surfaceDestroyed(nvCtx, surface_list[i], surface);
                }
                // nvEndPicture may wait on the most recently queued surface before
                // resizing the decoder's display area; don't let it point at a
                // surface that is going away.
                if (nvCtx->lastQueuedSurface == surface) {
                    nvCtx->lastQueuedSurface = NULL;
                }
                if (nvCtx->entrypoint == VAEntrypointVideoProc && nvCtx->renderTarget == surface) {
                    // BeginPicture can leave a target resolving until RenderPicture.
                    // Once the target is retired, no new render can clear it.
                    if (nvCtx->activeVideoProcRenders == 0) {
                        setSurfaceResolving(surface, false);
                    }
                    nvCtx->renderTarget = NULL;
                }
            }
        END_FOR_EACH
        pthread_mutex_unlock(&drv->objectCreationMutex);

        LOG_DEBUG("Destroying surface %d (%p)", surface->pictureIdx, surface);

        // A VideoProc blit may still be reading this surface; let it finish
        // before the backing image is detached.
        waitSurfaceUnusedByVideoProc(surface);

        detachBackingImageFromSurface(drv, surface);

        //the resolve is done, so the context can hand the picture index out again
        pthread_mutex_lock(&drv->objectCreationMutex);
        releasePictureIdxLocked(drv, surface);
        pthread_mutex_unlock(&drv->objectCreationMutex);

        deleteObject(drv, surface_list[i]);
    }

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    return status;
}

static VAStatus nvCreateContext(
        VADriverContextP ctx,
        VAConfigID config_id,
        int picture_width,
        int picture_height,
        int flag,
        VASurfaceID *render_targets,
        int num_render_targets,
        VAContextID *context		/* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVConfig *cfg = (NVConfig*) getObjectPtr(drv, OBJECT_TYPE_CONFIG, config_id);

    if (cfg == NULL) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if (cfg->entrypoint == VAEntrypointVideoProc) {
        Object contextObj = allocateObject(drv, OBJECT_TYPE_CONTEXT, sizeof(NVContext));
        LOG("Creating VideoProc context id: %d", contextObj->id);

        NVContext *nvCtx = (NVContext*) contextObj->obj;
        nvCtx->drv = drv;
        nvCtx->contextId = contextObj->id;
        nvCtx->decoder = NULL;
        nvCtx->profile = cfg->profile;
        nvCtx->entrypoint = cfg->entrypoint;
        nvCtx->width = picture_width;
        nvCtx->height = picture_height;
        nvCtx->codec = NULL;
        nvCtx->resolveThreadStarted = false;
        nvCtx->vppPipelineSet = false;
        nvCtx->renderTarget = NULL;

        pthread_mutexattr_t attrib;
        pthread_mutexattr_init(&attrib);
        pthread_mutexattr_settype(&attrib, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&nvCtx->surfaceCreationMutex, &attrib);
        pthread_mutexattr_destroy(&attrib);

        pthread_mutex_init(&nvCtx->resolveMutex, NULL);
        pthread_cond_init(&nvCtx->resolveCondition, NULL);
        pthread_cond_init(&nvCtx->videoProcCondition, NULL);

        *context = contextObj->id;
        return VA_STATUS_SUCCESS;
    }

    LOG("Creating context with %d render targets, at %dx%d", num_render_targets, picture_width, picture_height);

    if (isEncodeEntrypoint(cfg->entrypoint)) {
        return nvEncodeCreateContext(drv, cfg, picture_width, picture_height, render_targets, num_render_targets, context);
    }

    //find the codec they've selected
    const NVCodec *selectedCodec = NULL;
    for (const NVCodec *c = __start_nvd_codecs; c < __stop_nvd_codecs; c++) {
        for (int i = 0; i < c->supportedProfileCount; i++) {
            if (c->supportedProfiles[i] == cfg->profile) {
                selectedCodec = c;
                break;
            }
        }
    }
    if (selectedCodec == NULL) {
        LOG("Unable to find codec for profile: %d", cfg->profile);
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    if (num_render_targets) {
        // Update the decoder configuration to match the passed in surfaces.
        NVSurface *surface = (NVSurface *) getObjectPtr(drv, OBJECT_TYPE_SURFACE, render_targets[0]);
        if (!surface) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        cfg->surfaceFormat = surface->format;
        cfg->chromaFormat = surface->chromaFormat;
        cfg->bitDepth = surface->bitDepth;
    }

    // Pick a bounded default when the client creates decode surfaces after the context.
    int surfaceCount = num_render_targets > 0 ? num_render_targets : nvDefaultDecodeSurfaceCount();

    if (surfaceCount > 32) {
        LOG("Application requested %d surface(s), limiting to 32. This may cause issues.", surfaceCount);
        surfaceCount = 32;
    }

    int display_area_width = picture_width;
    int display_area_height = picture_height;

    // If we're increasing the surface size for the chroma subsampling,
    // increase the displayArea to match
    switch(cfg->chromaFormat) {
        case cudaVideoChromaFormat_422:
            display_area_width = ROUND_UP(display_area_width, 2);
            break;
        case cudaVideoChromaFormat_420:
            display_area_width = ROUND_UP(display_area_width, 2);
            display_area_height = ROUND_UP(display_area_height, 2);
            break;
        default:
            // no change needed
            break;
    }

    CUVIDDECODECREATEINFO vdci = {
        .CodecType           = cfg->cudaCodec,
        .ulCreationFlags     = cudaVideoCreate_PreferCUVID,
        .ulIntraDecodeOnly   = 0, //TODO (flag & VA_PROGRESSIVE) != 0
        .display_area.right  = display_area_width,
        .display_area.bottom = display_area_height,
        .ChromaFormat        = cfg->chromaFormat,
        .OutputFormat        = cfg->surfaceFormat,
        .bitDepthMinus8      = cfg->bitDepth - 8,
        .DeinterlaceMode     = cudaVideoDeinterlaceMode_Weave,

        //we only ever map one frame at a time, so we can set this to 1
        //it isn't particually efficient to do this, but it is simple
        .ulNumOutputSurfaces = 1,
        //just allocate as many surfaces as have been created since we can never have as much information as the decode to guess correctly
        .ulNumDecodeSurfaces = surfaceCount,
        //.vidLock             = drv->vidLock
    };
    vdci.ulWidth = vdci.ulMaxWidth = vdci.ulTargetWidth = picture_width;
    vdci.ulHeight = vdci.ulMaxHeight = vdci.ulTargetHeight = picture_height;

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    CUvideodecoder decoder = NULL;
    if (CHECK_CUDA_RESULT(cv->cuvidCreateDecoder(&decoder, &vdci))) {
        // Pop the context even when decoder creation fails to avoid
        // accumulating pushed-context references across retries.
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    Object contextObj = allocateObject(drv, OBJECT_TYPE_CONTEXT, sizeof(NVContext));
    LOG("Creating decoder: %p for context id: %d", decoder, contextObj->id);

    NVContext *nvCtx = (NVContext*) contextObj->obj;
    nvCtx->drv = drv;
    nvCtx->contextId = contextObj->id;
    nvCtx->decoder = decoder;
    nvCtx->profile = cfg->profile;
    nvCtx->entrypoint = cfg->entrypoint;
    nvCtx->width = picture_width;
    nvCtx->height = picture_height;
    nvCtx->codec = selectedCodec;
    nvCtx->cudaCodec = cfg->cudaCodec;
    nvCtx->decoderSurfaceFormat = cfg->surfaceFormat;
    nvCtx->decoderChromaFormat = cfg->chromaFormat;
    nvCtx->decoderBitDepth = cfg->bitDepth;
    nvCtx->surfaceCount = surfaceCount;
    nvCtx->firstKeyframeValid = false;

    pthread_mutexattr_t attrib;
    pthread_mutexattr_init(&attrib);
    pthread_mutexattr_settype(&attrib, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&nvCtx->surfaceCreationMutex, &attrib);
    pthread_mutexattr_destroy(&attrib);

    pthread_mutex_init(&nvCtx->resolveMutex, NULL);
    pthread_cond_init(&nvCtx->resolveCondition, NULL);
    pthread_cond_init(&nvCtx->videoProcCondition, NULL);
    int err = pthread_create(&nvCtx->resolveThread, NULL, &resolveSurfaces, nvCtx);
    if (err != 0) {
        LOG("Unable to create resolve thread: %d", err);
        deleteObject(drv, contextObj->id);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    nvCtx->resolveThreadStarted = true;

    *context = contextObj->id;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvDestroyContext(
        VADriverContextP ctx,
        VAContextID context)
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    LOG("Destroying context: %d", context);

    // The lock is held across the whole teardown, for both entrypoints. A
    // decode context used to drop it before destroyContext(), which left a
    // window in which a concurrent nvBeginPicture()/nvRenderPicture() could
    // look the context up and start using it while destroyContext() was freeing
    // codecData, bitstreamBuffer and sliceOffsets underneath it. The resolve
    // thread takes resolveMutex but never objectCreationMutex, so joining it
    // with the lock held cannot deadlock.
    pthread_mutex_lock(&drv->objectCreationMutex);
    NVContext *nvCtx = (NVContext*) getObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);

    if (nvCtx == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }


    if (nvCtx->entrypoint != VAEntrypointVideoProc) {
        finishDecodeCalls(drv, nvCtx);
        if (!destroyContext(drv, nvCtx)) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        // The resolver has joined, so nothing can be mid-resolve on these
        // surfaces any more; release anyone still waiting on them.
        finishContextSurfacesLocked(drv, context);
        deleteObject(drv, context);
        pthread_mutex_unlock(&drv->objectCreationMutex);
        if (drv->backend->pruneDetachedBackingImages != NULL) {
            drv->backend->pruneDetachedBackingImages(drv);
        }
        return VA_STATUS_SUCCESS;
    }

    if (nvCtx->videoProcDestroying) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    finishVideoProcCalls(drv, nvCtx, context);
    if (!destroyContext(drv, nvCtx)) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    deleteObject(drv, context);
    pthread_mutex_unlock(&drv->objectCreationMutex);
    if (drv->backend->pruneDetachedBackingImages != NULL) {
        drv->backend->pruneDetachedBackingImages(drv);
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus recreateDecoderForSurface(NVContext *nvCtx, NVSurface *surface) {
    if (nvCtx->decoderSurfaceFormat == surface->format &&
        nvCtx->decoderChromaFormat == surface->chromaFormat &&
        nvCtx->decoderBitDepth == surface->bitDepth) {
        return VA_STATUS_SUCCESS;
    }

    if (nvCtx->pictureIdxAssigned) {
        LOG("Decoder/surface format mismatch after decode start: decoder format=%d chroma=%d bitDepth=%d, surface format=%d chroma=%d bitDepth=%d",
            nvCtx->decoderSurfaceFormat, nvCtx->decoderChromaFormat, nvCtx->decoderBitDepth,
            surface->format, surface->chromaFormat, surface->bitDepth);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    int display_area_width = nvCtx->width;
    int display_area_height = nvCtx->height;

    switch(surface->chromaFormat) {
        case cudaVideoChromaFormat_422:
            display_area_width = ROUND_UP(display_area_width, 2);
            break;
        case cudaVideoChromaFormat_420:
            display_area_width = ROUND_UP(display_area_width, 2);
            display_area_height = ROUND_UP(display_area_height, 2);
            break;
        default:
            break;
    }

    // Assign the width/height family explicitly rather than with a
    // self-referential designated initializer (.ulWidth = vdci.ulMaxWidth =
    // ...): reading a sibling member of the same aggregate while it is still
    // being initialized is undefined behaviour, and it only happens to work on
    // GCC/Clang.
    CUVIDDECODECREATEINFO vdci = {
        .CodecType           = nvCtx->cudaCodec,
        .ulCreationFlags     = cudaVideoCreate_PreferCUVID,
        .ulIntraDecodeOnly   = 0,
        .display_area.right  = display_area_width,
        .display_area.bottom = display_area_height,
        .ChromaFormat        = surface->chromaFormat,
        .OutputFormat        = surface->format,
        .bitDepthMinus8      = surface->bitDepth - 8,
        .DeinterlaceMode     = cudaVideoDeinterlaceMode_Weave,
        .ulNumOutputSurfaces = 1,
        .ulNumDecodeSurfaces = nvCtx->surfaceCount,
    };
    vdci.ulWidth = vdci.ulMaxWidth = vdci.ulTargetWidth = nvCtx->width;
    vdci.ulHeight = vdci.ulMaxHeight = vdci.ulTargetHeight = nvCtx->height;

    NVDriver *drv = nvCtx->drv;
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
    if (nvCtx->decoder != NULL) {
        CHECK_CUDA_RESULT(cv->cuvidDestroyDecoder(nvCtx->decoder));
        nvCtx->decoder = NULL;
    }

    CUvideodecoder decoder;
    CUresult result = cv->cuvidCreateDecoder(&decoder, &vdci);
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
    if (result != CUDA_SUCCESS) {
        LOG("cuvidCreateDecoder failed while matching first surface: %d", result);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    nvCtx->decoder = decoder;
    nvCtx->decoderSurfaceFormat = surface->format;
    nvCtx->decoderChromaFormat = surface->chromaFormat;
    nvCtx->decoderBitDepth = surface->bitDepth;
    //a new decoder starts out with the context-sized display area
    nvCtx->appliedDisplayWidth = 0;
    nvCtx->appliedDisplayHeight = 0;
    nvCtx->decoderHasDecoded = false;
    nvStatsIncrement(drv, NV_STAT_DECODER_CREATES);
    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateBuffer(
        VADriverContextP ctx,
        VAContextID context,		/* in */
        VABufferType type,		/* in */
        unsigned int size,		/* in */
        unsigned int num_elements,	/* in */
        void *data,			/* in */
        VABufferID *buf_id
    )
{
    //LOG("got buffer %p, type %x, size %u, elements %u", data, type, size, num_elements);
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    NVContext *nvCtx = (NVContext*) getObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);
    if (nvCtx == NULL) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    //TODO should pool these as most of the time these should be the same size
    Object bufferObject = allocateObject(drv, OBJECT_TYPE_BUFFER, sizeof(NVBuffer));
    *buf_id = bufferObject->id;

    NVBuffer *buf = (NVBuffer*) bufferObject->obj;
    buf->bufferType = type;
    buf->elements = num_elements;
    buf->size = num_elements * size;
    // NB: the buffer always starts at the client's data. This used to walk
    // backwards from the client's pointer to recover the VP8 frame header that
    // lives in front of the slice data, which read unrelated memory and made
    // NVDEC decode every VP8 frame to a single constant image.
    buf->offset = 0;

    if (type == VAEncCodedBufferType) {
        if (!ensureCodedDataBuffer(buf, buf->size)) {
            deleteObject(drv, bufferObject->id);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        clearCodedBuffer(buf);
        LOG(
            "created coded buffer id=%u requestedSize=%zu elements=%u",
            bufferObject->id,
            buf->size,
            buf->elements
        );
    } else {
        buf->ptr = memalign(16, buf->size);
        if (buf->ptr == NULL) {
            LOG("Unable to allocate buffer of %zu bytes", buf->size);
            deleteObject(drv, bufferObject->id);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }

        if (data != NULL) {
            memcpy(buf->ptr, data, buf->size);
        }
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvBufferSetNumElements(
        VADriverContextP ctx,
        VABufferID buf_id,	/* in */
        unsigned int num_elements	/* in */
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvMapBuffer(
        VADriverContextP ctx,
        VABufferID buf_id,	/* in */
        void **pbuf         /* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVBuffer *buf = getObjectPtr(drv, OBJECT_TYPE_BUFFER, buf_id);

    if (buf == NULL) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    if (buf->bufferType == VAEncCodedBufferType) {
        *pbuf = &buf->codedSegment;
        LOG(
            "mapped coded buffer id=%u size=%u status=0x%x",
            buf_id,
            buf->codedSegment.size,
            buf->codedSegment.status
        );
    } else {
        *pbuf = buf->ptr;
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvUnmapBuffer(
        VADriverContextP ctx,
        VABufferID buf_id	/* in */
    )
{
    return VA_STATUS_SUCCESS;
}

static VAStatus nvDestroyBuffer(
        VADriverContextP ctx,
        VABufferID buffer_id
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVBuffer *buf = getObjectPtr(drv, OBJECT_TYPE_BUFFER, buffer_id);

    if (buf == NULL) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    if (buf->ptr != NULL) {
        free(buf->ptr);
    }

    if (buf->codedData != NULL) {
        free(buf->codedData);
    }

    deleteObject(drv, buffer_id);

    return VA_STATUS_SUCCESS;
}

static uint8_t clampU8(int value) {
    if (value < 0) {
        return 0;
    }
    if (value > 255) {
        return 255;
    }
    return (uint8_t) value;
}

typedef struct {
    int vToR;
    int uToG;
    int vToG;
    int uToB;
} ColorMatrix;

typedef struct {
    int sampleShift;
    int yScale;
    int yOffset;
    int uvOffset;
    int rounding;
    int valueShift;
} VideoProcSampleInfo;

static const ColorMatrix kLimitedRangeColorMatrices[] = {
    { 409, 100, 208, 516 },
    { 459,  55, 136, 541 },
    { 430,  48, 167, 548 },
};

static const ColorMatrix kFullRangeColorMatrices[] = {
    { 359,  88, 183, 454 },
    { 403,  48, 120, 475 },
    { 377,  42, 146, 482 },
};

static const char *colorMatrixName(const ColorMatrix *matrix) {
    if (matrix == &kLimitedRangeColorMatrices[0] || matrix == &kFullRangeColorMatrices[0]) {
        return "BT.601";
    }
    if (matrix == &kLimitedRangeColorMatrices[1] || matrix == &kFullRangeColorMatrices[1]) {
        return "BT.709";
    }
    if (matrix == &kLimitedRangeColorMatrices[2] || matrix == &kFullRangeColorMatrices[2]) {
        return "BT.2020";
    }
    return "unknown";
}

static const char *sourceRangeName(uint8_t range) {
    switch (range) {
    case VA_SOURCE_RANGE_FULL:
        return "full";
    case VA_SOURCE_RANGE_REDUCED:
        return "limited";
    case VA_SOURCE_RANGE_UNKNOWN:
    default:
        return "unknown";
    }
}

static const char *effectiveRangeName(bool fullRange) {
    return fullRange ? "full" : "limited";
}

VAProcColorStandardType nvColorStandardFromMatrixCoefficients(uint8_t matrixCoefficients) {
    switch (matrixCoefficients) {
    case 1:
        return VAProcColorStandardBT709;
    case 4:
        return VAProcColorStandardBT470M;
    case 5:
        return VAProcColorStandardBT470BG;
    case 6:
        return VAProcColorStandardSMPTE170M;
    case 7:
        return VAProcColorStandardSMPTE240M;
    case 9:
        return VAProcColorStandardBT2020;
    default:
        return VAProcColorStandardNone;
    }
}

void nvSurfaceResetColorMetadata(NVSurface *surface) {
    if (surface == NULL) {
        return;
    }

    surface->colorStandard = VAProcColorStandardNone;
    surface->colorRangeFull = false;
}

void nvSurfaceSetColorMetadata(NVSurface *surface, VAProcColorStandardType colorStandard, bool colorRangeFull) {
    if (surface == NULL) {
        return;
    }

    surface->colorStandard = colorStandard;
    surface->colorRangeFull = colorRangeFull;
}

void nvSurfaceCopyColorMetadata(NVSurface *dst, const NVSurface *src) {
    if (dst == NULL || src == NULL) {
        return;
    }

    dst->colorStandard = src->colorStandard;
    dst->colorRangeFull = src->colorRangeFull;
}

static BackingImage *metadataBackingImage(BackingImage *img) {
    if (img != NULL && img->borrowedBackingImage != NULL) {
        return img->borrowedBackingImage;
    }
    return img;
}

static const BackingImage *constMetadataBackingImage(const BackingImage *img) {
    if (img != NULL && img->borrowedBackingImage != NULL) {
        return img->borrowedBackingImage;
    }
    return img;
}

void nvSurfaceCopyColorMetadataFromBackingImage(NVSurface *surface, const BackingImage *img) {
    const BackingImage *metadataImg = constMetadataBackingImage(img);
    if (surface == NULL || metadataImg == NULL) {
        return;
    }

    surface->colorStandard = metadataImg->colorStandard;
    surface->colorRangeFull = metadataImg->colorRangeFull;
}

void nvBackingImageStoreSurfaceColorMetadata(BackingImage *img, const NVSurface *surface) {
    BackingImage *metadataImg = metadataBackingImage(img);
    if (metadataImg == NULL || surface == NULL) {
        return;
    }

    metadataImg->colorStandard = surface->colorStandard;
    metadataImg->colorRangeFull = surface->colorRangeFull;
}

void nvBackingImageCopyColorMetadata(BackingImage *dst, const BackingImage *src) {
    const BackingImage *metadataSrc = constMetadataBackingImage(src);
    if (dst == NULL || metadataSrc == NULL) {
        return;
    }

    dst->colorStandard = metadataSrc->colorStandard;
    dst->colorRangeFull = metadataSrc->colorRangeFull;
}

const char *nvColorStandardName(VAProcColorStandardType colorStandard) {
    switch (colorStandard) {
    case VAProcColorStandardNone:
        return "None";
    case VAProcColorStandardBT601:
        return "BT.601";
    case VAProcColorStandardBT709:
        return "BT.709";
    case VAProcColorStandardBT470M:
        return "BT.470M";
    case VAProcColorStandardBT470BG:
        return "BT.470BG";
    case VAProcColorStandardSMPTE170M:
        return "SMPTE170M";
    case VAProcColorStandardSMPTE240M:
        return "SMPTE240M";
    case VAProcColorStandardGenericFilm:
        return "GenericFilm";
    case VAProcColorStandardSRGB:
        return "sRGB";
    case VAProcColorStandardSTRGB:
        return "stRGB";
    case VAProcColorStandardXVYCC601:
        return "xvYCC601";
    case VAProcColorStandardXVYCC709:
        return "xvYCC709";
    case VAProcColorStandardBT2020:
        return "BT.2020";
    case VAProcColorStandardExplicit:
        return "Explicit";
    default:
        return "unknown";
    }
}

static const ColorMatrix *colorMatrixForStandard(VAProcColorStandardType colorStandard, uint32_t width, bool fullRange) {
    const ColorMatrix *matrices = fullRange ? kFullRangeColorMatrices : kLimitedRangeColorMatrices;

    switch (colorStandard) {
    case VAProcColorStandardBT601:
    case VAProcColorStandardSMPTE170M:
    case VAProcColorStandardBT470M:
    case VAProcColorStandardBT470BG:
        return &matrices[0];
    case VAProcColorStandardBT709:
    case VAProcColorStandardSMPTE240M:
        return &matrices[1];
    case VAProcColorStandardBT2020:
        return &matrices[2];
    case VAProcColorStandardNone:
    default:
        return width >= 1280 ? &matrices[1] : &matrices[0];
    }
}

static VAProcColorStandardType effectiveSurfaceColorStandard(const NVSurface *src, const VAProcPipelineParameterBuffer *pipeline) {
    if (pipeline->surface_color_standard == VAProcColorStandardExplicit) {
        return nvColorStandardFromMatrixCoefficients(pipeline->input_color_properties.matrix_coefficients);
    }
    if (pipeline->surface_color_standard != VAProcColorStandardNone) {
        return pipeline->surface_color_standard;
    }
    if (src != NULL && src->colorStandard != VAProcColorStandardNone) {
        return src->colorStandard;
    }
    return VAProcColorStandardNone;
}

static bool effectiveSurfaceColorRangeFull(const NVSurface *src, const VAProcPipelineParameterBuffer *pipeline) {
    if (pipeline->input_color_properties.color_range == VA_SOURCE_RANGE_FULL) {
        return true;
    }
    if (pipeline->input_color_properties.color_range == VA_SOURCE_RANGE_REDUCED) {
        return false;
    }
    return src != NULL && src->colorRangeFull;
}

static VideoProcSampleInfo videoProcSampleInfoForFormat(NVFormat format, bool fullRange) {
    const int yScale = fullRange ? 256 : 298;
    switch (format) {
    case NV_FORMAT_P010:
        return (VideoProcSampleInfo) { 6, yScale, fullRange ? 0 : 64, 512, 512, 10 };
    case NV_FORMAT_P012:
        return (VideoProcSampleInfo) { 4, yScale, fullRange ? 0 : 256, 2048, 2048, 12 };
    case NV_FORMAT_NV12:
    default:
        return (VideoProcSampleInfo) { 0, yScale, fullRange ? 0 : 16, 128, 128, 8 };
    }
}

static bool loadVideoProcKernel(NVDriver *drv, bool is16Bit) {
    if (is16Bit) {
        static bool loggedP010KernelFailure = false;

        if (drv->p010ToArgbKernel != NULL) {
            return true;
        }
        if (drv->videoProcKernelP010Failed) {
            return false;
        }

        if (CHECK_CUDA_RESULT(drv->cu->cuModuleLoadData(&drv->videoProcModuleP010, p010ToArgbPtx)) ||
            CHECK_CUDA_RESULT(drv->cu->cuModuleGetFunction(&drv->p010ToArgbKernel, drv->videoProcModuleP010, "p010_to_argb"))) {
            if (drv->videoProcModuleP010 != NULL) {
                CHECK_CUDA_RESULT(drv->cu->cuModuleUnload(drv->videoProcModuleP010));
                drv->videoProcModuleP010 = NULL;
            }
            drv->p010ToArgbKernel = NULL;
            drv->videoProcKernelP010Failed = true;
            if (!loggedP010KernelFailure) {
                LOG("CUDA P010 VideoProc kernel unavailable, using CPU fallback");
                loggedP010KernelFailure = true;
            }
            return false;
        }

        return true;
    } else {
        static bool loggedNV12KernelFailure = false;

        if (drv->nv12ToArgbKernel != NULL) {
            return true;
        }
        if (drv->videoProcKernelFailed) {
            return false;
        }

        if (CHECK_CUDA_RESULT(drv->cu->cuModuleLoadData(&drv->videoProcModule, nv12ToArgbPtx)) ||
            CHECK_CUDA_RESULT(drv->cu->cuModuleGetFunction(&drv->nv12ToArgbKernel, drv->videoProcModule, "nv12_to_argb"))) {
            if (drv->videoProcModule != NULL) {
                CHECK_CUDA_RESULT(drv->cu->cuModuleUnload(drv->videoProcModule));
                drv->videoProcModule = NULL;
            }
            drv->nv12ToArgbKernel = NULL;
            drv->videoProcKernelFailed = true;
            if (!loggedNV12KernelFailure) {
                LOG("CUDA NV12 VideoProc kernel unavailable, using CPU fallback");
                loggedNV12KernelFailure = true;
            }
            return false;
        }

        return true;
    }
}

static uint32_t rgbOrderForFourcc(uint32_t fourcc) {
    switch (fourcc) {
    case VA_FOURCC_RGBA:
    case VA_FOURCC_RGBX:
        return 1;
    case VA_FOURCC_ARGB:
    case VA_FOURCC_XRGB:
        return 2;
    case VA_FOURCC_ABGR:
    case VA_FOURCC_XBGR:
        return 3;
    case VA_FOURCC_BGRA:
    case VA_FOURCC_BGRX:
    default:
        return 0;
    }
}

static size_t roundVideoProcBufferSize(size_t requiredSize) {
    const size_t blockSize = 1024 * 1024;
    if (requiredSize > SIZE_MAX - (blockSize - 1)) {
        return requiredSize;
    }
    return (requiredSize + blockSize - 1) & ~(blockSize - 1);
}

static bool ensureVideoProcBuffer(NVDriver *drv, CUdeviceptr *buffer, size_t *bufferSize, size_t requiredSize) {
    if (*bufferSize >= requiredSize && *buffer != 0) {
        return true;
    }
    if (*buffer != 0 && CHECK_CUDA_RESULT(drv->cu->cuMemFree(*buffer))) {
        *buffer = 0;
        *bufferSize = 0;
        return false;
    }
    *buffer = 0;
    *bufferSize = 0;
    const size_t allocSize = roundVideoProcBufferSize(requiredSize);
    if (CHECK_CUDA_RESULT(drv->cu->cuMemAlloc(buffer, allocSize))) {
        return false;
    }
    *bufferSize = allocSize;
    return true;
}

static bool ensureCpuVideoProcBuffer(void **buffer, size_t *bufferSize, size_t requiredSize) {
    if (*bufferSize >= requiredSize && *buffer != NULL) {
        return true;
    }

    const size_t allocSize = roundVideoProcBufferSize(requiredSize);
    void *newBuffer = realloc(*buffer, allocSize);
    if (newBuffer == NULL) {
        return false;
    }

    *buffer = newBuffer;
    *bufferSize = allocSize;
    return true;
}

static void writeRgbPixel(uint8_t *dst, uint32_t fourcc, uint8_t r, uint8_t g, uint8_t b) {
    switch (fourcc) {
    case VA_FOURCC_RGBA:
    case VA_FOURCC_RGBX:
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = 255;
        break;
    case VA_FOURCC_BGRA:
    case VA_FOURCC_BGRX:
        dst[0] = b;
        dst[1] = g;
        dst[2] = r;
        dst[3] = 255;
        break;
    case VA_FOURCC_ARGB:
    case VA_FOURCC_XRGB:
        dst[0] = 255;
        dst[1] = r;
        dst[2] = g;
        dst[3] = b;
        break;
    case VA_FOURCC_ABGR:
    case VA_FOURCC_XBGR:
        dst[0] = 255;
        dst[1] = b;
        dst[2] = g;
        dst[3] = r;
        break;
    default:
        dst[0] = b;
        dst[1] = g;
        dst[2] = r;
        dst[3] = 255;
        break;
    }
}

static bool convertNV12ToARGBCuda(NVDriver *drv, BackingImage *srcImg, BackingImage *dstImg, uint32_t width, uint32_t height, bool is16Bit, const ColorMatrix *matrix, VideoProcSampleInfo sampleInfo) {
    if (srcImg->arrays[0] == NULL || srcImg->arrays[1] == NULL) {
        return false;
    }

    const size_t bpp = is16Bit ? 2 : 1;
    const size_t ySize = (size_t) width * height * bpp;
    const size_t uvHeight = (height + 1) / 2;
    const size_t uvSize = (size_t) width * uvHeight * bpp;
    const size_t argbSize = (size_t) width * height * 4;
    CUdeviceptr dstDevice = dstImg->externalDevicePtr != 0 ? dstImg->externalDevicePtr + (CUdeviceptr) dstImg->offsets[0] : drv->videoProcArgbBuffer;
    uint32_t dstPitch = dstImg->externalDevicePtr != 0 ? (uint32_t) dstImg->strides[0] : width * 4;

    pthread_mutex_lock(&drv->exportMutex);
    if (!loadVideoProcKernel(drv, is16Bit) ||
        !ensureVideoProcBuffer(drv, &drv->videoProcYBuffer, &drv->videoProcYBufferSize, ySize) ||
        !ensureVideoProcBuffer(drv, &drv->videoProcUVBuffer, &drv->videoProcUVBufferSize, uvSize)) {
        goto fail;
    }
    if (dstImg->externalDevicePtr == 0 &&
        !ensureVideoProcBuffer(drv, &drv->videoProcArgbBuffer, &drv->videoProcArgbBufferSize, argbSize)) {
        goto fail;
    }
    if (dstImg->externalDevicePtr == 0) {
        dstDevice = drv->videoProcArgbBuffer;
    }

    CUDA_MEMCPY2D yCpy = {
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = srcImg->arrays[0],
        .dstMemoryType = CU_MEMORYTYPE_DEVICE,
        .dstDevice = drv->videoProcYBuffer,
        .dstPitch = width * bpp,
        .WidthInBytes = width * bpp,
        .Height = height
    };
    CUDA_MEMCPY2D uvCpy = {
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = srcImg->arrays[1],
        .dstMemoryType = CU_MEMORYTYPE_DEVICE,
        .dstDevice = drv->videoProcUVBuffer,
        .dstPitch = width * bpp,
        .WidthInBytes = width * bpp,
        .Height = uvHeight
    };
    // Queue the two input copies async on stream 0; the kernel below runs on
    // the same stream so it observes them in order. This drops two host-side
    // blocking waits per converted frame.
    if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2DAsync(&yCpy, 0)) ||
        CHECK_CUDA_RESULT(drv->cu->cuMemcpy2DAsync(&uvCpy, 0))) {
        goto fail;
    }

    uint32_t yPitch = width * bpp;
    uint32_t uvPitch = width * bpp;
    uint32_t order = rgbOrderForFourcc((uint32_t) dstImg->fourcc);
    uint32_t vToR = (uint32_t) matrix->vToR;
    uint32_t uToG = (uint32_t) matrix->uToG;
    uint32_t vToG = (uint32_t) matrix->vToG;
    uint32_t uToB = (uint32_t) matrix->uToB;
    uint32_t yScale = (uint32_t) sampleInfo.yScale;
    uint32_t sampleShift = (uint32_t) sampleInfo.sampleShift;
    uint32_t yOffset = (uint32_t) sampleInfo.yOffset;
    uint32_t uvOffset = (uint32_t) sampleInfo.uvOffset;
    uint32_t rounding = (uint32_t) sampleInfo.rounding;
    uint32_t valueShift = (uint32_t) sampleInfo.valueShift;
    void *nv12Args[] = {
        &drv->videoProcYBuffer,
        &drv->videoProcUVBuffer,
        &dstDevice,
        &width,
        &height,
        &yPitch,
        &uvPitch,
        &dstPitch,
        &order,
        &vToR,
        &uToG,
        &vToG,
        &uToB,
        &yScale,
        &yOffset,
        &uvOffset,
        &rounding,
        &valueShift
    };
    void *p010Args[] = {
        &drv->videoProcYBuffer,
        &drv->videoProcUVBuffer,
        &dstDevice,
        &width,
        &height,
        &yPitch,
        &uvPitch,
        &dstPitch,
        &order,
        &vToR,
        &uToG,
        &vToG,
        &uToB,
        &yScale,
        &sampleShift,
        &yOffset,
        &uvOffset,
        &rounding,
        &valueShift
    };
    void **args = is16Bit ? p010Args : nv12Args;
    CUfunction kernel = is16Bit ? drv->p010ToArgbKernel : drv->nv12ToArgbKernel;
    if (CHECK_CUDA_RESULT(drv->cu->cuLaunchKernel(kernel,
            (width + 15) / 16, (height + 15) / 16, 1,
            16, 16, 1, 0, 0, args, NULL))) {
        goto fail;
    }

    if (dstImg->externalDevicePtr == 0) {
        CUDA_MEMCPY2D argbCpy = {
            .srcMemoryType = CU_MEMORYTYPE_DEVICE,
            .srcDevice = drv->videoProcArgbBuffer,
            .srcPitch = width * 4,
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = dstImg->arrays[0],
            .WidthInBytes = width * 4,
            .Height = height
        };
        if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&argbCpy))) {
            goto fail;
        }
    }

    pthread_mutex_unlock(&drv->exportMutex);
    return true;

fail:
    pthread_mutex_unlock(&drv->exportMutex);
    return false;
}

static bool convertNV12ToARGB(NVDriver *drv, BackingImage *srcImg, BackingImage *dstImg, uint32_t width, uint32_t height, const ColorMatrix *matrix, VideoProcSampleInfo sampleInfo) {
    const bool is16Bit = srcImg->format == NV_FORMAT_P010 || srcImg->format == NV_FORMAT_P012;
    const char *formatName = is16Bit ? "P010/P012" : "NV12";

    if (dstImg->externalMapping == NULL || dstImg->externalDevicePtr != 0) {
        if (convertNV12ToARGBCuda(drv, srcImg, dstImg, width, height, is16Bit, matrix, sampleInfo)) {
            nvStatsIncrement(drv, NV_STAT_VIDEOPROC_CUDA);
            static bool loggedCudaVideoProc[2] = { false, false };
            const int logIndex = is16Bit ? 1 : 0;
            if (!loggedCudaVideoProc[logIndex]) {
                LOG("Using CUDA %s to RGB VideoProc conversion", formatName);
                loggedCudaVideoProc[logIndex] = true;
            }
            return true;
        }
        nvStatsIncrement(drv, NV_STAT_VIDEOPROC_CUDA_FAILURES);
        static bool loggedCudaFallback[2] = { false, false };
        const int logIndex = is16Bit ? 1 : 0;
        if (!loggedCudaFallback[logIndex]) {
            LOG("CUDA %s to RGB conversion failed, falling back to CPU", formatName);
            loggedCudaFallback[logIndex] = true;
        }
    }
    nvStatsIncrement(drv, NV_STAT_VIDEOPROC_CPU_FALLBACK);

    const size_t bpp = is16Bit ? 2 : 1;
    const size_t ySize = (size_t) width * height * bpp;
    const size_t uvSize = (size_t) width * ((height + 1) / 2) * bpp;
    const size_t argbSize = (size_t) width * height * 4;

    pthread_mutex_lock(&drv->exportMutex);

    if (!ensureCpuVideoProcBuffer(&drv->cpuVideoProcYBuffer, &drv->cpuVideoProcYBufferSize, ySize) ||
        !ensureCpuVideoProcBuffer(&drv->cpuVideoProcUVBuffer, &drv->cpuVideoProcUVBufferSize, uvSize)) {
        goto fail;
    }
    if (dstImg->externalMapping == NULL &&
        !ensureCpuVideoProcBuffer(&drv->cpuVideoProcArgbBuffer, &drv->cpuVideoProcArgbBufferSize, argbSize)) {
        goto fail;
    }

    uint8_t *yPlane = drv->cpuVideoProcYBuffer;
    uint8_t *uvPlane = drv->cpuVideoProcUVBuffer;
    uint8_t *argb = dstImg->externalMapping == NULL ? drv->cpuVideoProcArgbBuffer : NULL;

    if (srcImg->externalMapping != NULL) {
        const uint8_t *srcY = (const uint8_t*) srcImg->externalMapping + srcImg->offsets[0];
        const uint8_t *srcUV = (const uint8_t*) srcImg->externalMapping + srcImg->offsets[1];
        for (uint32_t y = 0; y < height; y++) {
            memcpy(yPlane + (size_t) y * width * bpp, srcY + (size_t) y * srcImg->strides[0], width * bpp);
        }
        for (uint32_t y = 0; y < (height + 1) / 2; y++) {
            memcpy(uvPlane + (size_t) y * width * bpp, srcUV + (size_t) y * srcImg->strides[1], width * bpp);
        }
    } else {
        CUDA_MEMCPY2D yCpy = {
            .srcMemoryType = CU_MEMORYTYPE_ARRAY,
            .srcArray = srcImg->arrays[0],
            .dstMemoryType = CU_MEMORYTYPE_HOST,
            .dstHost = yPlane,
            .dstPitch = width * bpp,
            .WidthInBytes = width * bpp,
            .Height = height
        };
        CUDA_MEMCPY2D uvCpy = {
            .srcMemoryType = CU_MEMORYTYPE_ARRAY,
            .srcArray = srcImg->arrays[1],
            .dstMemoryType = CU_MEMORYTYPE_HOST,
            .dstHost = uvPlane,
            .dstPitch = width * bpp,
            .WidthInBytes = width * bpp,
            .Height = (height + 1) / 2
        };

        if (CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&yCpy)) ||
            CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&uvCpy))) {
            goto fail;
        }
    }

    for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
            int yy, u, v;
            if (is16Bit) {
                const uint16_t *yPlane16 = (const uint16_t*) yPlane;
                const uint16_t *uvPlane16 = (const uint16_t*) uvPlane;
                yy = yPlane16[(size_t) y * width + x] >> sampleInfo.sampleShift;
                const size_t uvIndex = (size_t) (y / 2) * width + (x & ~1u);
                u = uvPlane16[uvIndex] >> sampleInfo.sampleShift;
                v = uvPlane16[uvIndex + 1] >> sampleInfo.sampleShift;
            } else {
                yy = yPlane[(size_t) y * width + x];
                const size_t uvIndex = (size_t) (y / 2) * width + (x & ~1u);
                u = uvPlane[uvIndex];
                v = uvPlane[uvIndex + 1];
            }
            const int c = yy > sampleInfo.yOffset ? yy - sampleInfo.yOffset : 0;
            const int d = u - sampleInfo.uvOffset;
            const int e = v - sampleInfo.uvOffset;
            const uint8_t r = clampU8((sampleInfo.yScale * c + matrix->vToR * e + sampleInfo.rounding) >> sampleInfo.valueShift);
            const uint8_t g = clampU8((sampleInfo.yScale * c - matrix->uToG * d - matrix->vToG * e + sampleInfo.rounding) >> sampleInfo.valueShift);
            const uint8_t b = clampU8((sampleInfo.yScale * c + matrix->uToB * d + sampleInfo.rounding) >> sampleInfo.valueShift);
            if (dstImg->externalMapping != NULL) {
                uint8_t *row = (uint8_t*) dstImg->externalMapping + dstImg->offsets[0] + (size_t) y * dstImg->strides[0];
                writeRgbPixel(row + (size_t) x * 4, (uint32_t) dstImg->fourcc, r, g, b);
            } else {
                const size_t out = ((size_t) y * width + x) * 4;
                argb[out + 0] = b;
                argb[out + 1] = g;
                argb[out + 2] = r;
                argb[out + 3] = 255;
            }
        }
    }

    if (dstImg->externalMapping != NULL) {
        pthread_mutex_unlock(&drv->exportMutex);
        return true;
    }

    CUDA_MEMCPY2D argbCpy = {
        .srcMemoryType = CU_MEMORYTYPE_HOST,
        .srcHost = argb,
        .srcPitch = width * 4,
        .dstMemoryType = CU_MEMORYTYPE_ARRAY,
        .dstArray = dstImg->arrays[0],
        .WidthInBytes = width * 4,
        .Height = height
    };
    bool failed = CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&argbCpy));

    pthread_mutex_unlock(&drv->exportMutex);
    return !failed;

fail:
    pthread_mutex_unlock(&drv->exportMutex);
    return false;
}

static __attribute__((unused)) bool copySurfaceBackingImage(NVDriver *drv, NVSurface *src, NVSurface *dst, const VAProcPipelineParameterBuffer *pipeline) {
    if (src == NULL || dst == NULL || pipeline == NULL) {
        // The destination (render target) was marked resolving in nvBeginPicture;
        // clear it so a later vaSyncSurface doesn't block forever on a blit we
        // never performed.
        setSurfaceResolving(dst, false);
        return false;
    }

    VARectangle srcRegion = { 0, 0, src->width, src->height };
    VARectangle dstRegion = { 0, 0, dst->width, dst->height };
    if (pipeline->surface_region != NULL) {
        srcRegion = *pipeline->surface_region;
    }
    if (pipeline->output_region != NULL) {
        dstRegion = *pipeline->output_region;
    }

    if (srcRegion.x != 0 || srcRegion.y != 0 || dstRegion.x != 0 || dstRegion.y != 0 ||
        srcRegion.width != dstRegion.width || srcRegion.height != dstRegion.height) {
        LOG("Unsupported VideoProc blit: src=%dx%d+%d+%d dst=%dx%d+%d+%d",
            srcRegion.width, srcRegion.height, srcRegion.x, srcRegion.y,
            dstRegion.width, dstRegion.height, dstRegion.x, dstRegion.y);
        setSurfaceResolving(dst, false);
        return false;
    }

    waitSurfaceResolved(drv, src);

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), (setSurfaceResolving(dst, false), false));
    bool realised = drv->backend->realiseSurface(drv, src) && drv->backend->realiseSurface(drv, dst);
    if (!realised) {
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        setSurfaceResolving(dst, false);
        return false;
    }

    BackingImage *srcImg = src->backingImage;
    BackingImage *dstImg = dst->backingImage;
    nvSurfaceCopyColorMetadataFromBackingImage(src, srcImg);
    if (srcImg != NULL && dstImg != NULL && (srcImg->format == NV_FORMAT_NV12 || srcImg->format == NV_FORMAT_P010 || srcImg->format == NV_FORMAT_P012) && dstImg->format == NV_FORMAT_ARGB) {
        const VAProcColorStandardType colorStandard = effectiveSurfaceColorStandard(src, pipeline);
        const bool fullRange = effectiveSurfaceColorRangeFull(src, pipeline);
        const ColorMatrix *matrix = colorMatrixForStandard(colorStandard, srcRegion.width, fullRange);
        const VideoProcSampleInfo sampleInfo = videoProcSampleInfoForFormat(srcImg->format, fullRange);
        char srcFourcc[5];
        char dstFourcc[5];
        LOG_DEBUG("VideoProc color matrix: src=%s dst=%s size=%ux%u surface_color_standard=%s(%d) input_matrix_coefficients=%u input_range=%s(%u) decoded_color_standard=%s(%d) decoded_full_range=%d output_color_standard=%s(%d) effective_color_standard=%s(%d) effective_range=%s matrix=%s coeffs=%d,%d,%d,%d sample_shift=%d y_scale=%d y_offset=%d uv_offset=%d value_shift=%d",
            fourccString(formatsInfo[srcImg->format].vaFormat.fourcc, srcFourcc),
            fourccString(formatsInfo[dstImg->format].vaFormat.fourcc, dstFourcc),
            srcRegion.width, srcRegion.height,
            nvColorStandardName(pipeline->surface_color_standard), pipeline->surface_color_standard,
            pipeline->input_color_properties.matrix_coefficients,
            sourceRangeName(pipeline->input_color_properties.color_range), pipeline->input_color_properties.color_range,
            nvColorStandardName(src->colorStandard), src->colorStandard, src->colorRangeFull,
            nvColorStandardName(pipeline->output_color_standard), pipeline->output_color_standard,
            nvColorStandardName(colorStandard), colorStandard,
            effectiveRangeName(fullRange),
            colorMatrixName(matrix), matrix->vToR, matrix->uToG, matrix->vToG, matrix->uToB,
            sampleInfo.sampleShift, sampleInfo.yScale, sampleInfo.yOffset, sampleInfo.uvOffset, sampleInfo.valueShift);
        bool ret = convertNV12ToARGB(drv, srcImg, dstImg, srcRegion.width, srcRegion.height, matrix, sampleInfo);
        ret = ret && nvSurfaceRecordWrites(drv, dst);
        bool popFailed = CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        if (!ret || popFailed) {
            setSurfaceResolving(dst, false);
            return false;
        }
        goto done;
    }

    if (srcImg == NULL || dstImg == NULL || srcImg->format != dstImg->format) {
        LOG("Unsupported VideoProc formats: %d -> %d",
            srcImg != NULL ? srcImg->format : NV_FORMAT_NONE,
            dstImg != NULL ? dstImg->format : NV_FORMAT_NONE);
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        setSurfaceResolving(dst, false);
        return false;
    }

    const NVFormatInfo *fmtInfo = &formatsInfo[srcImg->format];

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        const NVFormatPlane *p = &fmtInfo->plane[i];
        CUDA_MEMCPY2D cpy = {
            .srcMemoryType = CU_MEMORYTYPE_ARRAY,
            .srcArray = srcImg->arrays[i],
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = dstImg->arrays[i],
            .WidthInBytes = ((uint32_t) srcRegion.width >> p->ss.x) * fmtInfo->bppc * p->channelCount,
            .Height = (uint32_t) srcRegion.height >> p->ss.y
        };

        if (i == fmtInfo->numPlanes - 1) {
            CHECK_CUDA_RESULT(drv->cu->cuMemcpy2D(&cpy));
        } else {
            CHECK_CUDA_RESULT(drv->cu->cuMemcpy2DAsync(&cpy, 0));
        }
    }
    nvSurfaceRecordWrites(drv, dst);
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), (setSurfaceResolving(dst, false), false));

done:
    pthread_mutex_lock(&dst->mutex);
    dst->progressiveFrame = src->progressiveFrame;
    dst->topFieldFirst = src->topFieldFirst;
    dst->secondField = src->secondField;
    dst->decodeFailed = src->decodeFailed;
    nvSurfaceCopyColorMetadata(dst, src);
    pthread_mutex_unlock(&dst->mutex);

    // Clears both the surface and its backing-image resolving flags and wakes
    // any waiter (vaSyncSurface / a later blit that reuses this surface).
    setSurfaceResolving(dst, false);

    return true;
}

static VAStatus nvBeginPicture(
        VADriverContextP ctx,
        VAContextID context,
        VASurfaceID render_target
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    pthread_mutex_lock(&drv->objectCreationMutex);
    NVContext *nvCtx = (NVContext*) getObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);
    NVSurface *surface = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, render_target);

    if (nvCtx == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    if (surface == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    VAContextID previousContext = surface->contextId;

    if (nvCtx->entrypoint == VAEntrypointVideoProc) {
        bool destroying = nvCtx->videoProcDestroying;
        if (destroying || !surfaceAcquireVideoProcRead(surface)) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return destroying ? VA_STATUS_ERROR_INVALID_CONTEXT : VA_STATUS_ERROR_INVALID_SURFACE;
        }
        nvCtx->activeVideoProcCalls++;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        waitSurfaceResolved(drv, surface);
        pthread_mutex_lock(&drv->objectCreationMutex);
        if (nvCtx->videoProcDestroying || surface->destroying) {
            bool destroying = nvCtx->videoProcDestroying;
            pthread_mutex_unlock(&drv->objectCreationMutex);
            surfaceReleaseVideoProcRead(surface);
            endVideoProcCall(drv, nvCtx, false);
            return destroying ? VA_STATUS_ERROR_INVALID_CONTEXT : VA_STATUS_ERROR_INVALID_SURFACE;
        }
        surface->contextId = context;
        setSurfaceResolving(surface, true);
        nvCtx->renderTarget = surface;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        surfaceReleaseVideoProcRead(surface);
        endVideoProcCall(drv, nvCtx, false);
        return VA_STATUS_SUCCESS;
    }

    if (isEncodeEntrypoint(nvCtx->entrypoint)) {
        VAStatus status = nvEncodeBeginPicture(nvCtx, surface, render_target);
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return status;
    }
    if (nvCtx->decodeDestroying || nvCtx->codec == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (nvCtx->codec != NULL && nvCtx->codec->checkPicture != NULL) {
        VAStatus status = nvCtx->codec->checkPicture(nvCtx, NV_PICTURE_BEGIN);
        if (status != VA_STATUS_SUCCESS) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return status;
        }
    }
    nvCtx->activeDecodeCalls++;
    pthread_mutex_unlock(&drv->objectCreationMutex);

    if (previousContext != VA_INVALID_ID && previousContext != context) {
        // The old resolver may still be using the surface even if it has not
        // allocated a backing image yet. Wait before changing its picture index
        // or assigning it to another decoder.
        waitSurfaceResolved(drv, surface);
        //this surface was last used on a different context, we need to free up the backing image (it might not be the correct size)
        if (surface->backingImage != NULL) {
            detachBackingImageFromSurface(drv, surface);
        }
        //...and hand its picture index back to the context that assigned it
        pthread_mutex_lock(&drv->objectCreationMutex);
        releasePictureIdxLocked(drv, surface);
        pthread_mutex_unlock(&drv->objectCreationMutex);
    }

    VAStatus decoderStatus = recreateDecoderForSurface(nvCtx, surface);
    if (decoderStatus != VA_STATUS_SUCCESS) {
        endDecodeCall(drv, nvCtx);
        return decoderStatus;
    }

    pthread_mutex_lock(&drv->objectCreationMutex);
    //if this surface doesn't hold a picture index, give it one
    if (surface->pictureIdx == -1 && !acquirePictureIdxLocked(drv, nvCtx, surface)) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        LOG("All %d picture indices are held by surfaces that are still resolving", nvCtx->surfaceCount);
        endDecodeCall(drv, nvCtx);
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    touchPictureIdx(drv, surface);
    surface->contextId = context;
    pthread_mutex_unlock(&drv->objectCreationMutex);
    if (nvCtx->requestedDisplayWidth != 0 && surface == nvCtx->lastQueuedSurface) {
        //Before a display area change, EndPicture waits on lastQueuedSurface to drain
        //the resolve queue, which is resolved in order. This surface is about to be
        //marked resolving for its new picture, so drain the queue now and stop using
        //it as the marker. Only contexts that request a display area need this, which
        //keeps it off the second field of a field-coded frame.
        waitSurfaceResolved(drv, surface);
        nvCtx->lastQueuedSurface = NULL;
    }
    setSurfaceResolving(surface, true);

    memset(&nvCtx->pPicParams, 0, sizeof(CUVIDPICPARAMS));
    nvCtx->renderTarget = surface;
    nvCtx->displayTarget = surface;
    nvCtx->renderTarget->progressiveFrame = true; //assume we're producing progressive frame unless the codec says otherwise
    nvSurfaceResetColorMetadata(nvCtx->renderTarget);
    nvCtx->pPicParams.CurrPicIdx = nvCtx->renderTarget->pictureIdx;
    if (nvCtx->codec != NULL && nvCtx->codec->beginPicture != NULL) {
        nvCtx->codec->beginPicture(nvCtx, render_target);
    }

    endDecodeCall(drv, nvCtx);
    return VA_STATUS_SUCCESS;
}

static __attribute__((unused)) VAStatus nvStoreVideoProcPipelineParameters(
        NVDriver *drv,
        NVContext *nvCtx,
        VABufferID *buffers,
        int num_buffers
    )
{
    if (num_buffers <= 0) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    for (int i = 0; i < num_buffers; i++) {
        NVBuffer *buf = (NVBuffer*) getObjectPtr(drv, OBJECT_TYPE_BUFFER, buffers[i]);
        if (buf == NULL || buf->ptr == NULL) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        if (buf->bufferType != VAProcPipelineParameterBufferType ||
            buf->size < sizeof(VAProcPipelineParameterBuffer)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        if (nvCtx->vppPipelineSet) {
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        }

        const VAProcPipelineParameterBuffer *pipeline =
            (const VAProcPipelineParameterBuffer *) buf->ptr;
        if (pipeline->num_filters != 0 ||
            pipeline->num_forward_references != 0 ||
            pipeline->num_backward_references != 0 ||
            pipeline->num_additional_outputs != 0 ||
            pipeline->rotation_state != VA_ROTATION_NONE ||
            pipeline->mirror_state != VA_MIRROR_NONE ||
            pipeline->blend_state != NULL ||
            pipeline->processing_mode != VAProcDefaultMode ||
            pipeline->output_hdr_metadata != NULL) {
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        }

        memcpy(&nvCtx->vppPipeline, pipeline, sizeof(VAProcPipelineParameterBuffer));
        nvCtx->vppSurfaceRegionSet = false;
        nvCtx->vppOutputRegionSet = false;
        if (pipeline->surface_region != NULL) {
            nvCtx->vppSurfaceRegion = *pipeline->surface_region;
            nvCtx->vppPipeline.surface_region = &nvCtx->vppSurfaceRegion;
            nvCtx->vppSurfaceRegionSet = true;
        } else {
            nvCtx->vppPipeline.surface_region = NULL;
        }
        if (pipeline->output_region != NULL) {
            nvCtx->vppOutputRegion = *pipeline->output_region;
            nvCtx->vppPipeline.output_region = &nvCtx->vppOutputRegion;
            nvCtx->vppOutputRegionSet = true;
        } else {
            nvCtx->vppPipeline.output_region = NULL;
        }

        LOG(
            "stored vpp pipeline: src_surface=%u src_rect=%s[%d,%d %ux%u] dst_rect=%s[%d,%d %ux%u] flags=0x%x filter_flags=0x%x",
            nvCtx->vppPipeline.surface,
            nvCtx->vppSurfaceRegionSet ? "" : "null",
            nvCtx->vppSurfaceRegionSet ? nvCtx->vppSurfaceRegion.x : 0,
            nvCtx->vppSurfaceRegionSet ? nvCtx->vppSurfaceRegion.y : 0,
            nvCtx->vppSurfaceRegionSet ? nvCtx->vppSurfaceRegion.width : 0,
            nvCtx->vppSurfaceRegionSet ? nvCtx->vppSurfaceRegion.height : 0,
            nvCtx->vppOutputRegionSet ? "" : "null",
            nvCtx->vppOutputRegionSet ? nvCtx->vppOutputRegion.x : 0,
            nvCtx->vppOutputRegionSet ? nvCtx->vppOutputRegion.y : 0,
            nvCtx->vppOutputRegionSet ? nvCtx->vppOutputRegion.width : 0,
            nvCtx->vppOutputRegionSet ? nvCtx->vppOutputRegion.height : 0,
            nvCtx->vppPipeline.pipeline_flags,
            nvCtx->vppPipeline.filter_flags
        );
        nvCtx->vppPipelineSet = true;
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvRenderPicture(
        VADriverContextP ctx,
        VAContextID context,
        VABufferID *buffers,
        int num_buffers
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    pthread_mutex_lock(&drv->objectCreationMutex);
    NVContext *nvCtx = (NVContext*) getObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);

    if (nvCtx == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    if (nvCtx->entrypoint == VAEntrypointVideoProc) {
        if (nvCtx->videoProcDestroying) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return VA_STATUS_ERROR_INVALID_CONTEXT;
        }
        NVSurface *renderTarget = nvCtx->renderTarget;
        if (!surfaceAcquireVideoProcRead(renderTarget)) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        nvCtx->activeVideoProcCalls++;
        nvCtx->activeVideoProcRenders++;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        VAStatus status = VA_STATUS_SUCCESS;
        bool processed = false;
        for (int i = 0; i < num_buffers; i++) {
            NVBuffer *buf = (NVBuffer*) getObjectPtr(drv, OBJECT_TYPE_BUFFER, buffers[i]);
            if (buf == NULL || buf->ptr == NULL || buf->bufferType != VAProcPipelineParameterBufferType) {
                LOG("Invalid VideoProc buffer detected, skipping: %d", buffers[i]);
                continue;
            }

            nvStatsIncrement(drv, NV_STAT_VIDEOPROC_REQUESTS);
            processed = true;
            VAProcPipelineParameterBuffer *pipeline = (VAProcPipelineParameterBuffer*) buf->ptr;
            pthread_mutex_lock(&drv->objectCreationMutex);
            NVSurface *src = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, pipeline->surface);
            if (!surfaceAcquireVideoProcRead(src)) {
                src = NULL;
            }
            pthread_mutex_unlock(&drv->objectCreationMutex);
            // copySurfaceBackingImage always clears the render target's resolving
            // flag, on both success and every failure path.
            const bool copied = copySurfaceBackingImage(drv, src, renderTarget, pipeline);
            surfaceReleaseVideoProcRead(src);
            if (!copied) {
                status = VA_STATUS_ERROR_OPERATION_FAILED;
                break;
            }
        }

        // If no pipeline buffer touched the render target, it was still marked
        // resolving in nvBeginPicture; clear it so vaSyncSurface can't hang.
        if (!processed) {
            setSurfaceResolving(renderTarget, false);
        }

        surfaceReleaseVideoProcRead(renderTarget);
        endVideoProcCall(drv, nvCtx, true);
        return status;
    }

    if (isEncodeEntrypoint(nvCtx->entrypoint)) {
        VAStatus status = nvEncodeRenderPicture(nvCtx, buffers, num_buffers);
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return status;
    }
    if (nvCtx->decodeDestroying || nvCtx->codec == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (nvCtx->codec != NULL && nvCtx->codec->checkPicture != NULL) {
        VAStatus status = nvCtx->codec->checkPicture(nvCtx, NV_PICTURE_RENDER);
        if (status != VA_STATUS_SUCCESS) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return status;
        }
    }
    nvCtx->activeDecodeCalls++;
    pthread_mutex_unlock(&drv->objectCreationMutex);

    CUVIDPICPARAMS *picParams = &nvCtx->pPicParams;

    if (nvCtx->codec != NULL && nvCtx->codec->renderPicture != NULL) {
        VAStatus status = nvCtx->codec->renderPicture(nvCtx, buffers, num_buffers);
        endDecodeCall(drv, nvCtx);
        return status;
    }
    for (int i = 0; i < num_buffers; i++) {
        NVBuffer *buf = (NVBuffer*) getObjectPtr(drv, OBJECT_TYPE_BUFFER, buffers[i]);
        if (buf == NULL || buf->ptr == NULL || (unsigned int) buf->bufferType >= VABufferTypeMax) {
            LOG("Invalid buffer detected, skipping: %d", buffers[i]);
            continue;
        }
        HandlerFunc func = nvCtx->codec->handlers[buf->bufferType];
        if (func != NULL) {
            func(nvCtx, buf, picParams);
        } else {
            LOG("Unhandled buffer type: %d", buf->bufferType);
        }
    }

    endDecodeCall(drv, nvCtx);
    return VA_STATUS_SUCCESS;
}

static void scalePlaneNearest(
        const uint8_t *src,
        uint32_t srcWidthPixels,
        uint32_t srcHeightPixels,
        size_t srcStrideBytes,
        uint8_t *dst,
        uint32_t dstWidthPixels,
        uint32_t dstHeightPixels,
        size_t dstStrideBytes,
        uint32_t bytesPerPixel
    )
{
    for (uint32_t y = 0; y < dstHeightPixels; y++) {
        const uint32_t srcY = (uint32_t) (((uint64_t) y * srcHeightPixels) / dstHeightPixels);
        const uint8_t *srcRow = src + ((size_t) srcY * srcStrideBytes);
        uint8_t *dstRow = dst + ((size_t) y * dstStrideBytes);
        for (uint32_t x = 0; x < dstWidthPixels; x++) {
            const uint32_t srcX = (uint32_t) (((uint64_t) x * srcWidthPixels) / dstWidthPixels);
            memcpy(
                dstRow + ((size_t) x * bytesPerPixel),
                srcRow + ((size_t) srcX * bytesPerPixel),
                bytesPerPixel
            );
        }
    }
}

static uint8_t clampToU8(int value) {
    if (value < 0) {
        return 0;
    }
    if (value > 255) {
        return 255;
    }
    return (uint8_t) value;
}

static VAStatus nvConvertNv12ToArgbRegion(
        const NVSurface *sourceSurface,
        NVSurface *targetSurface,
        uint32_t srcX,
        uint32_t srcY,
        uint32_t srcWidth,
        uint32_t srcHeight,
        uint32_t dstX,
        uint32_t dstY,
        uint32_t dstWidth,
        uint32_t dstHeight
    )
{
    if ((srcX & 1u) != 0 ||
        (srcY & 1u) != 0 ||
        (srcWidth & 1u) != 0 ||
        (srcHeight & 1u) != 0) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    if (sourceSurface->backingImage == NULL ||
        targetSurface->backingImage == NULL ||
        sourceSurface->backingImage->arrays[0] == NULL ||
        sourceSurface->backingImage->arrays[1] == NULL ||
        targetSurface->backingImage->arrays[0] == NULL) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    const size_t srcYRowBytes = srcWidth;
    const size_t srcYBytes = srcYRowBytes * srcHeight;
    const size_t srcUVRowBytes = srcWidth;
    const uint32_t srcUVHeight = srcHeight >> 1;
    const size_t srcUVBytes = srcUVRowBytes * srcUVHeight;
    const size_t dstRowBytes = (size_t) dstWidth * 4u;
    const size_t dstBytes = dstRowBytes * dstHeight;

    if ((srcHeight > 0 && srcYBytes / srcHeight != srcYRowBytes) ||
        (srcUVHeight > 0 && srcUVBytes / srcUVHeight != srcUVRowBytes) ||
        (dstHeight > 0 && dstBytes / dstHeight != dstRowBytes)) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    uint8_t *srcYHost = (uint8_t *) malloc(srcYBytes);
    uint8_t *srcUVHost = (uint8_t *) malloc(srcUVBytes);
    uint32_t *dstArgbHost = (uint32_t *) malloc(dstBytes);
    if (srcYHost == NULL || srcUVHost == NULL || dstArgbHost == NULL) {
        free(srcYHost);
        free(srcUVHost);
        free(dstArgbHost);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    CUDA_MEMCPY2D copyY = {
        .srcXInBytes = srcX,
        .srcY = srcY,
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = sourceSurface->backingImage->arrays[0],
        .dstXInBytes = 0,
        .dstY = 0,
        .dstMemoryType = CU_MEMORYTYPE_HOST,
        .dstHost = srcYHost,
        .dstPitch = srcYRowBytes,
        .WidthInBytes = srcYRowBytes,
        .Height = srcHeight
    };
    if (CHECK_CUDA_RESULT(cu->cuMemcpy2D(&copyY))) {
        free(srcYHost);
        free(srcUVHost);
        free(dstArgbHost);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    CUDA_MEMCPY2D copyUV = {
        .srcXInBytes = srcX,
        .srcY = srcY >> 1,
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = sourceSurface->backingImage->arrays[1],
        .dstXInBytes = 0,
        .dstY = 0,
        .dstMemoryType = CU_MEMORYTYPE_HOST,
        .dstHost = srcUVHost,
        .dstPitch = srcUVRowBytes,
        .WidthInBytes = srcUVRowBytes,
        .Height = srcUVHeight
    };
    if (CHECK_CUDA_RESULT(cu->cuMemcpy2D(&copyUV))) {
        free(srcYHost);
        free(srcUVHost);
        free(dstArgbHost);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    for (uint32_t y = 0; y < dstHeight; y++) {
        const uint32_t srcSampleY = (uint32_t) (((uint64_t) y * srcHeight) / dstHeight);
        const uint8_t *srcYRow = srcYHost + ((size_t) srcSampleY * srcYRowBytes);
        const uint8_t *srcUVRow = srcUVHost + ((size_t) (srcSampleY >> 1) * srcUVRowBytes);
        uint32_t *dstRow = dstArgbHost + ((size_t) y * dstWidth);

        for (uint32_t x = 0; x < dstWidth; x++) {
            const uint32_t srcSampleX = (uint32_t) (((uint64_t) x * srcWidth) / dstWidth);
            const uint8_t ySample = srcYRow[srcSampleX];
            const uint32_t uvIndex = srcSampleX & ~1u;
            const uint8_t uSample = srcUVRow[uvIndex];
            const uint8_t vSample = srcUVRow[uvIndex + 1];

            const int c = ySample > 16 ? (int) ySample - 16 : 0;
            const int d = (int) uSample - 128;
            const int e = (int) vSample - 128;
            const uint8_t r = clampToU8((298 * c + 409 * e + 128) >> 8);
            const uint8_t g = clampToU8((298 * c - 100 * d - 208 * e + 128) >> 8);
            const uint8_t b = clampToU8((298 * c + 516 * d + 128) >> 8);

            dstRow[x] = 0xFF000000u | ((uint32_t) r << 16) | ((uint32_t) g << 8) | (uint32_t) b;
        }
    }

    CUDA_MEMCPY2D upload = {
        .srcXInBytes = 0,
        .srcY = 0,
        .srcMemoryType = CU_MEMORYTYPE_HOST,
        .srcHost = dstArgbHost,
        .srcPitch = dstRowBytes,
        .dstXInBytes = dstX * 4u,
        .dstY = dstY,
        .dstMemoryType = CU_MEMORYTYPE_ARRAY,
        .dstArray = targetSurface->backingImage->arrays[0],
        .WidthInBytes = dstRowBytes,
        .Height = dstHeight
    };
    if (CHECK_CUDA_RESULT(cu->cuMemcpy2D(&upload))) {
        free(srcYHost);
        free(srcUVHost);
        free(dstArgbHost);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    free(srcYHost);
    free(srcUVHost);
    free(dstArgbHost);
    return VA_STATUS_SUCCESS;
}

static VAStatus nvCopyVideoProcSurfaceRegion(
        NVDriver *drv,
        const NVSurface *sourceSurface,
        NVSurface *targetSurface,
        const VARectangle *sourceRegion,
        const VARectangle *targetRegion
    )
{
    if (sourceSurface == NULL || targetSurface == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    uint32_t srcX = 0;
    uint32_t srcY = 0;
    uint32_t srcWidth = sourceSurface->width;
    uint32_t srcHeight = sourceSurface->height;
    uint32_t dstX = 0;
    uint32_t dstY = 0;
    uint32_t dstWidth = targetSurface->width;
    uint32_t dstHeight = targetSurface->height;

    if (sourceRegion != NULL) {
        srcX = (uint32_t) sourceRegion->x;
        srcY = (uint32_t) sourceRegion->y;
        srcWidth = sourceRegion->width;
        srcHeight = sourceRegion->height;
    }
    if (targetRegion != NULL) {
        dstX = (uint32_t) targetRegion->x;
        dstY = (uint32_t) targetRegion->y;
        dstWidth = targetRegion->width;
        dstHeight = targetRegion->height;
    }

    if (srcWidth == 0 || srcHeight == 0 || dstWidth == 0 || dstHeight == 0) {
        return VA_STATUS_SUCCESS;
    }
    if (((uint64_t) srcX + srcWidth) > sourceSurface->width ||
        ((uint64_t) srcY + srcHeight) > sourceSurface->height ||
        ((uint64_t) dstX + dstWidth) > targetSurface->width ||
        ((uint64_t) dstY + dstHeight) > targetSurface->height) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    const NVFormat sourceFormat = nvFormatFromSurface(sourceSurface);
    const NVFormat targetFormat = nvFormatFromSurface(targetSurface);
    if (sourceFormat == NV_FORMAT_NV12 && targetFormat == NV_FORMAT_ARGB) {
        LOG(
            "vpp copy format convert NV12->ARGB src=[%u,%u %ux%u] dst=[%u,%u %ux%u]",
            srcX,
            srcY,
            srcWidth,
            srcHeight,
            dstX,
            dstY,
            dstWidth,
            dstHeight
        );
        return nvConvertNv12ToArgbRegion(
            sourceSurface,
            targetSurface,
            srcX,
            srcY,
            srcWidth,
            srcHeight,
            dstX,
            dstY,
            dstWidth,
            dstHeight
        );
    }
    if (sourceFormat == NV_FORMAT_NONE ||
        targetFormat == NV_FORMAT_NONE ||
        sourceFormat != targetFormat) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    const bool scalingRequired = srcWidth != dstWidth || srcHeight != dstHeight;
    const NVFormatInfo *fmtInfo = &formatsInfo[sourceFormat];
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        if (sourceSurface->backingImage->arrays[i] == NULL ||
            targetSurface->backingImage->arrays[i] == NULL) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }

        const NVFormatPlane *plane = &fmtInfo->plane[i];
        const uint32_t xAlign = 1u << plane->ss.x;
        const uint32_t yAlign = 1u << plane->ss.y;
        if ((srcX % xAlign) != 0 ||
            (srcY % yAlign) != 0 ||
            (dstX % xAlign) != 0 ||
            (dstY % yAlign) != 0 ||
            (srcWidth % xAlign) != 0 ||
            (srcHeight % yAlign) != 0 ||
            (dstWidth % xAlign) != 0 ||
            (dstHeight % yAlign) != 0) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }

        const uint32_t bytesPerPixel = fmtInfo->bppc * plane->channelCount;
        const uint32_t srcPlaneWidthPixels = sourceSurface->width >> plane->ss.x;
        const uint32_t srcPlaneHeightPixels = sourceSurface->height >> plane->ss.y;
        const uint32_t dstPlaneWidthPixels = targetSurface->width >> plane->ss.x;
        const uint32_t dstPlaneHeightPixels = targetSurface->height >> plane->ss.y;
        const uint32_t srcRegionWidthPixels = srcWidth >> plane->ss.x;
        const uint32_t srcRegionHeightPixels = srcHeight >> plane->ss.y;
        const uint32_t dstRegionWidthPixels = dstWidth >> plane->ss.x;
        const uint32_t dstRegionHeightPixels = dstHeight >> plane->ss.y;

        const uint32_t srcPlaneXBytes = (srcX >> plane->ss.x) * bytesPerPixel;
        const uint32_t srcPlaneY = srcY >> plane->ss.y;
        const uint32_t dstPlaneXBytes = (dstX >> plane->ss.x) * bytesPerPixel;
        const uint32_t dstPlaneY = dstY >> plane->ss.y;
        const size_t srcRowBytes = (size_t) srcRegionWidthPixels * bytesPerPixel;
        const size_t dstRowBytes = (size_t) dstRegionWidthPixels * bytesPerPixel;

        if (srcPlaneXBytes + srcRowBytes > ((size_t) srcPlaneWidthPixels * bytesPerPixel) ||
            srcPlaneY + srcRegionHeightPixels > srcPlaneHeightPixels ||
            dstPlaneXBytes + dstRowBytes > ((size_t) dstPlaneWidthPixels * bytesPerPixel) ||
            dstPlaneY + dstRegionHeightPixels > dstPlaneHeightPixels) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }

        if (!scalingRequired) {
            CUDA_MEMCPY2D copy = {
                .srcXInBytes = srcPlaneXBytes,
                .srcY = srcPlaneY,
                .srcMemoryType = CU_MEMORYTYPE_ARRAY,
                .srcArray = sourceSurface->backingImage->arrays[i],
                .dstXInBytes = dstPlaneXBytes,
                .dstY = dstPlaneY,
                .dstMemoryType = CU_MEMORYTYPE_ARRAY,
                .dstArray = targetSurface->backingImage->arrays[i],
                .WidthInBytes = srcRowBytes,
                .Height = srcRegionHeightPixels
            };
            if (CHECK_CUDA_RESULT(cu->cuMemcpy2D(&copy))) {
                return VA_STATUS_ERROR_OPERATION_FAILED;
            }
            continue;
        }

        const size_t srcBufferSize = srcRowBytes * srcRegionHeightPixels;
        const size_t dstBufferSize = dstRowBytes * dstRegionHeightPixels;
        if ((srcRegionHeightPixels > 0 && srcBufferSize / srcRegionHeightPixels != srcRowBytes) ||
            (dstRegionHeightPixels > 0 && dstBufferSize / dstRegionHeightPixels != dstRowBytes)) {
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }

        uint8_t *srcHost = (uint8_t *) malloc(srcBufferSize);
        uint8_t *dstHost = (uint8_t *) malloc(dstBufferSize);
        if (srcHost == NULL || dstHost == NULL) {
            free(srcHost);
            free(dstHost);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }

        CUDA_MEMCPY2D download = {
            .srcXInBytes = srcPlaneXBytes,
            .srcY = srcPlaneY,
            .srcMemoryType = CU_MEMORYTYPE_ARRAY,
            .srcArray = sourceSurface->backingImage->arrays[i],
            .dstXInBytes = 0,
            .dstY = 0,
            .dstMemoryType = CU_MEMORYTYPE_HOST,
            .dstHost = srcHost,
            .dstPitch = srcRowBytes,
            .WidthInBytes = srcRowBytes,
            .Height = srcRegionHeightPixels
        };
        if (CHECK_CUDA_RESULT(cu->cuMemcpy2D(&download))) {
            free(srcHost);
            free(dstHost);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }

        scalePlaneNearest(
            srcHost,
            srcRegionWidthPixels,
            srcRegionHeightPixels,
            srcRowBytes,
            dstHost,
            dstRegionWidthPixels,
            dstRegionHeightPixels,
            dstRowBytes,
            bytesPerPixel
        );

        CUDA_MEMCPY2D upload = {
            .srcXInBytes = 0,
            .srcY = 0,
            .srcMemoryType = CU_MEMORYTYPE_HOST,
            .srcHost = dstHost,
            .srcPitch = dstRowBytes,
            .dstXInBytes = dstPlaneXBytes,
            .dstY = dstPlaneY,
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = targetSurface->backingImage->arrays[i],
            .WidthInBytes = dstRowBytes,
            .Height = dstRegionHeightPixels
        };
        if (CHECK_CUDA_RESULT(cu->cuMemcpy2D(&upload))) {
            free(srcHost);
            free(dstHost);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }

        free(srcHost);
        free(dstHost);
    }

    return VA_STATUS_SUCCESS;
}

static __attribute__((unused)) VAStatus nvVideoProcEndPicture(VADriverContextP ctx, NVContext *nvCtx) {
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVSurface *targetSurface = nvCtx->renderTarget;
    if (targetSurface == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (!nvCtx->vppPipelineSet) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    VAProcPipelineParameterBuffer *pipeline = &nvCtx->vppPipeline;
    if (pipeline->surface == VA_INVALID_ID) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (pipeline->num_filters != 0 ||
        pipeline->num_forward_references != 0 ||
        pipeline->num_backward_references != 0 ||
        pipeline->num_additional_outputs != 0 ||
        pipeline->rotation_state != VA_ROTATION_NONE ||
        pipeline->mirror_state != VA_MIRROR_NONE ||
        pipeline->blend_state != NULL ||
        pipeline->processing_mode != VAProcDefaultMode ||
        pipeline->output_hdr_metadata != NULL) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    NVSurface *sourceSurface = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, pipeline->surface);
    if (sourceSurface == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    LOG(
        "vpp end picture: src_surface=%u dst_surface=%p src_size=%ux%u dst_size=%ux%u src_rect=%s[%d,%d %ux%u] dst_rect=%s[%d,%d %ux%u]",
        pipeline->surface,
        (void *) targetSurface,
        sourceSurface->width,
        sourceSurface->height,
        targetSurface->width,
        targetSurface->height,
        pipeline->surface_region != NULL ? "" : "null",
        pipeline->surface_region != NULL ? pipeline->surface_region->x : 0,
        pipeline->surface_region != NULL ? pipeline->surface_region->y : 0,
        pipeline->surface_region != NULL ? pipeline->surface_region->width : 0,
        pipeline->surface_region != NULL ? pipeline->surface_region->height : 0,
        pipeline->output_region != NULL ? "" : "null",
        pipeline->output_region != NULL ? pipeline->output_region->x : 0,
        pipeline->output_region != NULL ? pipeline->output_region->y : 0,
        pipeline->output_region != NULL ? pipeline->output_region->width : 0,
        pipeline->output_region != NULL ? pipeline->output_region->height : 0
    );

    VAStatus syncStatus = nvSyncSurface(ctx, pipeline->surface);
    if (syncStatus != VA_STATUS_SUCCESS) {
        return syncStatus;
    }

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    VAStatus status = VA_STATUS_SUCCESS;
    if (!drv->backend->realiseSurface(drv, sourceSurface) ||
        !drv->backend->realiseSurface(drv, targetSurface)) {
        status = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }

    status = nvCopyVideoProcSurfaceRegion(
        drv,
        sourceSurface,
        targetSurface,
        pipeline->surface_region,
        pipeline->output_region
    );
    if (status == VA_STATUS_SUCCESS) {
        targetSurface->contextId = nvCtx->contextId;
        targetSurface->decodeFailed = false;
    }
    nvCtx->vppPipelineSet = false;

out:
    if (CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL))) {
        status = VA_STATUS_ERROR_OPERATION_FAILED;
    }
    LOG("vpp end picture status=%d", status);
    return status;
}

/* Whether the decoder's display area differs from the size of the frame that
 * is about to be decoded. Only AV1 requests a size; other codecs leave it 0. */
static bool nvDisplayAreaNeedsUpdate(const NVContext *nvCtx) {
    if (nvCtx->requestedDisplayWidth == 0 || nvCtx->requestedDisplayHeight == 0) {
        return false;
    }
    const uint32_t appliedWidth = nvCtx->appliedDisplayWidth != 0 ? nvCtx->appliedDisplayWidth : nvCtx->width;
    const uint32_t appliedHeight = nvCtx->appliedDisplayHeight != 0 ? nvCtx->appliedDisplayHeight : nvCtx->height;
    return nvCtx->requestedDisplayWidth != appliedWidth || nvCtx->requestedDisplayHeight != appliedHeight;
}

/* Point the decoder's display area at the size of the frame being decoded.
 *
 * An AV1 frame can be coded smaller than the sequence maximum that the context
 * and its surfaces were created with (frame_size_override_flag). NVDEC does not
 * crop such a frame, it stretches it to fill the display area. So crop the
 * display area to the real frame size and place it unscaled in the top-left
 * corner of the unchanged, surface-sized target; the backend copy then keeps
 * working with the layout it already expects.
 *
 * Must be called with the CUDA context pushed. NVDEC refuses this before the
 * decoder has decoded a picture, which is why nvEndPicture applies the first
 * change right after the first decode. The applied size is only recorded on
 * success, so a refused change is simply tried again on the next picture. */
static void nvApplyRequestedDisplayArea(NVContext *nvCtx) {
    uint32_t width = nvCtx->requestedDisplayWidth;
    uint32_t height = nvCtx->requestedDisplayHeight;

    //match the chroma alignment nvCreateContext applies to the display area
    if (nvCtx->decoderChromaFormat == cudaVideoChromaFormat_420 ||
        nvCtx->decoderChromaFormat == cudaVideoChromaFormat_422) {
        width = (width + 1) & ~1u;
    }
    if (nvCtx->decoderChromaFormat == cudaVideoChromaFormat_420) {
        height = (height + 1) & ~1u;
    }

    CUVIDRECONFIGUREDECODERINFO info = {
        .ulWidth = nvCtx->width,
        .ulHeight = nvCtx->height,
        .ulTargetWidth = nvCtx->width,
        .ulTargetHeight = nvCtx->height,
        .ulNumDecodeSurfaces = nvCtx->surfaceCount,
        .display_area = { .left = 0, .top = 0, .right = (short) width, .bottom = (short) height },
        .target_rect = { .left = 0, .top = 0, .right = (short) width, .bottom = (short) height },
    };
    if (CHECK_CUDA_RESULT(cv->cuvidReconfigureDecoder(nvCtx->decoder, &info))) {
        LOG("Unable to set decoder display area to %ux%u", width, height);
        return;
    }

    LOG_DEBUG("Decoder display area set to %ux%u (surfaces %ux%u)", width, height, nvCtx->width, nvCtx->height);
    nvCtx->appliedDisplayWidth = nvCtx->requestedDisplayWidth;
    nvCtx->appliedDisplayHeight = nvCtx->requestedDisplayHeight;
}

static VAStatus nvEndPicture(
        VADriverContextP ctx,
        VAContextID context
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    pthread_mutex_lock(&drv->objectCreationMutex);
    NVContext *nvCtx = (NVContext*) getObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);

    if (nvCtx == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }

    if (nvCtx->entrypoint == VAEntrypointVideoProc) {
        bool destroying = nvCtx->videoProcDestroying;
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return destroying ? VA_STATUS_ERROR_INVALID_CONTEXT : VA_STATUS_SUCCESS;
    }

    if (isEncodeEntrypoint(nvCtx->entrypoint)) {
        VAStatus status = nvEncodeEndPicture(ctx, nvCtx);
        pthread_mutex_unlock(&drv->objectCreationMutex);
        LOG("encode completed with status=%d", status);
        return status;
    }

    if (nvCtx == NULL || nvCtx->decodeDestroying || nvCtx->decoder == NULL || nvCtx->codec == NULL) {
        pthread_mutex_unlock(&drv->objectCreationMutex);
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (nvCtx->codec != NULL && nvCtx->codec->checkPicture != NULL) {
        VAStatus status = nvCtx->codec->checkPicture(nvCtx, NV_PICTURE_END);
        if (status != VA_STATUS_SUCCESS) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            return status;
        }
    }
    nvCtx->activeDecodeCalls++;
    pthread_mutex_unlock(&drv->objectCreationMutex);

    CUVIDPICPARAMS *picParams = &nvCtx->pPicParams;
    const unsigned long long decodeSubmitStartUs = nv_getmonotonic_us();

    LOG(
        "[DECODE] EndPicture submit ctx=%u currPicIdx=%d bitstream_size=%llu slice_offsets_size=%llu",
        context,
        picParams->CurrPicIdx,
        (unsigned long long)nvCtx->bitstreamBuffer.size,
        (unsigned long long)nvCtx->sliceOffsets.size
    );

    if (nvCtx->codec != NULL && nvCtx->codec->prepareDecode != NULL) {
        VAStatus status = nvCtx->codec->prepareDecode(nvCtx);
        if (status != VA_STATUS_SUCCESS) {
            endDecodeCall(drv, nvCtx);
            return status;
        }
    }

    picParams->pBitstreamData = nvCtx->bitstreamBuffer.buf;
    picParams->pSliceDataOffsets = nvCtx->sliceOffsets.buf;
    nvCtx->bitstreamBuffer.size = 0;
    nvCtx->sliceOffsets.size = 0;

    if (CHECK_CUDA_RESULT(cu->cuCtxPushCurrent(drv->cudaContext))) {
        if (nvCtx->codec != NULL && nvCtx->codec->abortPicture != NULL) nvCtx->codec->abortPicture(nvCtx);
        endDecodeCall(drv, nvCtx);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (nvCtx->decoderHasDecoded && nvDisplayAreaNeedsUpdate(nvCtx)) {
        //frames already queued were decoded for the old size and are cropped
        //when they are mapped, so let them finish before changing the display area
        waitSurfaceResolved(drv, nvCtx->lastQueuedSurface);
        nvApplyRequestedDisplayArea(nvCtx);
    }
    CUresult result = cv->cuvidDecodePicture(nvCtx->decoder, picParams);
    if (result == CUDA_SUCCESS) {
        if (!nvCtx->decoderHasDecoded && nvDisplayAreaNeedsUpdate(nvCtx)) {
            //the first reconfigure is only accepted once something has been decoded,
            //and has to land before this picture reaches the resolve thread
            nvApplyRequestedDisplayArea(nvCtx);
        }
        nvCtx->decoderHasDecoded = true;
    }
    if (CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL))) {
        if (nvCtx->codec != NULL && nvCtx->codec->abortPicture != NULL) nvCtx->codec->abortPicture(nvCtx);
        endDecodeCall(drv, nvCtx);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    nvStatsIncrement(drv, NV_STAT_DECODE_PICTURES);

    VAStatus status = VA_STATUS_SUCCESS;

    if (result != CUDA_SUCCESS) {
        LOG("cuvidDecodePicture failed: %d", result);
        LOG(
            "[DECODE] cuvidDecodePicture failed currPicIdx=%d cuerr=%d elapsed_us=%llu",
            picParams->CurrPicIdx,
            result,
            nv_getmonotonic_us() - decodeSubmitStartUs
        );
        status = VA_STATUS_ERROR_DECODING_ERROR;
    } else {
        LOG(
            "[DECODE] cuvidDecodePicture success currPicIdx=%d elapsed_us=%llu",
            picParams->CurrPicIdx,
            nv_getmonotonic_us() - decodeSubmitStartUs
        );
    }
    //LOG("Decoded frame successfully to idx: %d (%p)", picParams->CurrPicIdx, nvCtx->renderTarget);

    // Codecs can defer publication until a complete output picture is available.
    NVSurface *surface = nvCtx->displayTarget != NULL ? nvCtx->displayTarget : nvCtx->renderTarget;
    surface->topFieldFirst = !picParams->bottom_field_flag;
    if (nvCtx->codec != NULL && nvCtx->codec->finishDecode != NULL && !nvCtx->codec->finishDecode(nvCtx, status)) {
        endDecodeCall(drv, nvCtx);
        return status;
    }
    if (surface != nvCtx->renderTarget) {
        setSurfaceResolving(surface, true);
        setSurfaceResolving(nvCtx->renderTarget, false);
    }

    // Keep the context ID update synchronized with context teardown and the
    // next BeginPicture's read of the prior owner.
    pthread_mutex_lock(&drv->objectCreationMutex);
    surface->contextId = context;
    pthread_mutex_unlock(&drv->objectCreationMutex);
    surface->secondField = picParams->second_field;
    surface->decodeFailed = status != VA_STATUS_SUCCESS;

    // read == write means empty. Grow the ring before the producer catches the
    // reader so queued surfaces cannot be overwritten or silently lost.
    pthread_mutex_lock(&nvCtx->resolveMutex);
    const size_t queueWriteIdxBefore = nvCtx->surfaceQueueWriteIdx;
    const size_t queueReadIdxSnapshot = nvCtx->surfaceQueueReadIdx;
    if (nvCtx->resolveThreadFailed || nvCtx->exiting) {
        pthread_mutex_unlock(&nvCtx->resolveMutex);
        setSurfaceResolving(surface, false);
        endDecodeCall(drv, nvCtx);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (nvCtx->surfaceQueueCapacity == 0 ||
        (nvCtx->surfaceQueueWriteIdx + 1) % nvCtx->surfaceQueueCapacity == nvCtx->surfaceQueueReadIdx) {
        size_t oldCapacity = nvCtx->surfaceQueueCapacity;
        size_t newCapacity = oldCapacity == 0 ? SURFACE_QUEUE_SIZE : oldCapacity * 2;
        if (newCapacity < oldCapacity || newCapacity > SIZE_MAX / sizeof(*nvCtx->surfaceQueue)) {
            pthread_mutex_unlock(&nvCtx->resolveMutex);
            setSurfaceResolving(surface, false);
            endDecodeCall(drv, nvCtx);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        NVSurface **expanded = calloc(newCapacity, sizeof(*expanded));
        if (expanded == NULL) {
            pthread_mutex_unlock(&nvCtx->resolveMutex);
            setSurfaceResolving(surface, false);
            endDecodeCall(drv, nvCtx);
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        size_t queued = oldCapacity == 0 ? 0 : oldCapacity - 1;
        for (size_t i = 0; i < queued; i++) {
            expanded[i] = nvCtx->surfaceQueue[(nvCtx->surfaceQueueReadIdx + i) % oldCapacity];
        }
        free(nvCtx->surfaceQueue);
        nvCtx->surfaceQueue = expanded;
        nvCtx->surfaceQueueCapacity = newCapacity;
        nvCtx->surfaceQueueReadIdx = 0;
        nvCtx->surfaceQueueWriteIdx = queued;
    }
    nvCtx->surfaceQueue[nvCtx->surfaceQueueWriteIdx] = surface;
    nvCtx->surfaceQueueWriteIdx = (nvCtx->surfaceQueueWriteIdx + 1) % nvCtx->surfaceQueueCapacity;
    nvCtx->lastQueuedSurface = surface;
    const size_t queueWriteIdxAfter = nvCtx->surfaceQueueWriteIdx;
    pthread_mutex_unlock(&nvCtx->resolveMutex);
    LOG(
        "[DECODE] queue push pictureIdx=%d decode_failed=%d read_idx=%zu write_idx_before=%zu write_idx_after=%zu",
        surface != NULL ? surface->pictureIdx : -1,
        surface != NULL ? surface->decodeFailed : 1,
        queueReadIdxSnapshot,
        queueWriteIdxBefore,
        queueWriteIdxAfter
    );

    //Wake up the resolve thread
    pthread_cond_signal(&nvCtx->resolveCondition);
    LOG(
        "[DECODE] signaled resolve condition pictureIdx=%d",
        surface != NULL ? surface->pictureIdx : -1
    );

    // Clients are expected to call vaSyncSurface before using a frame. Chrome
    // imports the exported dma-buf once and never does, so when it shows a frame
    // right after decoding it, as when stepping through a paused video, it can
    // sample the surface's previous frame. The dma-buf carries no fence, and
    // NVIDIA's GL would not wait on one anyway. NVD_WAIT_ON_END_PICTURE works
    // around that by returning only once the resolve thread is done with the
    // frame. It is opt-in because it costs decode throughput, and limited to
    // exported surfaces because every other way to read a frame already waits.
    if (WAIT_ON_END_PICTURE && atomic_load(&surface->exported)) {
        waitSurfaceResolved(drv, surface);
    }

    endDecodeCall(drv, nvCtx);
    return status;
}

static VAStatus nvSyncSurface(
        VADriverContextP ctx,
        VASurfaceID render_target
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVSurface *surface = getObjectPtr(drv, OBJECT_TYPE_SURFACE, render_target);
    const unsigned long long syncStartUs = nv_getmonotonic_us();

    if (surface == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    LOG(
        "[DECODE] SyncSurface begin surface_id=%u pictureIdx=%d resolving=%d decode_failed=%d",
        render_target,
        surface->pictureIdx,
        surface->resolving,
        surface->decodeFailed
    );

    waitSurfaceResolved(drv, surface);

    LOG(
        "[DECODE] SyncSurface done pictureIdx=%d elapsed_us=%llu resolving=%d decode_failed=%d",
        surface->pictureIdx,
        nv_getmonotonic_us() - syncStartUs,
        surface->resolving,
        surface->decodeFailed
    );

    return VA_STATUS_SUCCESS;
}

static VAStatus nvQuerySurfaceStatus(
        VADriverContextP ctx,
        VASurfaceID render_target,
        VASurfaceStatus *status	/* out */
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQuerySurfaceError(
        VADriverContextP ctx,
        VASurfaceID render_target,
        VAStatus error_status,
        void **error_info /*out*/
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvPutSurface(
        VADriverContextP ctx,
        VASurfaceID surface,
        void* draw, /* Drawable of window system */
        short srcx,
        short srcy,
        unsigned short srcw,
        unsigned short srch,
        short destx,
        short desty,
        unsigned short destw,
        unsigned short desth,
        VARectangle *cliprects, /* client supplied clip list */
        unsigned int number_cliprects, /* number of clip rects in the clip list */
        unsigned int flags /* de-interlacing flags */
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQueryImageFormats(
        VADriverContextP ctx,
        VAImageFormat *format_list,        /* out */
        int *num_formats           /* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    *num_formats = 0;
    for (unsigned int i = NV_FORMAT_NONE + 1; i < ARRAY_SIZE(formatsInfo); i++) {
        if (formatsInfo[i].numPlanes == 0) {
            continue;
        }
        if (formatsInfo[i].is16bits && !drv->supports16BitSurface) {
            continue;
        }
        if (formatsInfo[i].isYuv444 && !drv->supports444Surface) {
            continue;
        }
        format_list[(*num_formats)++] = formatsInfo[i].vaFormat;
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateImage(
        VADriverContextP ctx,
        VAImageFormat *format,
        int width,
        int height,
        VAImage *image     /* out */
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVFormat nvFormat = nvFormatFromVaFormat(format->fourcc);
    const NVFormatInfo *fmtInfo = &formatsInfo[nvFormat];
    const NVFormatPlane *p = fmtInfo->plane;

    if (nvFormat == NV_FORMAT_NONE) {
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }

    Object imageObj = allocateObject(drv, OBJECT_TYPE_IMAGE, sizeof(NVImage));
    image->image_id = imageObj->id;

    //LOG("created image id: %d", imageObj->id);

    NVImage *img = (NVImage*) imageObj->obj;
    img->width = width;
    img->height = height;
    img->format = nvFormat;

    //allocate buffer to hold image when we copy down from the GPU
    //TODO could probably put these in a pool, they appear to be allocated, used, then freed
    Object imageBufferObject = allocateObject(drv, OBJECT_TYPE_BUFFER, sizeof(NVBuffer));
    NVBuffer *imageBuffer = (NVBuffer*) imageBufferObject->obj;
    imageBuffer->bufferType = VAImageBufferType;
    imageBuffer->size = 0;
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        imageBuffer->size += ((width * height) >> (p[i].ss.x + p[i].ss.y)) * fmtInfo->bppc * p[i].channelCount;
    }
    imageBuffer->elements = 1;
    imageBuffer->ptr = memalign(16, imageBuffer->size);

    img->imageBuffer = imageBuffer;
    noteVaImageCreate(imageBuffer->size, image->image_id);

    memcpy(&image->format, format, sizeof(VAImageFormat));
    image->buf = imageBufferObject->id;	/* image data buffer */
    /*
     * Image data will be stored in a buffer of type VAImageBufferType to facilitate
     * data store on the server side for optimal performance. The buffer will be
     * created by the CreateImage function, and proper storage allocated based on the image
     * size and format. This buffer is managed by the library implementation, and
     * accessed by the client through the buffer Map/Unmap functions.
     */
    image->width = width;
    image->height = height;
    image->data_size = imageBuffer->size;
    image->num_planes = fmtInfo->numPlanes;	/* can not be greater than 3 */
    /*
     * An array indicating the scanline pitch in bytes for each plane.
     * Each plane may have a different pitch. Maximum 3 planes for planar formats
     */
    for (uint32_t i = 0; i < ARRAY_SIZE(image->pitches); i++) {
        image->pitches[i] = 0;
    }
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        image->pitches[i] =
            (width >> p[i].ss.x) * fmtInfo->bppc * p[i].channelCount;
    }
    /*
     * An array indicating the byte offset from the beginning of the image data
     * to the start of each plane.
     */
    for (uint32_t i = 0; i < ARRAY_SIZE(image->offsets); i++) {
        image->offsets[i] = 0;
    }
    size_t runningOffset = 0;
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        image->offsets[i] = runningOffset;
        runningOffset +=
            ((width * height) >> (p[i].ss.x + p[i].ss.y)) *
            fmtInfo->bppc * p[i].channelCount;
    }

    return VA_STATUS_SUCCESS;
}

static VAStatus nvDeriveImage(
        VADriverContextP ctx,
        VASurfaceID surface,
        VAImage *image     /* out */
    )
{
    // FAILED because we don't support it.
    return VA_STATUS_ERROR_OPERATION_FAILED;
}

static VAStatus nvDestroyImage(
        VADriverContextP ctx,
        VAImageID image
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVImage *img = (NVImage*) getObjectPtr(drv, OBJECT_TYPE_IMAGE, image);

    if (img == NULL) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }

    Object imageBufferObj = getObjectByPtr(drv, OBJECT_TYPE_BUFFER, img->imageBuffer);

    if (imageBufferObj != NULL) {
        const size_t imageBufferSize = img->imageBuffer != NULL ? img->imageBuffer->size : 0;
        noteVaImageDestroy(imageBufferSize, image);
        if (img->imageBuffer->ptr != NULL) {
            free(img->imageBuffer->ptr);
        }

        deleteObject(drv, imageBufferObj->id);
    }

    deleteObject(drv, image);

    return VA_STATUS_SUCCESS;
}

static VAStatus nvSetImagePalette(
            VADriverContextP ctx,
            VAImageID image,
            /*
                 * pointer to an array holding the palette data.  The size of the array is
                 * num_palette_entries * entry_bytes in size.  The order of the components
                 * in the palette is described by the component_order in VAImage struct
                 */
                unsigned char *palette
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvGetImage(
        VADriverContextP ctx,
        VASurfaceID surface,
        int x,     /* coordinates of the upper left source pixel */
        int y,
        unsigned int width, /* width and height of the region */
        unsigned int height,
        VAImageID image
    )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;

    NVSurface *surfaceObj = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, surface);
    NVImage *imageObj = (NVImage*) getObjectPtr(drv, OBJECT_TYPE_IMAGE, image);

    if (surfaceObj == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    if (imageObj == NULL) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }

    const NVFormatInfo *fmtInfo = &formatsInfo[imageObj->format];
    uint32_t offset = 0;

    // Uploaded and imported images need no decode context. The surface owns
    // the resolved image even after its producing context has been destroyed.
    VAStatus syncStatus = nvSyncSurface(ctx, surface);
    if (syncStatus != VA_STATUS_SUCCESS) {
        return syncStatus;
    }

    //A failed resolve may leave a surface without an image. Report the decode
    //failure instead of dereferencing a null backing image in the copy below.
    if (surfaceObj->backingImage == NULL) {
        return VA_STATUS_ERROR_DECODING_ERROR;
    }

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        const NVFormatPlane *p = &fmtInfo->plane[i];
        CUDA_MEMCPY2D memcpy2d = {
        .srcXInBytes = 0, .srcY = 0,
        .srcMemoryType = CU_MEMORYTYPE_ARRAY,
        .srcArray = surfaceObj->backingImage->arrays[i],

        .dstXInBytes = 0, .dstY = 0,
        .dstMemoryType = CU_MEMORYTYPE_HOST,
        .dstHost = (char *)imageObj->imageBuffer->ptr + offset,
        .dstPitch = (width >> p->ss.x) * fmtInfo->bppc * p->channelCount,

        .WidthInBytes = (width >> p->ss.x) * fmtInfo->bppc * p->channelCount,
        .Height = height >> p->ss.y
        };

        CUresult result = cu->cuMemcpy2D(&memcpy2d);
        if (result != CUDA_SUCCESS) {
            LOG("cuMemcpy2D failed: %d", result);
            return VA_STATUS_ERROR_DECODING_ERROR;
        }
        offset += ((width * height) >> (p->ss.x + p->ss.y)) * fmtInfo->bppc * p->channelCount;
    }
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    return VA_STATUS_SUCCESS;
}

static bool canPutImageToSurfaceFormat(const NVSurface *surfaceObj, NVFormat imageFormat) {
    if (surfaceObj == NULL) {
        return false;
    }

    switch (imageFormat) {
    case NV_FORMAT_NV12:
        return surfaceObj->format == cudaVideoSurfaceFormat_NV12;
#if NVENCAPI_MAJOR_VERSION >= 13
    case NV_FORMAT_NV16:
        return surfaceObj->format == cudaVideoSurfaceFormat_NV16;
#endif
    case NV_FORMAT_P010:
    case NV_FORMAT_P210:
    case NV_FORMAT_P012:
    case NV_FORMAT_P016:
#if NVENCAPI_MAJOR_VERSION >= 13
        return surfaceObj->format == cudaVideoSurfaceFormat_P016 ||
               surfaceObj->format == cudaVideoSurfaceFormat_P216;
#else
        return surfaceObj->format == cudaVideoSurfaceFormat_P016;
#endif
    case NV_FORMAT_444P:
        return surfaceObj->format == cudaVideoSurfaceFormat_YUV444;
    case NV_FORMAT_Q416:
        return surfaceObj->format == cudaVideoSurfaceFormat_YUV444_16Bit;
    case NV_FORMAT_ARGB:
        return surfaceObj->rtFormat == VA_RT_FORMAT_RGB32;
    default:
        return false;
    }
}

static VAStatus nvPutImage(
        VADriverContextP ctx,
        VASurfaceID surface,
        VAImageID image,
        int src_x,
        int src_y,
        unsigned int src_width,
        unsigned int src_height,
        int dest_x,
        int dest_y,
        unsigned int dest_width,
        unsigned int dest_height
    )
{
    const unsigned long long startUs = nv_getmonotonic_us();
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVSurface *surfaceObj = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, surface);
    NVImage *imageObj = (NVImage*) getObjectPtr(drv, OBJECT_TYPE_IMAGE, image);

    if (surfaceObj == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (imageObj == NULL) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }
    if (imageObj->imageBuffer == NULL || imageObj->imageBuffer->ptr == NULL) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (src_width == 0 || src_height == 0 || dest_width == 0 || dest_height == 0) {
        return VA_STATUS_SUCCESS;
    }
    if (src_width != dest_width || src_height != dest_height) {
        LOG(
            "nvPutImage scaling is unsupported (src=%ux%u dst=%ux%u)",
            src_width,
            src_height,
            dest_width,
            dest_height
        );
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if (src_x < 0 || src_y < 0 || dest_x < 0 || dest_y < 0) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if ((uint32_t)src_x + src_width > imageObj->width ||
        (uint32_t)src_y + src_height > imageObj->height) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if ((uint32_t)dest_x + dest_width > surfaceObj->width ||
        (uint32_t)dest_y + dest_height > surfaceObj->height) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    if (!canPutImageToSurfaceFormat(surfaceObj, imageObj->format)) {
        LOG(
            "nvPutImage format mismatch (image_format=%d surface_format=%d)",
            imageObj->format,
            surfaceObj->format
        );
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    LOG(
        "nvPutImage copy begin surface=%u image=%u src=%d,%d %ux%u dst=%d,%d %ux%u",
        surface,
        image,
        src_x,
        src_y,
        src_width,
        src_height,
        dest_x,
        dest_y,
        dest_width,
        dest_height
    );

    const NVFormatInfo *fmtInfo = &formatsInfo[imageObj->format];
    const NVFormatPlane *planes = fmtInfo->plane;
    uint32_t imagePlaneOffsets[3] = {0};
    size_t runningOffset = 0;

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        imagePlaneOffsets[i] = (uint32_t)runningOffset;
        runningOffset +=
            ((imageObj->width * imageObj->height) >> (planes[i].ss.x + planes[i].ss.y)) *
            fmtInfo->bppc * planes[i].channelCount;
    }
    if (runningOffset > imageObj->imageBuffer->size) {
        LOG(
            "nvPutImage image buffer too small (required=%zu allocated=%zu)",
            runningOffset,
            imageObj->imageBuffer->size
        );
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    CUcontext currentCtx = NULL;
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxGetCurrent(&currentCtx), VA_STATUS_ERROR_OPERATION_FAILED);
    bool pushedCtx = false;
    if (currentCtx != drv->cudaContext) {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
        pushedCtx = true;
    }

    VAStatus status = VA_STATUS_SUCCESS;
    if (!drv->backend->realiseSurface(drv, surfaceObj)) {
        status = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }
    if (surfaceObj->backingImage == NULL) {
        status = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }

    for (uint32_t i = 0; i < fmtInfo->numPlanes; i++) {
        const NVFormatPlane *plane = &planes[i];
        const uint32_t xAlign = 1u << plane->ss.x;
        const uint32_t yAlign = 1u << plane->ss.y;

        if (((uint32_t)src_x % xAlign) != 0 ||
            ((uint32_t)src_y % yAlign) != 0 ||
            ((uint32_t)dest_x % xAlign) != 0 ||
            ((uint32_t)dest_y % yAlign) != 0 ||
            (src_width % xAlign) != 0 ||
            (src_height % yAlign) != 0) {
            status = VA_STATUS_ERROR_INVALID_PARAMETER;
            goto out;
        }

        const uint32_t srcPlanePitchBytes =
            (imageObj->width >> plane->ss.x) * fmtInfo->bppc * plane->channelCount;
        const uint32_t srcPlaneWidthBytes =
            (imageObj->width >> plane->ss.x) * fmtInfo->bppc * plane->channelCount;
        const uint32_t srcPlaneHeight = imageObj->height >> plane->ss.y;

        const uint32_t dstPlaneWidthBytes =
            (surfaceObj->width >> plane->ss.x) * fmtInfo->bppc * plane->channelCount;
        const uint32_t dstPlaneHeight = surfaceObj->height >> plane->ss.y;

        const uint32_t srcPlaneXBytes =
            ((uint32_t)src_x >> plane->ss.x) * fmtInfo->bppc * plane->channelCount;
        const uint32_t srcPlaneY = (uint32_t)src_y >> plane->ss.y;
        const uint32_t dstPlaneXBytes =
            ((uint32_t)dest_x >> plane->ss.x) * fmtInfo->bppc * plane->channelCount;
        const uint32_t dstPlaneY = (uint32_t)dest_y >> plane->ss.y;

        const uint32_t copyWidthBytes =
            (src_width >> plane->ss.x) * fmtInfo->bppc * plane->channelCount;
        const uint32_t copyHeight = src_height >> plane->ss.y;

        if (srcPlaneXBytes + copyWidthBytes > srcPlaneWidthBytes ||
            srcPlaneY + copyHeight > srcPlaneHeight ||
            dstPlaneXBytes + copyWidthBytes > dstPlaneWidthBytes ||
            dstPlaneY + copyHeight > dstPlaneHeight) {
            status = VA_STATUS_ERROR_INVALID_PARAMETER;
            goto out;
        }

        CUDA_MEMCPY2D copy = {
            .srcXInBytes = 0,
            .srcY = 0,
            .srcMemoryType = CU_MEMORYTYPE_HOST,
            .srcHost = PTROFF(
                imageObj->imageBuffer->ptr,
                imagePlaneOffsets[i] + ((size_t)srcPlaneY * srcPlanePitchBytes) + srcPlaneXBytes
            ),
            .srcPitch = srcPlanePitchBytes,
            .dstXInBytes = dstPlaneXBytes,
            .dstY = dstPlaneY,
            .dstMemoryType = CU_MEMORYTYPE_ARRAY,
            .dstArray = surfaceObj->backingImage->arrays[i],
            .WidthInBytes = copyWidthBytes,
            .Height = copyHeight
        };

        if (CHECK_CUDA_RESULT(cu->cuMemcpy2D(&copy))) {
            status = VA_STATUS_ERROR_OPERATION_FAILED;
            goto out;
        }
    }
    LOG(
        "nvPutImage copy success surface=%u image=%u copied=%ux%u",
        surface,
        image,
        src_width,
        src_height
    );

out:
    if (pushedCtx && CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL))) {
        status = VA_STATUS_ERROR_OPERATION_FAILED;
    }
    LOG(
        "nvPutImage done status=%d elapsed_us=%llu pushed_ctx=%s",
        status,
        nv_getmonotonic_us() - startUs,
        pushedCtx ? "yes" : "no"
    );
    return status;
}

static VAStatus nvQuerySubpictureFormats(
        VADriverContextP ctx,
        VAImageFormat *format_list,        /* out */
        unsigned int *flags,       /* out */
        unsigned int *num_formats  /* out */
    )
{
    *num_formats = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus nvCreateSubpicture(
        VADriverContextP ctx,
        VAImageID image,
        VASubpictureID *subpicture   /* out */
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvDestroySubpicture(
        VADriverContextP ctx,
        VASubpictureID subpicture
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvSetSubpictureImage(
                VADriverContextP ctx,
                VASubpictureID subpicture,
                VAImageID image
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvSetSubpictureChromakey(
        VADriverContextP ctx,
        VASubpictureID subpicture,
        unsigned int chromakey_min,
        unsigned int chromakey_max,
        unsigned int chromakey_mask
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvSetSubpictureGlobalAlpha(
        VADriverContextP ctx,
        VASubpictureID subpicture,
        float global_alpha
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvAssociateSubpicture(
        VADriverContextP ctx,
        VASubpictureID subpicture,
        VASurfaceID *target_surfaces,
        int num_surfaces,
        short src_x, /* upper left offset in subpicture */
        short src_y,
        unsigned short src_width,
        unsigned short src_height,
        short dest_x, /* upper left offset in surface */
        short dest_y,
        unsigned short dest_width,
        unsigned short dest_height,
        /*
         * whether to enable chroma-keying or global-alpha
         * see VA_SUBPICTURE_XXX values
         */
        unsigned int flags
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvDeassociateSubpicture(
        VADriverContextP ctx,
        VASubpictureID subpicture,
        VASurfaceID *target_surfaces,
        int num_surfaces
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQueryDisplayAttributes(
        VADriverContextP ctx,
        VADisplayAttribute *attr_list,	/* out */
        int *num_attributes		/* out */
        )
{
    *num_attributes = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus nvGetDisplayAttributes(
        VADriverContextP ctx,
        VADisplayAttribute *attr_list,	/* in/out */
        int num_attributes
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvSetDisplayAttributes(
        VADriverContextP ctx,
                VADisplayAttribute *attr_list,
                int num_attributes
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQuerySurfaceAttributes(
        VADriverContextP    ctx,
	    VAConfigID          config,
	    VASurfaceAttrib    *attrib_list,
	    unsigned int       *num_attribs
	)
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVConfig *cfg = (NVConfig*) getObjectPtr(drv, OBJECT_TYPE_CONFIG, config);

    if (cfg == NULL) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if (!drv->enableNvenc && cfg->entrypoint == VAEntrypointVideoProc) {
        if (num_attribs != NULL) {
            *num_attribs = drv->supports16BitSurface ? 14 : 13;
        }

        if (attrib_list != NULL) {
            attrib_list[0].type = VASurfaceAttribMinWidth;
            attrib_list[0].flags = 0;
            attrib_list[0].value.type = VAGenericValueTypeInteger;
            attrib_list[0].value.value.i = 1;

            attrib_list[1].type = VASurfaceAttribMinHeight;
            attrib_list[1].flags = 0;
            attrib_list[1].value.type = VAGenericValueTypeInteger;
            attrib_list[1].value.value.i = 1;

            attrib_list[2].type = VASurfaceAttribMaxWidth;
            attrib_list[2].flags = 0;
            attrib_list[2].value.type = VAGenericValueTypeInteger;
            attrib_list[2].value.value.i = 16384;

            attrib_list[3].type = VASurfaceAttribMaxHeight;
            attrib_list[3].flags = 0;
            attrib_list[3].value.type = VAGenericValueTypeInteger;
            attrib_list[3].value.value.i = 16384;

            int attrib_idx = 4;
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_NV12;
            attrib_idx++;

            if (drv->supports16BitSurface) {
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P010;
                attrib_idx++;
            }

            const uint32_t rgbFormats[] = {
                VA_FOURCC_ARGB,
                VA_FOURCC_XRGB,
                VA_FOURCC_ABGR,
                VA_FOURCC_XBGR,
                VA_FOURCC_RGBA,
                VA_FOURCC_RGBX,
                VA_FOURCC_BGRA,
                VA_FOURCC_BGRX
            };
            for (uint32_t i = 0; i < ARRAY_SIZE(rgbFormats); i++) {
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = (int) rgbFormats[i];
                attrib_idx++;
            }
        }

        return VA_STATUS_SUCCESS;
    }

    if (isVideoProcEntrypoint(cfg->entrypoint)) {
        unsigned int pixelFormatCount = 1; // NV12
#if NVENCAPI_MAJOR_VERSION >= 13
        pixelFormatCount += 1; // NV16
#endif
        if (drv->supports16BitSurface) {
            pixelFormatCount += 3; // P010, P012, P016
#if NVENCAPI_MAJOR_VERSION >= 13
            pixelFormatCount += 1; // P210
#endif
        }
        if (drv->supports444Surface) {
            pixelFormatCount += 1; // 444P
#if VA_CHECK_VERSION(1, 20, 0)
            if (drv->supports16BitSurface) {
                pixelFormatCount += 1; // Q416
            }
#endif
        }
        pixelFormatCount += 1; // ARGB

        if (num_attribs != NULL) {
            *num_attribs = 4 + pixelFormatCount;
        }
        if (attrib_list == NULL) {
            return VA_STATUS_SUCCESS;
        }

        unsigned int i = 0;
        attrib_list[i].type = VASurfaceAttribMinWidth;
        attrib_list[i].flags = 0;
        attrib_list[i].value.type = VAGenericValueTypeInteger;
        attrib_list[i].value.value.i = 1;
        i++;

        attrib_list[i].type = VASurfaceAttribMinHeight;
        attrib_list[i].flags = 0;
        attrib_list[i].value.type = VAGenericValueTypeInteger;
        attrib_list[i].value.value.i = 1;
        i++;

        attrib_list[i].type = VASurfaceAttribMaxWidth;
        attrib_list[i].flags = 0;
        attrib_list[i].value.type = VAGenericValueTypeInteger;
        attrib_list[i].value.value.i = 16384;
        i++;

        attrib_list[i].type = VASurfaceAttribMaxHeight;
        attrib_list[i].flags = 0;
        attrib_list[i].value.type = VAGenericValueTypeInteger;
        attrib_list[i].value.value.i = 16384;
        i++;

        attrib_list[i].type = VASurfaceAttribPixelFormat;
        attrib_list[i].flags = 0;
        attrib_list[i].value.type = VAGenericValueTypeInteger;
        attrib_list[i].value.value.i = VA_FOURCC_NV12;
        i++;
#if NVENCAPI_MAJOR_VERSION >= 13
        attrib_list[i].type = VASurfaceAttribPixelFormat;
        attrib_list[i].flags = 0;
        attrib_list[i].value.type = VAGenericValueTypeInteger;
        attrib_list[i].value.value.i = VA_FOURCC_NV16;
        i++;
#endif
        if (drv->supports16BitSurface) {
            attrib_list[i].type = VASurfaceAttribPixelFormat;
            attrib_list[i].flags = 0;
            attrib_list[i].value.type = VAGenericValueTypeInteger;
            attrib_list[i].value.value.i = VA_FOURCC_P010;
            i++;
            attrib_list[i].type = VASurfaceAttribPixelFormat;
            attrib_list[i].flags = 0;
            attrib_list[i].value.type = VAGenericValueTypeInteger;
            attrib_list[i].value.value.i = VA_FOURCC_P012;
            i++;
            attrib_list[i].type = VASurfaceAttribPixelFormat;
            attrib_list[i].flags = 0;
            attrib_list[i].value.type = VAGenericValueTypeInteger;
            attrib_list[i].value.value.i = VA_FOURCC_P016;
            i++;
#if NVENCAPI_MAJOR_VERSION >= 13
            attrib_list[i].type = VASurfaceAttribPixelFormat;
            attrib_list[i].flags = 0;
            attrib_list[i].value.type = VAGenericValueTypeInteger;
            attrib_list[i].value.value.i = VA_FOURCC_P210;
            i++;
#endif
        }
        if (drv->supports444Surface) {
            attrib_list[i].type = VASurfaceAttribPixelFormat;
            attrib_list[i].flags = 0;
            attrib_list[i].value.type = VAGenericValueTypeInteger;
            attrib_list[i].value.value.i = VA_FOURCC_444P;
            i++;
#if VA_CHECK_VERSION(1, 20, 0)
            if (drv->supports16BitSurface) {
                attrib_list[i].type = VASurfaceAttribPixelFormat;
                attrib_list[i].flags = 0;
                attrib_list[i].value.type = VAGenericValueTypeInteger;
                attrib_list[i].value.value.i = VA_FOURCC_Q416;
                i++;
            }
#endif
        }
        attrib_list[i].type = VASurfaceAttribPixelFormat;
        attrib_list[i].flags = 0;
        attrib_list[i].value.type = VAGenericValueTypeInteger;
        attrib_list[i].value.value.i = VA_FOURCC_ARGB;

        return VA_STATUS_SUCCESS;
    }

    //LOG("with %d (%d) %p %d", cfg->cudaCodec, cfg->bitDepth, attrib_list, *num_attribs);

    if (cfg->chromaFormat != cudaVideoChromaFormat_420 &&
        cfg->chromaFormat != cudaVideoChromaFormat_422 &&
        cfg->chromaFormat != cudaVideoChromaFormat_444) {
        LOG("Unknown chrome format: %d", cfg->chromaFormat);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if ((cfg->chromaFormat == cudaVideoChromaFormat_444 || cfg->surfaceFormat == cudaVideoSurfaceFormat_YUV444_16Bit) && !drv->supports444Surface) {
        //TODO not sure what pixel formats are needed for 422 and 444 formats
        LOG("YUV444 surfaces not supported: %d", cfg->chromaFormat);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if ((cfg->surfaceFormat == cudaVideoSurfaceFormat_P016
#if NVENCAPI_MAJOR_VERSION >= 13
         || cfg->surfaceFormat == cudaVideoSurfaceFormat_P216
#endif
        ) && !drv->supports16BitSurface) {
        //TODO not sure what pixel formats are needed for 422 and 444 formats
        LOG("16 bits surfaces not supported: %d", cfg->chromaFormat);
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }

    if (num_attribs != NULL) {
        int cnt = 4;
        if (cfg->chromaFormat == cudaVideoChromaFormat_444) {
            cnt += 1;
#if VA_CHECK_VERSION(1, 20, 0)
            cnt += 1;
#endif
        } else if (cfg->chromaFormat == cudaVideoChromaFormat_422) {
            cnt += 1;
            if (drv->supports16BitSurface) {
                cnt += 1;
            }
        } else {
            cnt += 1;
            if (drv->supports16BitSurface) {
                cnt += 3;
            }
        }
        *num_attribs = cnt;
    }

    if (attrib_list != NULL) {
        CUVIDDECODECAPS videoDecodeCaps = {
            .eCodecType      = cfg->cudaCodec,
            .eChromaFormat   = cfg->chromaFormat,
            .nBitDepthMinus8 = cfg->bitDepth - 8
        };

        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK_CUDA_RESULT_RETURN(cv->cuvidGetDecoderCaps(&videoDecodeCaps), VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

        attrib_list[0].type = VASurfaceAttribMinWidth;
        attrib_list[0].flags = 0;
        attrib_list[0].value.type = VAGenericValueTypeInteger;
        attrib_list[0].value.value.i = videoDecodeCaps.nMinWidth;

        attrib_list[1].type = VASurfaceAttribMinHeight;
        attrib_list[1].flags = 0;
        attrib_list[1].value.type = VAGenericValueTypeInteger;
        attrib_list[1].value.value.i = videoDecodeCaps.nMinHeight;

        attrib_list[2].type = VASurfaceAttribMaxWidth;
        attrib_list[2].flags = 0;
        attrib_list[2].value.type = VAGenericValueTypeInteger;
        attrib_list[2].value.value.i = videoDecodeCaps.nMaxWidth;

        attrib_list[3].type = VASurfaceAttribMaxHeight;
        attrib_list[3].flags = 0;
        attrib_list[3].value.type = VAGenericValueTypeInteger;
        attrib_list[3].value.value.i = videoDecodeCaps.nMaxHeight;

        //LOG("Returning constraints: width: %d - %d, height: %d - %d", attrib_list[0].value.value.i, attrib_list[2].value.value.i, attrib_list[1].value.value.i, attrib_list[3].value.value.i);

        int attrib_idx = 4;

        /* returning all the surfaces here probably isn't the best thing we could do
         * but we don't always have enough information to determine exactly which
         * pixel formats should be used (for instance, AV1 10-bit videos) */
        if (cfg->chromaFormat == cudaVideoChromaFormat_444) {
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_444P;
            attrib_idx += 1;
#if VA_CHECK_VERSION(1, 20, 0)
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_Q416;
            attrib_idx += 1;
#endif
        } else if (cfg->chromaFormat == cudaVideoChromaFormat_422) {
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_NV16;
            attrib_idx += 1;
            if (drv->supports16BitSurface) {
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P210;
                attrib_idx += 1;
            }
        } else {
            attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
            attrib_list[attrib_idx].flags = 0;
            attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
            attrib_list[attrib_idx].value.value.i = VA_FOURCC_NV12;
            attrib_idx += 1;
            if (drv->supports16BitSurface) {
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P010;
                attrib_idx += 1;
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P012;
                attrib_idx += 1;
                attrib_list[attrib_idx].type = VASurfaceAttribPixelFormat;
                attrib_list[attrib_idx].flags = 0;
                attrib_list[attrib_idx].value.type = VAGenericValueTypeInteger;
                attrib_list[attrib_idx].value.value.i = VA_FOURCC_P016;
                attrib_idx += 1;
            }
        }
    }

    return VA_STATUS_SUCCESS;
}

/* used by va trace */
static VAStatus nvBufferInfo(
           VADriverContextP ctx,      /* in */
           VABufferID buf_id,         /* in */
           VABufferType *type,        /* out */
           unsigned int *size,        /* out */
           unsigned int *num_elements /* out */
)
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVBuffer *buf = getObjectPtr(drv, OBJECT_TYPE_BUFFER, buf_id);

    if (buf == NULL) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (type == NULL || size == NULL || num_elements == NULL) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    *type = buf->bufferType;
    *num_elements = buf->elements > 0 ? buf->elements : 1;
    if (buf->elements > 0) {
        *size = (unsigned int)(buf->size / buf->elements);
    } else {
        *size = (unsigned int)buf->size;
    }

    LOG(
        "BufferInfo id=%u type=%d size=%u num_elements=%u total=%zu",
        buf_id,
        *type,
        *size,
        *num_elements,
        buf->size
    );

    return VA_STATUS_SUCCESS;
}

static VAStatus nvAcquireBufferHandle(
            VADriverContextP    ctx,
            VABufferID          buf_id,         /* in */
            VABufferInfo *      buf_info        /* in/out */
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvReleaseBufferHandle(
            VADriverContextP    ctx,
            VABufferID          buf_id          /* in */
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

//        /* lock/unlock surface for external access */
static VAStatus nvLockSurface(
        VADriverContextP ctx,
        VASurfaceID surface,
        unsigned int *fourcc, /* out  for follow argument */
        unsigned int *luma_stride,
        unsigned int *chroma_u_stride,
        unsigned int *chroma_v_stride,
        unsigned int *luma_offset,
        unsigned int *chroma_u_offset,
        unsigned int *chroma_v_offset,
        unsigned int *buffer_name, /* if it is not NULL, assign the low lever
                                    * surface buffer name
                                    */
        void **buffer /* if it is not NULL, map the surface buffer for
                       * CPU access
                       */
)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvUnlockSurface(
        VADriverContextP ctx,
                VASurfaceID surface
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvCreateMFContext(
            VADriverContextP ctx,
            VAMFContextID *mfe_context    /* out */
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvMFAddContext(
            VADriverContextP ctx,
            VAMFContextID mf_context,
            VAContextID context
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvMFReleaseContext(
            VADriverContextP ctx,
            VAMFContextID mf_context,
            VAContextID context
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvMFSubmit(
            VADriverContextP ctx,
            VAMFContextID mf_context,
            VAContextID *contexts,
            int num_contexts
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
static VAStatus nvCreateBuffer2(
            VADriverContextP ctx,
            VAContextID context,                /* in */
            VABufferType type,                  /* in */
            unsigned int width,                 /* in */
            unsigned int height,                /* in */
            unsigned int *unit_size,            /* out */
            unsigned int *pitch,                /* out */
            VABufferID *buf_id                  /* out */
    )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus nvQueryProcessingRate(
            VADriverContextP ctx,               /* in */
            VAConfigID config_id,               /* in */
            VAProcessingRateParameter *proc_buf,/* in */
            unsigned int *processing_rate	/* out */
        )
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static bool nvIsVideoProcContext(const NVContext *nvCtx) {
    return nvCtx != NULL && isVideoProcEntrypoint(nvCtx->entrypoint);
}

static VAStatus nvQueryVideoProcFilters(
            VADriverContextP    ctx,
            VAContextID         context,
            VAProcFilterType   *filters,
            unsigned int       *num_filters
        )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVContext *nvCtx = (NVContext*) getObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);
    if (!nvIsVideoProcContext(nvCtx)) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (num_filters == NULL) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (filters != NULL && *num_filters > 0) {
        // No optional filters are supported for now.
    }
    *num_filters = 0;
    return VA_STATUS_SUCCESS;
}

static VAStatus nvQueryVideoProcFilterCaps(
            VADriverContextP    ctx,
            VAContextID         context,
            VAProcFilterType    type,
            void               *filter_caps,
            unsigned int       *num_filter_caps
        )
{
    (void) type;
    (void) filter_caps;
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVContext *nvCtx = (NVContext*) getObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);
    if (!nvIsVideoProcContext(nvCtx)) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (num_filter_caps == NULL) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    *num_filter_caps = 0;
    return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
}

static VAStatus nvQueryVideoProcPipelineCaps(
            VADriverContextP    ctx,
            VAContextID         context,
            VABufferID         *filters,
            unsigned int        num_filters,
            VAProcPipelineCaps *pipeline_caps
        )
{
    (void) filters;
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVContext *nvCtx = (NVContext*) getObjectPtr(drv, OBJECT_TYPE_CONTEXT, context);
    if (!nvIsVideoProcContext(nvCtx)) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (pipeline_caps == NULL) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (num_filters != 0) {
        return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    }

    pipeline_caps->pipeline_flags = 0;
    pipeline_caps->filter_flags = 0;
    pipeline_caps->num_forward_references = 0;
    pipeline_caps->num_backward_references = 0;
    pipeline_caps->rotation_flags = 1u << VA_ROTATION_NONE;
    pipeline_caps->blend_flags = 0;
    pipeline_caps->mirror_flags = 1u << VA_MIRROR_NONE;
    pipeline_caps->num_additional_outputs = 0;
    pipeline_caps->max_input_width = 16384;
    pipeline_caps->max_input_height = 16384;
    pipeline_caps->min_input_width = 1;
    pipeline_caps->min_input_height = 1;
    pipeline_caps->max_output_width = 16384;
    pipeline_caps->max_output_height = 16384;
    pipeline_caps->min_output_width = 1;
    pipeline_caps->min_output_height = 1;

    pipeline_caps->input_color_standards = NULL;
    pipeline_caps->num_input_color_standards = 0;
    pipeline_caps->output_color_standards = NULL;
    pipeline_caps->num_output_color_standards = 0;
    pipeline_caps->input_pixel_format = NULL;
    pipeline_caps->num_input_pixel_formats = 0;
    pipeline_caps->output_pixel_format = NULL;
    pipeline_caps->num_output_pixel_formats = 0;

    return VA_STATUS_SUCCESS;
}

static VAStatus nvExportSurfaceHandle(
            VADriverContextP    ctx,
            VASurfaceID         surface_id,     /* in */
            uint32_t            mem_type,       /* in */
            uint32_t            flags,          /* in */
            void               *descriptor      /* out */
)
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    VAStatus status = VA_STATUS_SUCCESS;

    if ((mem_type & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) == 0) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    if ((flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS) == 0) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    NVSurface *surface = (NVSurface*) getObjectPtr(drv, OBJECT_TYPE_SURFACE, surface_id);
    if (surface == NULL) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    LOG(
        "[DECODE] ExportSurfaceHandle begin surface_id=%u pictureIdx=%d mem_type=0x%x flags=0x%x",
        surface_id,
        surface->pictureIdx,
        mem_type,
        flags
    );
    atomic_store(&surface->exported, true);

    waitSurfaceResolved(drv, surface);

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    if (!drv->backend->realiseSurface(drv, surface)) {
        LOG("Unable to export surface");
        LOG("[DECODE] ExportSurfaceHandle failed to realise surface pictureIdx=%d", surface->pictureIdx);
        status = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }

    VADRMPRIMESurfaceDescriptor *ptr = (VADRMPRIMESurfaceDescriptor*) descriptor;

    if (!drv->backend->fillExportDescriptor(drv, surface, ptr)) {
        LOG("[DECODE] ExportSurfaceHandle failed to fill export descriptor pictureIdx=%d", surface->pictureIdx);
        status = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out;
    }
    LOG(
        "[DECODE] ExportSurfaceHandle descriptor fourcc=0x%x size=%ux%u objects=%u layers=%u",
        ptr->fourcc,
        ptr->width,
        ptr->height,
        ptr->num_objects,
        ptr->num_layers
    );
    for (uint32_t i = 0; i < ptr->num_layers; i++) {
        const uint32_t objectIndex =
            ptr->layers[i].num_planes > 0 ? ptr->layers[i].object_index[0] : 0;
        const uint64_t modifier =
            (ptr->layers[i].num_planes > 0 && objectIndex < ptr->num_objects)
                ? ptr->objects[objectIndex].drm_format_modifier
                : 0;
        LOG(
            "[DECODE] ExportSurfaceHandle layer[%u] drm_format=0x%x planes=%u obj0=%u pitch0=%u offset0=%u modifier0=0x%llx",
            i,
            ptr->layers[i].drm_format,
            ptr->layers[i].num_planes,
            objectIndex,
            ptr->layers[i].num_planes > 0 ? ptr->layers[i].pitch[0] : 0,
            ptr->layers[i].num_planes > 0 ? ptr->layers[i].offset[0] : 0,
            (unsigned long long)modifier
        );
    }

    // LOG("Exporting with w:%d h:%d o:%d p:%d m:%" PRIx64 " o:%d p:%d m:%" PRIx64, ptr->width, ptr->height, ptr->layers[0].offset[0],
    //                                                             ptr->layers[0].pitch[0], ptr->objects[0].drm_format_modifier,
    //                                                             ptr->layers[1].offset[0], ptr->layers[1].pitch[0],
    //                                                             ptr->objects[1].drm_format_modifier);
out:
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
    return status;
}

static VAStatus nvTerminate( VADriverContextP ctx )
{
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    bool lastInstance = false;
    LOG("Terminating %p", ctx);
    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    // A resolver thread that refuses to join leaves live objects behind. We
    // must NOT continue into the cleanup below: the thread still dereferences
    // drv->cudaContext, drv->backend, drv->images and the exporter's DRM FD, so
    // releaseExporter()/cuCtxDestroy()/free(drv) would be a use-after-free.
    // Abandoning the instance is the safe outcome; destroyContext() retries the
    // join so that reaching this is not a transient-drain accident. The cost is
    // that `instances` is not decremented, so the process eventually stops
    // being able to initialise a new driver instance.
    if (!deleteAllObjects(drv)) {
        LOG("Abandoning driver instance: a resolve thread did not shut down, "
            "%zu object(s) still live", (size_t) drv->objects.size);
        CHECK_CUDA_RESULT(cu->cuCtxPopCurrent(NULL));
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    if (drv->videoProcModule != NULL) {
        CHECK_CUDA_RESULT(cu->cuModuleUnload(drv->videoProcModule));
        drv->videoProcModule = NULL;
        drv->nv12ToArgbKernel = NULL;
    }
    if (drv->videoProcModuleP010 != NULL) {
        CHECK_CUDA_RESULT(cu->cuModuleUnload(drv->videoProcModuleP010));
        drv->videoProcModuleP010 = NULL;
        drv->p010ToArgbKernel = NULL;
    }
    if (drv->videoProcYBuffer != 0) {
        CHECK_CUDA_RESULT(cu->cuMemFree(drv->videoProcYBuffer));
        drv->videoProcYBuffer = 0;
    }
    if (drv->videoProcUVBuffer != 0) {
        CHECK_CUDA_RESULT(cu->cuMemFree(drv->videoProcUVBuffer));
        drv->videoProcUVBuffer = 0;
    }
    if (drv->videoProcArgbBuffer != 0) {
        CHECK_CUDA_RESULT(cu->cuMemFree(drv->videoProcArgbBuffer));
        drv->videoProcArgbBuffer = 0;
    }
    free(drv->cpuVideoProcYBuffer);
    free(drv->cpuVideoProcUVBuffer);
    free(drv->cpuVideoProcArgbBuffer);
    drv->cpuVideoProcYBuffer = NULL;
    drv->cpuVideoProcUVBuffer = NULL;
    drv->cpuVideoProcArgbBuffer = NULL;
    drv->cpuVideoProcYBufferSize = 0;
    drv->cpuVideoProcUVBufferSize = 0;
    drv->cpuVideoProcArgbBufferSize = 0;

    drv->backend->releaseExporter(drv);

    CHECK_CUDA_RESULT_RETURN(cu->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);

    pthread_mutex_lock(&concurrency_mutex);
    instances--;
    lastInstance = instances == 0;
    LOG("Now have %d (%d max) instances", instances, max_instances);
    pthread_mutex_unlock(&concurrency_mutex);

    if (drv->usesPrimaryCudaContext) {
        CHECK_CUDA_RESULT_RETURN(cu->cuDevicePrimaryCtxRelease(drv->cudaGpuId), VA_STATUS_ERROR_OPERATION_FAILED);
    } else {
        CHECK_CUDA_RESULT_RETURN(cu->cuCtxDestroy(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
    }
    drv->cudaContext = NULL;

    free(drv->objects.buf);
    free(drv->images.buf);
    free(drv);

    if (lastInstance) {
        if (nvEnableExperimentalDirectEncodeCudaArrayNv12() ||
            nvEnableExperimentalDirectEncodeCudaPtrNv12()) {
            LOG(
                "Skipping global CUDA/NVDEC/NVENC function table release after last instance shutdown while experimental direct NV12 path is enabled"
            );
        } else {
            resetProcessTransientState();
            LOG("Reset process transient state after last instance shutdown; retaining global codec function tables until library unload");
        }
    }

    return VA_STATUS_SUCCESS;
}

extern const NVBackend DIRECT_BACKEND;
extern const NVBackend EGL_BACKEND;

#define VTABLE(func) .va ## func = &nv ## func
static const struct VADriverVTable vtable = {
    VTABLE(Terminate),
    VTABLE(QueryConfigProfiles),
    VTABLE(QueryConfigEntrypoints),
    VTABLE(QueryConfigAttributes),
    VTABLE(CreateConfig),
    VTABLE(DestroyConfig),
    VTABLE(GetConfigAttributes),
    VTABLE(CreateSurfaces),
    VTABLE(CreateSurfaces2),
    VTABLE(DestroySurfaces),
    VTABLE(CreateContext),
    VTABLE(DestroyContext),
    VTABLE(CreateBuffer),
    VTABLE(BufferSetNumElements),
    VTABLE(MapBuffer),
    VTABLE(UnmapBuffer),
    VTABLE(DestroyBuffer),
    VTABLE(BeginPicture),
    VTABLE(RenderPicture),
    VTABLE(EndPicture),
    VTABLE(SyncSurface),
    VTABLE(QuerySurfaceStatus),
    VTABLE(QuerySurfaceError),
    VTABLE(PutSurface),
    VTABLE(QueryImageFormats),
    VTABLE(CreateImage),
    VTABLE(DeriveImage),
    VTABLE(DestroyImage),
    VTABLE(SetImagePalette),
    VTABLE(GetImage),
    VTABLE(PutImage),
    VTABLE(QuerySubpictureFormats),
    VTABLE(CreateSubpicture),
    VTABLE(DestroySubpicture),
    VTABLE(SetSubpictureImage),
    VTABLE(SetSubpictureChromakey),
    VTABLE(SetSubpictureGlobalAlpha),
    VTABLE(AssociateSubpicture),
    VTABLE(DeassociateSubpicture),
    VTABLE(QueryDisplayAttributes),
    VTABLE(GetDisplayAttributes),
    VTABLE(SetDisplayAttributes),
    VTABLE(QuerySurfaceAttributes),
    VTABLE(BufferInfo),
    VTABLE(AcquireBufferHandle),
    VTABLE(ReleaseBufferHandle),
    VTABLE(LockSurface),
    VTABLE(UnlockSurface),
    VTABLE(CreateMFContext),
    VTABLE(MFAddContext),
    VTABLE(MFReleaseContext),
    VTABLE(MFSubmit),
    VTABLE(CreateBuffer2),
    VTABLE(QueryProcessingRate),
    VTABLE(ExportSurfaceHandle),
};

static const struct VADriverVTableVPP vtable_vpp = {
    .version = VA_DRIVER_VTABLE_VPP_VERSION,
    .vaQueryVideoProcFilters = &nvQueryVideoProcFilters,
    .vaQueryVideoProcFilterCaps = &nvQueryVideoProcFilterCaps,
    .vaQueryVideoProcPipelineCaps = &nvQueryVideoProcPipelineCaps,
};

__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

__attribute__((visibility("default")))
VAStatus __vaDriverInit_1_0(VADriverContextP ctx) {
    uint64_t backoffRemainingNs = 0;
    const bool backoffActive = cudaInitBackoffActive(&backoffRemainingNs);
    const bool backoffForced = cudaInitBackoffForced();
    const bool disableCudaInitBackoff =
        isTruthyEnv(getenv("NVD_DISABLE_CUDA_INIT_BACKOFF"));
    if (nvEncodeRequested() && backoffActive && (!disableCudaInitBackoff || backoffForced)) {
        LOG(
            backoffForced
                ? "Skipping VA-API init during forced CUDA init backoff after fatal error (remaining_ms=%llu)"
                : "Skipping VA-API init during CUDA init backoff (remaining_ms=%llu)",
            (unsigned long long) (backoffRemainingNs / 1000000ull)
        );
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (backoffActive && disableCudaInitBackoff) {
        LOG(
            "CUDA init backoff active but disabled by env (remaining_ms=%llu)",
            (unsigned long long) (backoffRemainingNs / 1000000ull)
        );
    }

    LOG("Initialising NVIDIA VA-API Driver");
    bool instance_acquired = false;

    //drm_state can be passed in with any display type, including X11. But if it's X11, we don't
    //want to use the fd as it'll likely be an Intel GPU, as NVIDIA doesn't support DRI3 at the moment
    bool isDrm = ctx->drm_state != NULL && ((struct drm_state*) ctx->drm_state)->fd > 0;
    int drmFd = (gpu == -1 && isDrm) ? ((struct drm_state*) ctx->drm_state)->fd : -1;

    //check if the drmFd is actually an nvidia one
    LOG("Got DRM FD: %d %d", isDrm, drmFd)
    if (drmFd != -1) {
        if (!isNvidiaDrmFd(drmFd, true)) {
            LOG("Passed in DRM FD does not belong to the NVIDIA driver, ignoring");
            drmFd = -1;
        } else if (!checkModesetParameterFromFd(drmFd)) {
            //we have an NVIDIA fd but no modeset (which means no DMA-BUF support)
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
    }

    pthread_mutex_lock(&concurrency_mutex);
    LOG("Now have %d (%d max) instances", instances, max_instances);
    if (max_instances > 0 && instances >= max_instances) {
        pthread_mutex_unlock(&concurrency_mutex);
        return VA_STATUS_ERROR_HW_BUSY;
    }
    instances++;
    instance_acquired = true;
    pthread_mutex_unlock(&concurrency_mutex);

    if (!ensureGlobalCodecFunctionsLoaded()) {
        pthread_mutex_lock(&concurrency_mutex);
        if (instance_acquired) {
            instances--;
            LOG("Init failed before driver creation, rolled back instances to %d (%d max)", instances, max_instances);
        }
        pthread_mutex_unlock(&concurrency_mutex);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    NVDriver *drv = (NVDriver*) calloc(1, sizeof(NVDriver));
    if (drv == NULL) {
        pthread_mutex_lock(&concurrency_mutex);
        if (instance_acquired) {
            instances--;
            LOG("Init failed on calloc, rolled back instances to %d (%d max)", instances, max_instances);
        }
        pthread_mutex_unlock(&concurrency_mutex);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    ctx->pDriverData = drv;

    drv->cu = cu;
    drv->cv = cv;
    drv->enableNvenc = nvEncodeRequested();
    drv->useCorrectNV12Format = true;
    drv->allowDirectDmabufCudaImport = false;
    drv->allowDmabufExportIoctl = true;
    drv->cudaGpuId = gpu;
    //make sure that we want the default GPU, and that a DRM fd that we care about is passed in
    drv->drmFd = drmFd;
    drv->maxDetachedBackingImageBytes =
        parseEnvU64("NVD_MAX_DETACHED_BACKING_IMAGE_BYTES", defaultMaxDetachedBackingImageBytes(drv->cudaGpuId));
    drv->maxDetachedBackingImages =
        (uint32_t) parseEnvU64("NVD_MAX_DETACHED_BACKING_IMAGES", DEFAULT_MAX_DETACHED_BACKING_IMAGES);

    nvStatsInit(drv);

    if (backend == EGL) {
        LOG("Selecting EGL backend");
        drv->backend = &EGL_BACKEND;
    } else if (backend == DIRECT) {
        LOG("Selecting Direct backend");
        drv->backend = &DIRECT_BACKEND;
    }

    ctx->max_profiles = MAX_PROFILES;
    ctx->max_entrypoints = 3;
    ctx->max_attributes = 8;
    ctx->max_display_attributes = 1;
    ctx->max_image_formats = ARRAY_SIZE(formatsInfo) - 1;
    ctx->max_subpic_formats = 1;

    if (backend == DIRECT) {
        ctx->str_vendor = drv->enableNvenc
            ? "VA-API NVDEC/NVENC driver [direct backend]"
            : "VA-API NVDEC driver [direct backend]";
    } else if (backend == EGL) {
        ctx->str_vendor = drv->enableNvenc
            ? "VA-API NVDEC/NVENC driver [egl backend]"
            : "VA-API NVDEC driver [egl backend]";
    }

    pthread_mutexattr_t attrib;
    pthread_mutexattr_init(&attrib);
    pthread_mutexattr_settype(&attrib, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&drv->objectCreationMutex, &attrib);
    pthread_mutex_init(&drv->imagesMutex, &attrib);
    pthread_mutex_init(&drv->exportMutex, NULL);

    if (!drv->backend->initExporter(drv)) {
        LOG("Exporter failed");
        pthread_mutex_lock(&concurrency_mutex);
        if (instance_acquired) {
            instances--;
            LOG("Init failed in initExporter, rolled back instances to %d (%d max)", instances, max_instances);
        }
        pthread_mutex_unlock(&concurrency_mutex);
        free(drv);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    if (!initCudaContext(drv)) {
        drv->backend->releaseExporter(drv);
        pthread_mutex_lock(&concurrency_mutex);
        if (instance_acquired) {
            instances--;
            LOG("Init failed in CUDA context setup, rolled back instances to %d (%d max)", instances, max_instances);
        }
        pthread_mutex_unlock(&concurrency_mutex);
        free(drv);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    probeEncodeSupport(drv);
    LOG(
        "driver init encode support: h264=%d h26410=%d h264444=%d hevc=%d hevc10=%d hevc422=%d hevc444=%d av1=%d av110=%d",
        drv->supportsEncodeH264,
        drv->supportsEncodeH26410Bit,
        drv->supportsEncodeH264444,
        drv->supportsEncodeHEVC,
        drv->supportsEncodeHEVC10Bit,
        drv->supportsEncodeHEVC422,
        drv->supportsEncodeHEVC444,
        drv->supportsEncodeAV1,
        drv->supportsEncodeAV110Bit
    );

    //CHECK_CUDA_RESULT_RETURN(cv->cuvidCtxLockCreate(&drv->vidLock, drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);

    nvQueryConfigProfiles2(ctx, drv->profiles, &drv->profileCount);

    if (drv->profileCount == 0) {
        LOG("Hardware doesn't seem to support profiles, bailing out");
        free(drv);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    *ctx->vtable = vtable;
    if (ctx->vtable_vpp != NULL) {
        *ctx->vtable_vpp = vtable_vpp;
    }
    return VA_STATUS_SUCCESS;
}

CudaFunctions *nvCudaFunctions(void) { return cu; }

uint32_t nvDriverInstanceCount(void) {
    pthread_mutex_lock(&concurrency_mutex);
    uint32_t count = instances;
    pthread_mutex_unlock(&concurrency_mutex);
    return count;
}
