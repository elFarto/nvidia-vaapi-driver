#define _GNU_SOURCE

#include "vabackend.h"
#include "backend-common.h"
#include "encode.h"
#include "encode-private.h"
#include "driver-private.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>

#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>
#include <va/va_enc_av1.h>

#include <unistd.h>
#include <dlfcn.h>

#ifndef CUDA_ARRAY3D_SURFACE_LDST
// nvEncodeAPI.h documents this flag for CUDAARRAY input, but the slim
// ffnvcodec dynlink headers used here do not always define it.
#define CUDA_ARRAY3D_SURFACE_LDST 0x02u
#endif

#define VA_ENC_PACKED_HEADER_MISC_MASK_VALUE 0x80000000u

static NvencFunctions *nv;
static pthread_mutex_t nvenc_loader_mutex = PTHREAD_MUTEX_INITIALIZER;

bool nvEncodeRequested(void) {
    const char *value = getenv("NVD_ENABLE_NVENC");
    return value != NULL && strcmp(value, "1") == 0;
}

static pthread_mutex_t encode_probe_cache_mutex = PTHREAD_MUTEX_INITIALIZER;

bool nvEnableExperimentalDirectEncodeCudaArrayNv12(void)
{
    return isTruthyEnv(getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAARRAY_NV12"));
}

#if NVENCAPI_MAJOR_VERSION >= 13
static bool nvEnableExperimentalDirectEncodeNv12ChromaOffsetIn(void)
{
    return isTruthyEnv(getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_NV12_CHROMA_OFFSET_IN"));
}
#endif

static long long nvParseSignedEnvOrDefault(const char *name, long long fallback)
{
    const char *value = getenv(name);
    char *end = NULL;
    long long parsed = 0;

    if (value == NULL || value[0] == '\0') {
        return fallback;
    }

    errno = 0;
    parsed = strtoll(value, &end, 0);
    if (errno != 0 || end == value || (end != NULL && *end != '\0')) {
        return fallback;
    }
    return parsed;
}

#if NVENCAPI_MAJOR_VERSION >= 13
static long long nvExperimentalDirectEncodeNv12ChromaOffsetInDeltaBytes(void)
{
    return nvParseSignedEnvOrDefault(
        "NVD_EXPERIMENTAL_DIRECT_ENCODE_NV12_CHROMA_OFFSET_IN_DELTA_BYTES",
        0
    );
}

static long long nvExperimentalDirectEncodeNv12ChromaOffsetInDeltaPitches(void)
{
    return nvParseSignedEnvOrDefault(
        "NVD_EXPERIMENTAL_DIRECT_ENCODE_NV12_CHROMA_OFFSET_IN_DELTA_PITCHES",
        0
    );
}

static long long nvExperimentalDirectEncodeNv12RegisterWidthDeltaPixels(void)
{
    return nvParseSignedEnvOrDefault(
        "NVD_EXPERIMENTAL_DIRECT_ENCODE_NV12_REGISTER_WIDTH_DELTA_PIXELS",
        0
    );
}

static uint32_t nvResolveExperimentalDirectEncodeNv12ChromaOffsetIn(
        const char *pathName,
        uint32_t baseOffset,
        uint32_t pitch)
{
    const long long deltaPitches =
        nvExperimentalDirectEncodeNv12ChromaOffsetInDeltaPitches();
    const long long deltaBytes =
        nvExperimentalDirectEncodeNv12ChromaOffsetInDeltaBytes();
    long long resolved =
        (long long) baseOffset +
        (deltaPitches * (long long) pitch) +
        deltaBytes;

    if (resolved < 0) {
        resolved = 0;
    } else if (resolved > (long long) UINT32_MAX) {
        resolved = (long long) UINT32_MAX;
    }

    LOG(
        "%s applying chromaOffsetIn[0]=%u base=%u pitch=%u delta_pitches=%lld delta_bytes=%lld",
        pathName,
        (uint32_t) resolved,
        baseOffset,
        pitch,
        deltaPitches,
        deltaBytes
    );
    return (uint32_t) resolved;
}
#endif

static uint32_t nvResolveExperimentalDirectEncodeNv12RegisterWidth(
        const char *pathName,
        uint32_t baseWidth)
{
    long long resolved =
        (long long) baseWidth +
        nvExperimentalDirectEncodeNv12RegisterWidthDeltaPixels();

    if (resolved < 2) {
        resolved = 2;
    } else if (resolved > (long long) UINT32_MAX) {
        resolved = (long long) UINT32_MAX;
    }

    // NV12 width should stay even.
    if ((resolved & 1ll) != 0) {
        if (resolved > 2) {
            resolved -= 1;
        } else {
            resolved += 1;
        }
    }

    LOG(
        "%s applying register width=%u base=%u delta_pixels=%lld",
        pathName,
        (uint32_t) resolved,
        baseWidth,
        nvExperimentalDirectEncodeNv12RegisterWidthDeltaPixels()
    );
    return (uint32_t) resolved;
}

static bool nvEnableExperimentalDirectEncodeCudaArrayTightRepackNv12(void)
{
    return isTruthyEnv(getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAARRAY_NV12_TIGHT_REPACK"));
}

bool nvEnableExperimentalDirectEncodeCudaPtrNv12(void)
{
    return isTruthyEnv(getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAPTR_NV12"));
}

static bool nvEnableExperimentalDirectEncodeCudaPtrTightRepackNv12(void)
{
    return isTruthyEnv(getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAPTR_NV12_TIGHT_REPACK"));
}

typedef enum {
    NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_AUTO = 0,
    NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_WHOLE_FRAME,
    NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_PER_PLANE,
} NvDirectEncodeTightRepackSourceMode;

static NvDirectEncodeTightRepackSourceMode nvDirectEncodeTightRepackSourceMode(void)
{
    const char *value =
        getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAPTR_NV12_TIGHT_REPACK_SOURCE");
    if (value == NULL || value[0] == '\0' || strcmp(value, "auto") == 0) {
        return NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_AUTO;
    }
    if (strcmp(value, "whole-frame") == 0 ||
        strcmp(value, "whole_frame") == 0 ||
        strcmp(value, "wholeframe") == 0) {
        return NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_WHOLE_FRAME;
    }
    if (strcmp(value, "per-plane") == 0 ||
        strcmp(value, "per_plane") == 0 ||
        strcmp(value, "perplane") == 0 ||
        strcmp(value, "plane") == 0) {
        return NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_PER_PLANE;
    }
    return NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_AUTO;
}

static NvDirectEncodeTightRepackSourceMode nvDirectEncodeCudaArrayTightRepackSourceMode(void)
{
    const char *value =
        getenv("NVD_EXPERIMENTAL_DIRECT_ENCODE_CUDAARRAY_NV12_TIGHT_REPACK_SOURCE");
    if (value == NULL || value[0] == '\0' || strcmp(value, "auto") == 0) {
        return NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_AUTO;
    }
    if (strcmp(value, "whole-frame") == 0 || strcmp(value, "whole_frame") == 0) {
        return NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_WHOLE_FRAME;
    }
    if (strcmp(value, "per-plane") == 0 || strcmp(value, "per_plane") == 0) {
        return NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_PER_PLANE;
    }
    return NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_AUTO;
}

static bool ensureDirectEncodeTightCudaArrayNv12(
        NVContext *nvCtx,
        NVSurface *surface);

static bool nvAllowImportedGpuCopyDirectEncodeCudaArrayNv12(void)
{
    return isTruthyEnv(getenv("NVD_EXPERIMENTAL_ALLOW_IMPORTED_GPU_COPY_DIRECT_ENCODE"));
}

static uint64_t encodeInputAllocCount;
static uint64_t encodeInputFreeCount;
static uint64_t encodeInputLiveBytes;
static uint64_t encodeInputPeakBytes;
static uint64_t nvencSessionOpenCount;
static uint64_t nvencSessionDestroyCount;
static uint64_t nvencSessionPeakLive;
static uint64_t nvencBitstreamCreateCount;
static uint64_t nvencBitstreamDestroyCount;
static uint64_t nvencBitstreamPeakLive;
static uint64_t nvencRegisteredCreateCount;
static uint64_t nvencRegisteredDestroyCount;
static uint64_t nvencRegisteredPeakLive;
static uint64_t nvencMappedCreateCount;
static uint64_t nvencMappedDestroyCount;
static uint64_t nvencMappedPeakLive;
static pthread_mutex_t nvencVisibleMemMutex = PTHREAD_MUTEX_INITIALIZER;
static long long nvencVisibleGlobalDeltaUsed;
static long long nvencVisibleGlobalPeakDeltaUsed;
static pthread_once_t cuda_ctx_sync_once = PTHREAD_ONCE_INIT;
typedef CUresult (CUDAAPI *tcuCtxSynchronize_local)(void);
static tcuCtxSynchronize_local optionalCuCtxSynchronize;

typedef struct {
    bool valid;
    int gpuId;
    bool supportsEncodeH264;
    bool supportsEncodeH26410Bit;
    bool supportsEncodeH264444;
    bool supportsEncodeHEVC;
    bool supportsEncodeAV1;
    bool supportsEncodeAV110Bit;
    bool supportsEncodeHEVC10Bit;
    bool supportsEncodeHEVC422;
    bool supportsEncodeHEVC444;
} EncodeProbeCache;

static EncodeProbeCache encodeProbeCache = {
    .valid = false
};

#define ENCODE_PROBE_CACHE_VERSION 1

static bool isH264EncodeProfile(VAProfile profile);

static bool isHEVCEncodeProfile(VAProfile profile);

static bool writeAllToFile(int fd, const void *ptr, size_t size);

void probeEncodeSupport(NVDriver *drv);

static size_t findAnnexBStartCode(const uint8_t *buf, size_t size, size_t pos, size_t *prefixBytes);

static bool nvDisableClientPackedHeaders(void)
{
    const char *enable = getenv("NVD_ENABLE_CLIENT_PACKED_HEADERS");
    if (isTruthyEnv(enable)) {
        return false;
    }

    return isTruthyEnv(getenv("NVD_DISABLE_CLIENT_PACKED_HEADERS"));
}

static const char *nvClientPackedHeadersPolicy(void)
{
    if (isTruthyEnv(getenv("NVD_ENABLE_CLIENT_PACKED_HEADERS"))) {
        return "client-enabled";
    }
    if (isTruthyEnv(getenv("NVD_DISABLE_CLIENT_PACKED_HEADERS"))) {
        return "nvenc-forced";
    }
    return "client-default";
}

static void noteEncodeInputAlloc(size_t bytes) {
    const uint64_t alloc = counterAdd(&encodeInputAllocCount, 1);
    const uint64_t liveBytes = counterAdd(&encodeInputLiveBytes, bytes);
    counterUpdatePeak(&encodeInputPeakBytes, liveBytes);
    (void) alloc;
}

static void noteEncodeInputFree(size_t bytes) {
    const uint64_t freeCount = counterAdd(&encodeInputFreeCount, 1);
    const uint64_t liveBytes = counterLoad(&encodeInputLiveBytes);
    if (bytes <= liveBytes) {
        (void) counterSub(&encodeInputLiveBytes, bytes);
    } else {
        __atomic_store_n(&encodeInputLiveBytes, 0, __ATOMIC_RELAXED);
    }
    (void) freeCount;
}

static const char *nvencStatusToString(NVENCSTATUS status) {
    switch (status) {
    case NV_ENC_SUCCESS:
        return "NV_ENC_SUCCESS";
    case NV_ENC_ERR_NO_ENCODE_DEVICE:
        return "NV_ENC_ERR_NO_ENCODE_DEVICE";
    case NV_ENC_ERR_UNSUPPORTED_DEVICE:
        return "NV_ENC_ERR_UNSUPPORTED_DEVICE";
    case NV_ENC_ERR_INVALID_ENCODERDEVICE:
        return "NV_ENC_ERR_INVALID_ENCODERDEVICE";
    case NV_ENC_ERR_INVALID_DEVICE:
        return "NV_ENC_ERR_INVALID_DEVICE";
    case NV_ENC_ERR_DEVICE_NOT_EXIST:
        return "NV_ENC_ERR_DEVICE_NOT_EXIST";
    case NV_ENC_ERR_INVALID_PTR:
        return "NV_ENC_ERR_INVALID_PTR";
    case NV_ENC_ERR_INVALID_EVENT:
        return "NV_ENC_ERR_INVALID_EVENT";
    case NV_ENC_ERR_INVALID_PARAM:
        return "NV_ENC_ERR_INVALID_PARAM";
    case NV_ENC_ERR_INVALID_CALL:
        return "NV_ENC_ERR_INVALID_CALL";
    case NV_ENC_ERR_OUT_OF_MEMORY:
        return "NV_ENC_ERR_OUT_OF_MEMORY";
    case NV_ENC_ERR_ENCODER_NOT_INITIALIZED:
        return "NV_ENC_ERR_ENCODER_NOT_INITIALIZED";
    case NV_ENC_ERR_UNSUPPORTED_PARAM:
        return "NV_ENC_ERR_UNSUPPORTED_PARAM";
    case NV_ENC_ERR_LOCK_BUSY:
        return "NV_ENC_ERR_LOCK_BUSY";
    case NV_ENC_ERR_NOT_ENOUGH_BUFFER:
        return "NV_ENC_ERR_NOT_ENOUGH_BUFFER";
    case NV_ENC_ERR_INVALID_VERSION:
        return "NV_ENC_ERR_INVALID_VERSION";
    case NV_ENC_ERR_MAP_FAILED:
        return "NV_ENC_ERR_MAP_FAILED";
    case NV_ENC_ERR_NEED_MORE_INPUT:
        return "NV_ENC_ERR_NEED_MORE_INPUT";
    case NV_ENC_ERR_ENCODER_BUSY:
        return "NV_ENC_ERR_ENCODER_BUSY";
    case NV_ENC_ERR_EVENT_NOT_REGISTERD:
        return "NV_ENC_ERR_EVENT_NOT_REGISTERD";
    case NV_ENC_ERR_GENERIC:
        return "NV_ENC_ERR_GENERIC";
    case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY:
        return "NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY";
    case NV_ENC_ERR_UNIMPLEMENTED:
        return "NV_ENC_ERR_UNIMPLEMENTED";
    case NV_ENC_ERR_RESOURCE_REGISTER_FAILED:
        return "NV_ENC_ERR_RESOURCE_REGISTER_FAILED";
    case NV_ENC_ERR_RESOURCE_NOT_REGISTERED:
        return "NV_ENC_ERR_RESOURCE_NOT_REGISTERED";
    case NV_ENC_ERR_RESOURCE_NOT_MAPPED:
        return "NV_ENC_ERR_RESOURCE_NOT_MAPPED";
    case NV_ENC_ERR_NEED_MORE_OUTPUT:
        return "NV_ENC_ERR_NEED_MORE_OUTPUT";
    default:
        return "NV_ENC_STATUS_UNKNOWN";
    }
}

static void initCudaCtxSynchronizeSymbol(void) {
    void *sym = dlsym(RTLD_DEFAULT, "cuCtxSynchronize");
    if (sym == NULL) {
        void *handle = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (handle != NULL) {
            sym = dlsym(handle, "cuCtxSynchronize");
        }
    }
    optionalCuCtxSynchronize = (tcuCtxSynchronize_local) sym;
}

static void noteNvencSessionOpen(void *encoder) {
    (void) encoder;
    const uint64_t create = counterAdd(&nvencSessionOpenCount, 1);
    const uint64_t destroy = counterLoad(&nvencSessionDestroyCount);
    const uint64_t live = create >= destroy ? create - destroy : 0;
    counterUpdatePeak(&nvencSessionPeakLive, live);
}

static void noteNvencSessionDestroy(void *encoder) {
    (void) encoder;
    const uint64_t destroy = counterAdd(&nvencSessionDestroyCount, 1);
    (void) destroy;
}

static void noteNvencBitstreamCreate(void *bitstream) {
    (void) bitstream;
    const uint64_t create = counterAdd(&nvencBitstreamCreateCount, 1);
    const uint64_t destroy = counterLoad(&nvencBitstreamDestroyCount);
    const uint64_t live = create >= destroy ? create - destroy : 0;
    counterUpdatePeak(&nvencBitstreamPeakLive, live);
}

static void noteNvencBitstreamDestroy(void *bitstream) {
    (void) bitstream;
    const uint64_t destroy = counterAdd(&nvencBitstreamDestroyCount, 1);
    (void) destroy;
}

static void noteNvencRegisteredCreate(void *registered) {
    (void) registered;
    const uint64_t create = counterAdd(&nvencRegisteredCreateCount, 1);
    const uint64_t destroy = counterLoad(&nvencRegisteredDestroyCount);
    const uint64_t live = create >= destroy ? create - destroy : 0;
    counterUpdatePeak(&nvencRegisteredPeakLive, live);
}

static void noteNvencRegisteredDestroy(void *registered) {
    (void) registered;
    const uint64_t destroy = counterAdd(&nvencRegisteredDestroyCount, 1);
    (void) destroy;
}

static void noteNvencMappedCreate(void *mapped) {
    (void) mapped;
    const uint64_t create = counterAdd(&nvencMappedCreateCount, 1);
    const uint64_t destroy = counterLoad(&nvencMappedDestroyCount);
    const uint64_t live = create >= destroy ? create - destroy : 0;
    counterUpdatePeak(&nvencMappedPeakLive, live);
}

static void noteNvencMappedDestroy(void *mapped) {
    (void) mapped;
    const uint64_t destroy = counterAdd(&nvencMappedDestroyCount, 1);
    (void) destroy;
}

static bool trackedNvencObjectsIdle(void) {
    const uint64_t sessionsOpen = counterLoad(&nvencSessionOpenCount);
    const uint64_t sessionsDestroy = counterLoad(&nvencSessionDestroyCount);
    const uint64_t bitstreamsCreate = counterLoad(&nvencBitstreamCreateCount);
    const uint64_t bitstreamsDestroy = counterLoad(&nvencBitstreamDestroyCount);
    const uint64_t registeredCreate = counterLoad(&nvencRegisteredCreateCount);
    const uint64_t registeredDestroy = counterLoad(&nvencRegisteredDestroyCount);
    const uint64_t mappedCreate = counterLoad(&nvencMappedCreateCount);
    const uint64_t mappedDestroy = counterLoad(&nvencMappedDestroyCount);

    return sessionsOpen == sessionsDestroy &&
           bitstreamsCreate == bitstreamsDestroy &&
           registeredCreate == registeredDestroy &&
           mappedCreate == mappedDestroy;
}

static unsigned long long hashString64(const char *value) {
    unsigned long long hash = 1469598103934665603ull;
    if (value == NULL) {
        return hash;
    }
    while (*value != '\0') {
        hash ^= (unsigned long long) (unsigned char) *value;
        hash *= 1099511628211ull;
        value++;
    }
    return hash;
}

static bool bytesToHexString(const uint8_t *bytes, size_t byteCount, char *out, size_t outSize) {
    static const char hexDigits[] = "0123456789abcdef";
    if (bytes == NULL || out == NULL) {
        return false;
    }
    if ((byteCount * 2) + 1 > outSize) {
        return false;
    }
    for (size_t i = 0; i < byteCount; i++) {
        out[(i * 2) + 0] = hexDigits[bytes[i] >> 4];
        out[(i * 2) + 1] = hexDigits[bytes[i] & 0x0f];
    }
    out[byteCount * 2] = '\0';
    return true;
}

static void sanitizeToken(char *token) {
    if (token == NULL) {
        return;
    }
    for (char *cursor = token; *cursor != '\0'; cursor++) {
        if (*cursor == '-' || *cursor == '_') {
            continue;
        }
        if (isalnum((unsigned char) *cursor)) {
            continue;
        }
        *cursor = '_';
    }
}

static bool buildCudaDeviceCacheToken(const NVDriver *drv, char *token, size_t tokenSize) {
    if (drv == NULL || token == NULL || tokenSize == 0) {
        return false;
    }
    token[0] = '\0';

    if (drv->cu != NULL && drv->cu->cuDeviceGet != NULL) {
        CUdevice device = 0;
        if (drv->cu->cuDeviceGet(&device, drv->cudaGpuId) == CUDA_SUCCESS) {
            CUuuid uuid = {0};
            if (drv->cu->cuDeviceGetUuid_v2 != NULL &&
                drv->cu->cuDeviceGetUuid_v2(&uuid, device) == CUDA_SUCCESS) {
                char uuidHex[(16 * 2) + 1];
                if (bytesToHexString((const uint8_t *) uuid.bytes, sizeof(uuid.bytes), uuidHex, sizeof(uuidHex))) {
                    const int written = snprintf(token, tokenSize, "uuid%s", uuidHex);
                    if (written > 0 && (size_t) written < tokenSize) {
                        return true;
                    }
                }
            }

            if (drv->cu->cuDeviceGetUuid != NULL &&
                drv->cu->cuDeviceGetUuid(&uuid, device) == CUDA_SUCCESS) {
                char uuidHex[(16 * 2) + 1];
                if (bytesToHexString((const uint8_t *) uuid.bytes, sizeof(uuid.bytes), uuidHex, sizeof(uuidHex))) {
                    const int written = snprintf(token, tokenSize, "uuid%s", uuidHex);
                    if (written > 0 && (size_t) written < tokenSize) {
                        return true;
                    }
                }
            }

            if (drv->cu->cuDeviceGetPCIBusId != NULL) {
                char pciBusId[32] = {0};
                if (drv->cu->cuDeviceGetPCIBusId(pciBusId, sizeof(pciBusId), device) == CUDA_SUCCESS) {
                    sanitizeToken(pciBusId);
                    const int written = snprintf(token, tokenSize, "pci%s", pciBusId);
                    if (written > 0 && (size_t) written < tokenSize) {
                        return true;
                    }
                }
            }
        }
    }

    const int written = snprintf(token, tokenSize, "idx%d", drv->cudaGpuId);
    return written > 0 && (size_t) written < tokenSize;
}

static bool ensureDirectoryRecursive(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return false;
    }

    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int) sizeof(tmp)) {
        return false;
    }

    const size_t len = strlen(tmp);
    if (len == 0) {
        return false;
    }
    if (len > 1 && tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }

    for (char *cursor = tmp + 1; *cursor != '\0'; cursor++) {
        if (*cursor != '/') {
            continue;
        }
        *cursor = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
            return false;
        }
        *cursor = '/';
    }

    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return false;
    }
    return true;
}

static bool buildEncodeProbePersistentCachePath(
    const NVDriver *drv,
    uint32_t negotiatedApiVersion,
    char *path,
    size_t pathSize
) {
    if (drv == NULL || path == NULL || pathSize == 0 || drv->nv == NULL ||
        drv->nv->NvEncodeAPICreateInstance == NULL) {
        return false;
    }

    const char *xdgCacheHome = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char cacheDir[PATH_MAX];
    if (xdgCacheHome != NULL && xdgCacheHome[0] != '\0') {
        if (snprintf(cacheDir, sizeof(cacheDir), "%s/nvidia-vaapi-driver", xdgCacheHome) >= (int) sizeof(cacheDir)) {
            return false;
        }
    } else if (home != NULL && home[0] != '\0') {
        if (snprintf(cacheDir, sizeof(cacheDir), "%s/.cache/nvidia-vaapi-driver", home) >= (int) sizeof(cacheDir)) {
            return false;
        }
    } else {
        return false;
    }

    if (!ensureDirectoryRecursive(cacheDir)) {
        return false;
    }

    Dl_info info;
    if (dladdr((void *) drv->nv->NvEncodeAPICreateInstance, &info) == 0 || info.dli_fname == NULL) {
        return false;
    }

    struct stat libStat;
    if (stat(info.dli_fname, &libStat) != 0) {
        return false;
    }

    const unsigned long long pathHash = hashString64(info.dli_fname);
    const unsigned long long libSize = (unsigned long long) libStat.st_size;
    const unsigned long long libMtime = (unsigned long long) libStat.st_mtime;

    char deviceToken[64] = {0};
    if (!buildCudaDeviceCacheToken(drv, deviceToken, sizeof(deviceToken))) {
        return false;
    }

    const int written = snprintf(
        path,
        pathSize,
        "%s/encode-probe-v%d-dev%s-gpu%d-api%u-lib%llx-%llu-%llu.cache",
        cacheDir,
        ENCODE_PROBE_CACHE_VERSION,
        deviceToken,
        drv->cudaGpuId,
        negotiatedApiVersion,
        pathHash,
        libSize,
        libMtime
    );
    return written > 0 && (size_t) written < pathSize;
}

static bool loadEncodeProbePersistentCache(const char *path, NVDriver *drv) {
    if (path == NULL || path[0] == '\0' || drv == NULL) {
        return false;
    }

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        return false;
    }

    unsigned int version = 0;
    int supportsEncodeH264 = 0;
    int supportsEncodeH26410Bit = 0;
    int supportsEncodeH264444 = 0;
    int supportsEncodeHEVC = 0;
    int supportsEncodeAV1 = 0;
    int supportsEncodeAV110Bit = 0;
    int supportsEncodeHEVC10Bit = 0;
    int supportsEncodeHEVC422 = 0;
    int supportsEncodeHEVC444 = 0;
    const int scanned = fscanf(
        fp,
        "version=%u h264=%d h26410=%d h264444=%d hevc=%d av1=%d av110=%d hevc10=%d hevc422=%d hevc444=%d",
        &version,
        &supportsEncodeH264,
        &supportsEncodeH26410Bit,
        &supportsEncodeH264444,
        &supportsEncodeHEVC,
        &supportsEncodeAV1,
        &supportsEncodeAV110Bit,
        &supportsEncodeHEVC10Bit,
        &supportsEncodeHEVC422,
        &supportsEncodeHEVC444
    );
    fclose(fp);

    if (scanned != 10 || version != ENCODE_PROBE_CACHE_VERSION) {
        return false;
    }

    drv->supportsEncodeH264 = supportsEncodeH264 != 0;
    drv->supportsEncodeH26410Bit = supportsEncodeH26410Bit != 0;
    drv->supportsEncodeH264444 = supportsEncodeH264444 != 0;
    drv->supportsEncodeHEVC = supportsEncodeHEVC != 0;
    drv->supportsEncodeAV1 = supportsEncodeAV1 != 0;
    drv->supportsEncodeAV110Bit = supportsEncodeAV110Bit != 0;
    drv->supportsEncodeHEVC10Bit = supportsEncodeHEVC10Bit != 0;
    drv->supportsEncodeHEVC422 = supportsEncodeHEVC422 != 0;
    drv->supportsEncodeHEVC444 = supportsEncodeHEVC444 != 0;
    return true;
}

static void storeEncodeProbePersistentCache(const char *path, const NVDriver *drv) {
    if (path == NULL || path[0] == '\0' || drv == NULL) {
        return;
    }

    char tmpPath[PATH_MAX];
    const int written = snprintf(tmpPath, sizeof(tmpPath), "%s.tmp.%d", path, (int) getpid());
    if (written <= 0 || (size_t) written >= sizeof(tmpPath)) {
        return;
    }

    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return;
    }

    char buffer[512];
    const int payloadSize = snprintf(
        buffer,
        sizeof(buffer),
        "version=%d h264=%d h26410=%d h264444=%d hevc=%d av1=%d av110=%d hevc10=%d hevc422=%d hevc444=%d\n",
        ENCODE_PROBE_CACHE_VERSION,
        drv->supportsEncodeH264 ? 1 : 0,
        drv->supportsEncodeH26410Bit ? 1 : 0,
        drv->supportsEncodeH264444 ? 1 : 0,
        drv->supportsEncodeHEVC ? 1 : 0,
        drv->supportsEncodeAV1 ? 1 : 0,
        drv->supportsEncodeAV110Bit ? 1 : 0,
        drv->supportsEncodeHEVC10Bit ? 1 : 0,
        drv->supportsEncodeHEVC422 ? 1 : 0,
        drv->supportsEncodeHEVC444 ? 1 : 0
    );
    if (payloadSize <= 0 || (size_t) payloadSize >= sizeof(buffer) ||
        !writeAllToFile(fd, buffer, (size_t) payloadSize)) {
        close(fd);
        unlink(tmpPath);
        return;
    }

    close(fd);
    if (rename(tmpPath, path) != 0) {
        unlink(tmpPath);
    }
}

static bool isEncodeProbeCacheEnabled(void) {
    const char *value = getenv("NVD_ENCODE_PROBE_CACHE");
    if (value == NULL) {
        return true;
    }
    return isTruthyEnv(value);
}

static bool writeAllToFile(int fd, const void *ptr, size_t size) {
    const uint8_t *cursor = (const uint8_t *) ptr;
    size_t remaining = size;
    while (remaining > 0) {
        ssize_t wrote = write(fd, cursor, remaining);
        if (wrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        cursor += (size_t) wrote;
        remaining -= (size_t) wrote;
    }
    return true;
}

static void appendCodecPackedHeaderNal(
    AppendableBuffer *ab,
    const uint8_t *buf,
    uint64_t size,
    size_t nalHeaderBytes,
    bool hasEmulationBytes
) {
    if (size == 0 || buf == NULL) {
        return;
    }

    if (hasEmulationBytes) {
        appendBuffer(ab, buf, size);
        return;
    }

    size_t prefixBytes = 0;
    if (size >= 4 &&
        buf[0] == 0x00 &&
        buf[1] == 0x00 &&
        buf[2] == 0x00 &&
        buf[3] == 0x01) {
        prefixBytes = 4;
    } else if (size >= 3 &&
               buf[0] == 0x00 &&
               buf[1] == 0x00 &&
               buf[2] == 0x01) {
        prefixBytes = 3;
    }

    if (prefixBytes > 0) {
        appendBuffer(ab, buf, prefixBytes);
    }

    const size_t availableNalHeaderBytes = size > prefixBytes
        ? size - prefixBytes
        : 0;
    const size_t copiedNalHeaderBytes =
        availableNalHeaderBytes < nalHeaderBytes ? availableNalHeaderBytes : nalHeaderBytes;
    if (copiedNalHeaderBytes > 0) {
        appendBuffer(ab, buf + prefixBytes, copiedNalHeaderBytes);
    }

    unsigned consecutiveZeros = 0;
    static const uint8_t kEmulationPreventionByte = 0x03;
    for (size_t i = prefixBytes + copiedNalHeaderBytes; i < size; ++i) {
        const uint8_t byte = buf[i];
        if (consecutiveZeros >= 2 && byte <= 0x03) {
            appendBuffer(ab, &kEmulationPreventionByte, 1);
            consecutiveZeros = 0;
        }
        appendBuffer(ab, &byte, 1);
        consecutiveZeros = (byte == 0x00) ? (consecutiveZeros + 1) : 0;
    }
}

static void appendCodecPackedHeaderBuffer(
    AppendableBuffer *ab,
    const uint8_t *buf,
    uint64_t size,
    size_t nalHeaderBytes,
    bool hasEmulationBytes
) {
    if (size == 0 || buf == NULL) {
        return;
    }

    if (hasEmulationBytes) {
        appendBuffer(ab, buf, size);
        return;
    }

    size_t prefixBytes = 0;
    size_t start = findAnnexBStartCode(buf, size, 0, &prefixBytes);
    if (start == size) {
        appendCodecPackedHeaderNal(ab, buf, size, nalHeaderBytes, false);
        return;
    }

    if (start > 0) {
        appendCodecPackedHeaderNal(ab, buf, start, nalHeaderBytes, false);
    }

    while (start < size) {
        const size_t nalStart = start + prefixBytes;
        size_t nextPrefixBytes = 0;
        const size_t nextStart = findAnnexBStartCode(buf, size, nalStart, &nextPrefixBytes);
        const size_t nalEnd = nextStart < size ? nextStart : size;
        if (start < nalEnd) {
            appendCodecPackedHeaderNal(
                ab,
                buf + start,
                nalEnd - start,
                nalHeaderBytes,
                false
            );
        }
        start = nextStart;
        prefixBytes = nextPrefixBytes;
    }
}

static void appendHevcPackedHeaderBuffer(
    AppendableBuffer *ab,
    const uint8_t *buf,
    uint64_t size,
    bool hasEmulationBytes
) {
    appendCodecPackedHeaderBuffer(ab, buf, size, 2, hasEmulationBytes);
}

static void appendH264PackedHeaderBuffer(
    AppendableBuffer *ab,
    const uint8_t *buf,
    uint64_t size,
    bool hasEmulationBytes
) {
    appendCodecPackedHeaderBuffer(ab, buf, size, 1, hasEmulationBytes);
}

static size_t findAnnexBStartCode(const uint8_t *buf, size_t size, size_t pos, size_t *prefixBytes) {
    for (size_t i = pos; i + 3 <= size; ++i) {
        if (buf[i] == 0x00 && buf[i + 1] == 0x00 && buf[i + 2] == 0x01) {
            *prefixBytes = 3;
            return i;
        }
        if (i + 4 <= size &&
            buf[i] == 0x00 &&
            buf[i + 1] == 0x00 &&
            buf[i + 2] == 0x00 &&
            buf[i + 3] == 0x01) {
            *prefixBytes = 4;
            return i;
        }
    }

    return size;
}

static void notePackedHeaderNalType(NVContext *nvCtx, const uint8_t *nal, size_t size) {
    if (size == 0) {
        return;
    }

    if (isH264EncodeProfile(nvCtx->profile)) {
        const uint8_t nalType = nal[0] & 0x1f;
        if (nalType == 7) {
            nvCtx->encode->encodePackedHeaderHasSequence = true;
        } else if (nalType == 8) {
            nvCtx->encode->encodePackedHeaderHasPicture = true;
        }
    } else if (isHEVCEncodeProfile(nvCtx->profile) && size >= 2) {
        const uint8_t nalType = (nal[0] >> 1) & 0x3f;
        if (nalType == 32 || nalType == 33) {
            nvCtx->encode->encodePackedHeaderHasSequence = true;
        } else if (nalType == 34) {
            nvCtx->encode->encodePackedHeaderHasPicture = true;
        }
    }
}

static void notePackedHeaderContents(
    NVContext *nvCtx,
    uint32_t headerType,
    const uint8_t *buf,
    size_t size
) {
    const bool hadSequence = nvCtx->encode->encodePackedHeaderHasSequence;
    const bool hadPicture = nvCtx->encode->encodePackedHeaderHasPicture;
    size_t prefixBytes = 0;
    size_t start = findAnnexBStartCode(buf, size, 0, &prefixBytes);

    if (start == size) {
        notePackedHeaderNalType(nvCtx, buf, size);
    } else {
        while (start < size) {
            const size_t nalStart = start + prefixBytes;
            size_t nextPrefixBytes = 0;
            const size_t nextStart = findAnnexBStartCode(buf, size, nalStart, &nextPrefixBytes);
            const size_t nalEnd = nextStart < size ? nextStart : size;
            if (nalStart < nalEnd) {
                notePackedHeaderNalType(nvCtx, buf + nalStart, nalEnd - nalStart);
            }
            start = nextStart;
            prefixBytes = nextPrefixBytes;
        }
    }

    if (nvCtx->encode->encodePackedHeaderHasSequence == hadSequence &&
        nvCtx->encode->encodePackedHeaderHasPicture == hadPicture) {
        if (headerType == VAEncPackedHeaderSequence) {
            nvCtx->encode->encodePackedHeaderHasSequence = true;
        } else if (headerType == VAEncPackedHeaderPicture) {
            nvCtx->encode->encodePackedHeaderHasPicture = true;
        }
    }
}

static bool guidEqual(const GUID *a, const GUID *b) {
    return a->Data1 == b->Data1 &&
           a->Data2 == b->Data2 &&
           a->Data3 == b->Data3 &&
           memcmp(a->Data4, b->Data4, sizeof(a->Data4)) == 0;
}

static bool isH264EncodeProfile(VAProfile profile) {
    return profile == VAProfileH264ConstrainedBaseline ||
           profile == VAProfileH264Main ||
           profile == VAProfileH264High ||
           profile == NV_VA_PROFILE_H264_HIGH10;
}

static bool isHEVCEncodeProfile(VAProfile profile) {
    return profile == VAProfileHEVCMain ||
           profile == VAProfileHEVCMain10 ||
           profile == VAProfileHEVCMain422_10 ||
           profile == VAProfileHEVCMain12 ||
           profile == VAProfileHEVCMain444 ||
           profile == VAProfileHEVCMain444_10 ||
           profile == VAProfileHEVCMain444_12;
}

static bool isHEVC422EncodeProfile(VAProfile profile) {
    return profile == VAProfileHEVCMain422_10;
}

static bool isHEVC444EncodeProfile(VAProfile profile) {
    return profile == VAProfileHEVCMain444 ||
           profile == VAProfileHEVCMain444_10 ||
           profile == VAProfileHEVCMain444_12;
}

static bool isAV1EncodeProfile(VAProfile profile) {
    return profile == VAProfileAV1Profile0;
}

static bool isEncodeProfile(VAProfile profile) {
    return isH264EncodeProfile(profile) ||
           isHEVCEncodeProfile(profile) ||
           isAV1EncodeProfile(profile);
}

bool isEncodeProfileSupportedByDriver(const NVDriver *drv, VAProfile profile) {
    if (!drv->enableNvenc) {
        return false;
    }
    if (profile == NV_VA_PROFILE_H264_HIGH10) {
#if NVENCAPI_MAJOR_VERSION >= 13
        return drv->supportsEncodeH264 && drv->supportsEncodeH26410Bit;
#else
        return false;
#endif
    }

    if (isH264EncodeProfile(profile)) {
        return drv->supportsEncodeH264;
    }
    if (isHEVCEncodeProfile(profile)) {
        if (!drv->supportsEncodeHEVC) {
            return false;
        }

        switch (profile) {
        case VAProfileHEVCMain:
            return true;
        case VAProfileHEVCMain10:
            return drv->supportsEncodeHEVC10Bit;
        case VAProfileHEVCMain422_10:
            return drv->supportsEncodeHEVC10Bit && drv->supportsEncodeHEVC422;
        case VAProfileHEVCMain12:
            // NVENC does not expose HEVC 12-bit encode in the public API.
            return false;
        case VAProfileHEVCMain444:
            return drv->supportsEncodeHEVC444;
        case VAProfileHEVCMain444_10:
            return drv->supportsEncodeHEVC444 && drv->supportsEncodeHEVC10Bit;
        case VAProfileHEVCMain444_12:
            return false;
        default:
            return false;
        }
    }
    if (isAV1EncodeProfile(profile)) {
        return drv->supportsEncodeAV1;
    }

    return false;
}

bool isEncodeEntrypoint(VAEntrypoint entrypoint) {
    return entrypoint == VAEntrypointEncSlice;
}

static size_t countOtherLiveCodecContextsLocked(NVDriver *drv, VAGenericID excludeContextId) {
    size_t count = 0;

    ARRAY_FOR_EACH(Object, o, &drv->objects)
        if (o->type != OBJECT_TYPE_CONTEXT || o->id == excludeContextId || o->obj == NULL) {
            continue;
        }

        NVContext *otherCtx = (NVContext *) o->obj;
        if (isVideoProcEntrypoint(otherCtx->entrypoint)) {
            continue;
        }

        count++;
    END_FOR_EACH

    return count;
}

static const char *getEncodeCodecName(VAProfile profile) {
    if (isH264EncodeProfile(profile)) {
        return "H.264";
    }
    if (isHEVCEncodeProfile(profile)) {
        return "HEVC";
    }
    if (isAV1EncodeProfile(profile)) {
        return "AV1";
    }

    return "unknown";
}

static GUID vaProfileToEncodeGuid(VAProfile profile) {
    if (isHEVCEncodeProfile(profile)) {
        return NV_ENC_CODEC_HEVC_GUID;
    }
    if (isAV1EncodeProfile(profile)) {
        return NV_ENC_CODEC_AV1_GUID;
    }

    return NV_ENC_CODEC_H264_GUID;
}

static GUID vaProfileToEncodeProfileGuid(VAProfile profile, NV_ENC_BUFFER_FORMAT inputFmt) {
    if (profile == NV_VA_PROFILE_H264_HIGH10) {
#if NVENCAPI_MAJOR_VERSION >= 13
        return NV_ENC_H264_PROFILE_HIGH_10_GUID;
#else
        return NV_ENC_CODEC_PROFILE_AUTOSELECT_GUID;
#endif
    }

    switch (profile) {
    case VAProfileH264ConstrainedBaseline:
        return NV_ENC_H264_PROFILE_BASELINE_GUID;
    case VAProfileH264Main:
        return NV_ENC_H264_PROFILE_MAIN_GUID;
    case VAProfileH264High:
        if (inputFmt == NV_ENC_BUFFER_FORMAT_YUV444 ||
            inputFmt == NV_ENC_BUFFER_FORMAT_YUV444_10BIT) {
            return NV_ENC_H264_PROFILE_HIGH_444_GUID;
        }
        return NV_ENC_H264_PROFILE_HIGH_GUID;
    case VAProfileHEVCMain:
        return NV_ENC_HEVC_PROFILE_MAIN_GUID;
    case VAProfileHEVCMain10:
        return NV_ENC_HEVC_PROFILE_MAIN10_GUID;
    case VAProfileHEVCMain422_10:
    case VAProfileHEVCMain12:
    case VAProfileHEVCMain444:
    case VAProfileHEVCMain444_10:
    case VAProfileHEVCMain444_12:
        return NV_ENC_HEVC_PROFILE_FREXT_GUID;
    case VAProfileAV1Profile0:
        return NV_ENC_AV1_PROFILE_MAIN_GUID;
    default:
        return NV_ENC_CODEC_PROFILE_AUTOSELECT_GUID;
    }
}

static NV_ENC_BUFFER_FORMAT encodeProfileToInputBufferFormat(VAProfile profile) {
    if (profile == NV_VA_PROFILE_H264_HIGH10) {
        return NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
    }

    switch (profile) {
    case VAProfileHEVCMain422_10:
#if NVENCAPI_MAJOR_VERSION >= 13
        return NV_ENC_BUFFER_FORMAT_P210;
#else
        return NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
#endif
    case VAProfileHEVCMain10:
    case VAProfileHEVCMain12:
        return NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
    case VAProfileHEVCMain444:
        return NV_ENC_BUFFER_FORMAT_YUV444;
    case VAProfileHEVCMain444_10:
    case VAProfileHEVCMain444_12:
        return NV_ENC_BUFFER_FORMAT_YUV444_10BIT;
    default:
        return NV_ENC_BUFFER_FORMAT_NV12;
    }
}

static NV_ENC_BUFFER_FORMAT surfaceFormatToEncodeInputBufferFormat(
    cudaVideoSurfaceFormat surfaceFormat,
    cudaVideoChromaFormat chromaFormat,
    int bitDepth
) {
    (void)chromaFormat;
    switch (surfaceFormat) {
    case cudaVideoSurfaceFormat_NV12:
        return NV_ENC_BUFFER_FORMAT_NV12;
#if NVENCAPI_MAJOR_VERSION >= 13
    case cudaVideoSurfaceFormat_NV16:
        return NV_ENC_BUFFER_FORMAT_NV16;
#endif
    case cudaVideoSurfaceFormat_P016:
        return bitDepth > 8 ? NV_ENC_BUFFER_FORMAT_YUV420_10BIT : NV_ENC_BUFFER_FORMAT_NV12;
#if NVENCAPI_MAJOR_VERSION >= 13
    case cudaVideoSurfaceFormat_P216:
        return bitDepth > 8 ? NV_ENC_BUFFER_FORMAT_P210 : NV_ENC_BUFFER_FORMAT_NV16;
#endif
    case cudaVideoSurfaceFormat_YUV444:
        return NV_ENC_BUFFER_FORMAT_YUV444;
    case cudaVideoSurfaceFormat_YUV444_16Bit:
        return NV_ENC_BUFFER_FORMAT_YUV444_10BIT;
    default:
        return NV_ENC_BUFFER_FORMAT_NV12;
    }
}

static uint32_t encodeProfileToRtFormatMask(const NVDriver *drv, VAProfile profile) {
    if (profile == NV_VA_PROFILE_H264_HIGH10) {
        return drv->supportsEncodeH26410Bit ? VA_RT_FORMAT_YUV420_10 : 0;
    }

    switch (profile) {
    case VAProfileH264ConstrainedBaseline:
    case VAProfileH264Main:
        return VA_RT_FORMAT_YUV420;
    case VAProfileH264High:
        return VA_RT_FORMAT_YUV420 |
               (drv->supportsEncodeH264444 ? VA_RT_FORMAT_YUV444 : 0);
    case VAProfileHEVCMain10:
        return VA_RT_FORMAT_YUV420_10;
    case VAProfileHEVCMain422_10:
        return drv->supportsEncodeHEVC422 ? VA_RT_FORMAT_YUV422_10 : 0;
    case VAProfileHEVCMain12:
        return VA_RT_FORMAT_YUV420_12;
    case VAProfileHEVCMain444:
        return VA_RT_FORMAT_YUV444;
    case VAProfileHEVCMain444_10:
        return VA_RT_FORMAT_YUV444_10;
    case VAProfileHEVCMain444_12:
        return VA_RT_FORMAT_YUV444_12;
    case VAProfileAV1Profile0:
        return VA_RT_FORMAT_YUV420 |
               (drv->supportsEncodeAV110Bit ? VA_RT_FORMAT_YUV420_10 : 0);
    default:
        return VA_RT_FORMAT_YUV420;
    }
}

static uint32_t encodeProfileToDefaultRtFormat(VAProfile profile) {
    if (profile == NV_VA_PROFILE_H264_HIGH10) {
        return VA_RT_FORMAT_YUV420_10;
    }

    switch (profile) {
    case VAProfileH264ConstrainedBaseline:
    case VAProfileH264Main:
    case VAProfileH264High:
    case VAProfileHEVCMain:
    case VAProfileAV1Profile0:
        return VA_RT_FORMAT_YUV420;
    case VAProfileHEVCMain10:
        return VA_RT_FORMAT_YUV420_10;
    case VAProfileHEVCMain422_10:
        return VA_RT_FORMAT_YUV422_10;
    case VAProfileHEVCMain12:
        return VA_RT_FORMAT_YUV420_12;
    case VAProfileHEVCMain444:
        return VA_RT_FORMAT_YUV444;
    case VAProfileHEVCMain444_10:
        return VA_RT_FORMAT_YUV444_10;
    case VAProfileHEVCMain444_12:
        return VA_RT_FORMAT_YUV444_12;
    default:
        return VA_RT_FORMAT_YUV420;
    }
}

static uint32_t pickEncodeRtFormatFromMask(VAProfile profile, uint32_t requestedMask) {
    const uint32_t defaultRtFormat = encodeProfileToDefaultRtFormat(profile);
    if ((requestedMask & defaultRtFormat) != 0) {
        return defaultRtFormat;
    }

    static const uint32_t kFallbackOrder[] = {
        VA_RT_FORMAT_YUV444_12,
        VA_RT_FORMAT_YUV444_10,
        VA_RT_FORMAT_YUV444,
        VA_RT_FORMAT_YUV422_12,
        VA_RT_FORMAT_YUV422_10,
        VA_RT_FORMAT_YUV422,
        VA_RT_FORMAT_YUV420_12,
        VA_RT_FORMAT_YUV420_10,
        VA_RT_FORMAT_YUV420
    };
    for (uint32_t i = 0; i < ARRAY_SIZE(kFallbackOrder); i++) {
        if ((requestedMask & kFallbackOrder[i]) != 0) {
            return kFallbackOrder[i];
        }
    }

    return 0;
}

static bool configureEncodeConfigForRtFormat(
    NVConfig *cfg,
    VAProfile profile,
    uint32_t requestedRtFormat
) {
    cfg->chromaFormat = cudaVideoChromaFormat_420;
    cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
    cfg->bitDepth = 8;

    if (isHEVCEncodeProfile(profile)) {
        if ((requestedRtFormat & VA_RT_FORMAT_YUV422_10) != 0) {
#if NVENCAPI_MAJOR_VERSION >= 13
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P216;
            cfg->chromaFormat = cudaVideoChromaFormat_422;
            cfg->bitDepth = 10;
            return true;
#else
            return false;
#endif
        }
        if ((requestedRtFormat & VA_RT_FORMAT_YUV422) != 0) {
#if NVENCAPI_MAJOR_VERSION >= 13
            cfg->surfaceFormat = cudaVideoSurfaceFormat_NV16;
            cfg->chromaFormat = cudaVideoChromaFormat_422;
            cfg->bitDepth = 8;
            return true;
#else
            return false;
#endif
        }
        if ((requestedRtFormat & VA_RT_FORMAT_YUV444_12) != 0) {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 12;
            return true;
        }
        if ((requestedRtFormat & VA_RT_FORMAT_YUV444_10) != 0) {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 10;
            return true;
        }
        if ((requestedRtFormat & VA_RT_FORMAT_YUV444) != 0) {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 8;
            return true;
        }
        if ((requestedRtFormat & VA_RT_FORMAT_YUV420_12) != 0) {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->chromaFormat = cudaVideoChromaFormat_420;
            cfg->bitDepth = 12;
            return true;
        }
        if ((requestedRtFormat & VA_RT_FORMAT_YUV420_10) != 0) {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->chromaFormat = cudaVideoChromaFormat_420;
            cfg->bitDepth = 10;
            return true;
        }
        cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
        cfg->chromaFormat = cudaVideoChromaFormat_420;
        cfg->bitDepth = 8;
        return true;
    }

    if (profile == VAProfileAV1Profile0) {
        if ((requestedRtFormat & VA_RT_FORMAT_YUV420_10) != 0) {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
            cfg->chromaFormat = cudaVideoChromaFormat_420;
            cfg->bitDepth = 10;
        } else {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
            cfg->chromaFormat = cudaVideoChromaFormat_420;
            cfg->bitDepth = 8;
        }
        return true;
    }

    if (profile == NV_VA_PROFILE_H264_HIGH10) {
        if ((requestedRtFormat & VA_RT_FORMAT_YUV420_10) == 0) {
            return false;
        }
        cfg->surfaceFormat = cudaVideoSurfaceFormat_P016;
        cfg->chromaFormat = cudaVideoChromaFormat_420;
        cfg->bitDepth = 10;
        return true;
    }

    if (profile == VAProfileH264High) {
        if ((requestedRtFormat & VA_RT_FORMAT_YUV444) != 0) {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_YUV444;
            cfg->chromaFormat = cudaVideoChromaFormat_444;
            cfg->bitDepth = 8;
        } else {
            cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
            cfg->chromaFormat = cudaVideoChromaFormat_420;
            cfg->bitDepth = 8;
        }
        return true;
    }

    // H.264 baseline/main are limited to NV12 8-bit.
    cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
    cfg->chromaFormat = cudaVideoChromaFormat_420;
    cfg->bitDepth = 8;
    return true;
}

static uint32_t encodeProfileToPackedHeaderMask(VAProfile profile) {
    if (!nvDisableClientPackedHeaders() &&
        (isH264EncodeProfile(profile) || isHEVCEncodeProfile(profile))) {
        return VA_ENC_PACKED_HEADER_SEQUENCE |
               VA_ENC_PACKED_HEADER_PICTURE |
               VA_ENC_PACKED_HEADER_RAW_DATA;
    }
    return VA_ENC_PACKED_HEADER_NONE;
}

static uint32_t encodeHevcFeaturesAttribValue(void) {
    VAConfigAttribValEncHEVCFeatures features = {0};

    // Conservative feature advertising: expose only capabilities known to be
    // consumed by the current NVENC path without extra parameter handling.
    features.bits.sao = VA_FEATURE_SUPPORTED;
    features.bits.temporal_mvp = VA_FEATURE_SUPPORTED;
    features.bits.strong_intra_smoothing = VA_FEATURE_SUPPORTED;
    features.bits.dependent_slices = VA_FEATURE_SUPPORTED;
    features.bits.sign_data_hiding = VA_FEATURE_SUPPORTED;
    features.bits.constrained_intra_pred = VA_FEATURE_SUPPORTED;
    features.bits.weighted_prediction = VA_FEATURE_SUPPORTED;
    features.bits.deblocking_filter_disable = VA_FEATURE_SUPPORTED;

    return features.value;
}

static uint32_t encodeHevcBlockSizesAttribValue(void) {
    VAConfigAttribValEncHEVCBlockSizes blockSizes = {0};

    // Match ffmpeg's previous guessed defaults used with this driver:
    // CTU 32x32 and min CB 16x16.
    blockSizes.bits.log2_max_coding_tree_block_size_minus3 = 2;    // 32x32
    blockSizes.bits.log2_min_coding_tree_block_size_minus3 = 2;    // 32x32
    blockSizes.bits.log2_min_luma_coding_block_size_minus3 = 1;    // 16x16
    blockSizes.bits.log2_max_luma_transform_block_size_minus2 = 3; // 32x32
    blockSizes.bits.log2_min_luma_transform_block_size_minus2 = 0; // 4x4
    blockSizes.bits.max_max_transform_hierarchy_depth_inter = 0;
    blockSizes.bits.min_max_transform_hierarchy_depth_inter = 0;
    blockSizes.bits.max_max_transform_hierarchy_depth_intra = 0;
    blockSizes.bits.min_max_transform_hierarchy_depth_intra = 0;
    blockSizes.bits.log2_max_pcm_coding_block_size_minus3 = 2;     // 32x32
    blockSizes.bits.log2_min_pcm_coding_block_size_minus3 = 1;     // 16x16

    return blockSizes.value;
}

static bool checkNvencStatus(NVENCSTATUS status, const char *func) {
    if (status == NV_ENC_SUCCESS) {
        return true;
    }

    LOG("NVENC call failed: %s -> %d (%s)", func, status, nvencStatusToString(status));
    return false;
}

static uint32_t compactNvencVersionFromApiVersion(uint32_t apiVersion) {
    const uint32_t major = apiVersion & 0xffu;
    const uint32_t minor = (apiVersion >> 24) & 0xffu;
    return (major << 4) | (minor & 0xfu);
}

static uint32_t apiVersionFromCompactNvencVersion(uint32_t compactVersion) {
    const uint32_t major = (compactVersion >> 4) & 0xffu;
    const uint32_t minor = compactVersion & 0xfu;
    return (major & 0xffu) | ((minor & 0xffu) << 24);
}

static uint32_t nvencStructVersionForApi(uint32_t structVersion, uint32_t apiVersion) {
    const uint32_t clearMask = 0xffu | 0x0f000000u;
    return (structVersion & ~clearMask) | (apiVersion & clearMask);
}

static uint32_t negotiateNvencApiVersion(NVDriver *drv, const char *reason) {
    const uint32_t headerApiVersion = NVENCAPI_VERSION;
    const uint32_t headerCompactVersion = compactNvencVersionFromApiVersion(headerApiVersion);
    if (drv == NULL || drv->nv == NULL || drv->nv->NvEncodeAPIGetMaxSupportedVersion == NULL) {
        LOG(
            "NVENC API negotiation (%s): max-version query unavailable, using header version=%u.%u",
            reason,
            NVENCAPI_MAJOR_VERSION,
            NVENCAPI_MINOR_VERSION
        );
        return headerApiVersion;
    }

    uint32_t maxSupportedCompactVersion = 0;
    if (!checkNvencStatus(
            drv->nv->NvEncodeAPIGetMaxSupportedVersion(&maxSupportedCompactVersion),
            "NvEncodeAPIGetMaxSupportedVersion")) {
        LOG(
            "NVENC API negotiation (%s): max-version query failed, using header version=%u.%u",
            reason,
            NVENCAPI_MAJOR_VERSION,
            NVENCAPI_MINOR_VERSION
        );
        return headerApiVersion;
    }

    const uint32_t selectedCompactVersion =
        headerCompactVersion <= maxSupportedCompactVersion
            ? headerCompactVersion
            : maxSupportedCompactVersion;
    const uint32_t selectedApiVersion = apiVersionFromCompactNvencVersion(selectedCompactVersion);

    LOG(
        "NVENC API negotiation (%s): header=%u.%u max=%u.%u selected=%u.%u",
        reason,
        (unsigned int) ((headerCompactVersion >> 4) & 0xffu),
        (unsigned int) (headerCompactVersion & 0xfu),
        (unsigned int) ((maxSupportedCompactVersion >> 4) & 0xffu),
        (unsigned int) (maxSupportedCompactVersion & 0xfu),
        (unsigned int) ((selectedCompactVersion >> 4) & 0xffu),
        (unsigned int) (selectedCompactVersion & 0xfu)
    );

    return selectedApiVersion;
}

static NV_ENC_PARAMS_RC_MODE vaRateControlToNvencRateControl(uint32_t rateControl) {
    if (rateControl & VA_RC_CBR) {
        return NV_ENC_PARAMS_RC_CBR;
    }
    if (rateControl & VA_RC_VBR) {
        return NV_ENC_PARAMS_RC_VBR;
    }
    if (rateControl & VA_RC_CQP) {
        return NV_ENC_PARAMS_RC_CONSTQP;
    }

    return NV_ENC_PARAMS_RC_CBR;
}

static uint32_t sanitizeQp(uint32_t qp) {
    if (qp == 0) {
        return 0;
    }
    if (qp > 51) {
        return 51;
    }
    return qp;
}

static uint32_t clampQpToBounds(uint32_t qp, uint32_t minQp, uint32_t maxQp) {
    if (minQp != 0 && qp < minQp) {
        qp = minQp;
    }
    if (maxQp != 0 && qp > maxQp) {
        qp = maxQp;
    }
    return qp;
}

static void applyQpBoundsToRcParams(
    NV_ENC_RC_PARAMS *rcParams,
    uint32_t minQp,
    uint32_t maxQp,
    uint32_t initialQp,
    bool setInitialQp
) {
    if (minQp != 0) {
        rcParams->enableMinQP = 1;
        rcParams->minQP.qpInterP = minQp;
        rcParams->minQP.qpInterB = minQp;
        rcParams->minQP.qpIntra = minQp;
    }
    if (maxQp != 0) {
        rcParams->enableMaxQP = 1;
        rcParams->maxQP.qpInterP = maxQp;
        rcParams->maxQP.qpInterB = maxQp;
        rcParams->maxQP.qpIntra = maxQp;
    }
    if (setInitialQp) {
        rcParams->enableInitialRCQP = 1;
        rcParams->initialRCQP.qpInterP = initialQp;
        rcParams->initialRCQP.qpInterB = initialQp;
        rcParams->initialRCQP.qpIntra = initialQp;
    }
}

static void maybeSetEncodeInitialQpFromHint(NVContext *nvCtx, int32_t qpHint, const char *source) {
    if (nvCtx->encode->encodeSessionInitialized) {
        return;
    }
    if (nvCtx->encode->encodeInitialQpFromMisc) {
        return;
    }
    if (qpHint <= 0) {
        return;
    }

    const uint32_t qp = sanitizeQp((uint32_t) qpHint);
    if (qp == 0) {
        return;
    }
    if (nvCtx->encode->encodeInitialQp == qp) {
        return;
    }

    nvCtx->encode->encodeInitialQp = qp;
    LOG("updated encode initial QP from %s: hint=%d applied=%u", source, qpHint, qp);
}

static void configureConstQpForEncode(NVContext *nvCtx, NV_ENC_RC_PARAMS *rcParams) {
    const uint32_t defaultQp = 26;
    uint32_t qp = sanitizeQp(nvCtx->encode->encodeInitialQp);
    uint32_t minQp = sanitizeQp(nvCtx->encode->encodeMinQp);
    uint32_t maxQp = sanitizeQp(nvCtx->encode->encodeMaxQp);

    if (qp == 0) {
        qp = defaultQp;
    }
    if (minQp != 0 && maxQp != 0 && minQp > maxQp) {
        maxQp = minQp;
    }
    qp = clampQpToBounds(qp, minQp, maxQp);

    rcParams->constQP.qpInterP = qp;
    rcParams->constQP.qpInterB = qp;
    rcParams->constQP.qpIntra = qp;

    applyQpBoundsToRcParams(rcParams, minQp, maxQp, qp, nvCtx->encode->encodeInitialQp != 0);

    LOG(
        "configured CONSTQP: qp=%u initial_qp=%u min_qp=%u max_qp=%u",
        qp,
        nvCtx->encode->encodeInitialQp,
        nvCtx->encode->encodeMinQp,
        nvCtx->encode->encodeMaxQp
    );
}

static void configureQpBoundsForRateControl(NVContext *nvCtx, NV_ENC_RC_PARAMS *rcParams) {
    uint32_t minQp = sanitizeQp(nvCtx->encode->encodeMinQp);
    uint32_t maxQp = sanitizeQp(nvCtx->encode->encodeMaxQp);
    uint32_t initialQp = sanitizeQp(nvCtx->encode->encodeInitialQp);

    if (minQp != 0 && maxQp != 0 && minQp > maxQp) {
        maxQp = minQp;
    }
    if (initialQp != 0) {
        initialQp = clampQpToBounds(initialQp, minQp, maxQp);
    }

    applyQpBoundsToRcParams(rcParams, minQp, maxQp, initialQp, initialQp != 0);
    LOG(
        "configured RC QP bounds: initial_qp=%u min_qp=%u max_qp=%u",
        initialQp,
        minQp,
        maxQp
    );
}

static void configureEncodeRateControl(NVContext *nvCtx, NV_ENC_RC_PARAMS *rcParams) {
    rcParams->rateControlMode = vaRateControlToNvencRateControl(nvCtx->encode->encodeRateControl);
    if (rcParams->rateControlMode == NV_ENC_PARAMS_RC_CONSTQP) {
        configureConstQpForEncode(nvCtx, rcParams);
        return;
    }

    const uint32_t bitrate = nvCtx->encode->encodeBitrate > 0 ? nvCtx->encode->encodeBitrate : 4000000;
    uint32_t targetPercentage = nvCtx->encode->encodeTargetPercentage;
    if (targetPercentage == 0 || targetPercentage > 100) {
        targetPercentage = 100;
    }
    rcParams->maxBitRate = bitrate;
    rcParams->averageBitRate = bitrate;
    if (rcParams->rateControlMode == NV_ENC_PARAMS_RC_VBR) {
        const uint32_t average = (uint32_t)(((uint64_t)bitrate * targetPercentage) / 100);
        rcParams->averageBitRate = average > 0 ? average : bitrate;
    }
    configureQpBoundsForRateControl(nvCtx, rcParams);
}

static void setH264ConfigBitDepth(NV_ENC_CONFIG_H264 *h264Cfg, uint32_t bitDepthMinus8) {
#if NVENCAPI_MAJOR_VERSION >= 13
    const NV_ENC_BIT_DEPTH bitDepth =
        bitDepthMinus8 >= 2 ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
    h264Cfg->inputBitDepth = bitDepth;
    h264Cfg->outputBitDepth = bitDepth;
#else
    (void) h264Cfg;
    (void) bitDepthMinus8;
#endif
}

static void setHevcConfigBitDepth(NV_ENC_CONFIG_HEVC *hevcCfg, uint32_t bitDepthMinus8) {
#if NVENCAPI_MAJOR_VERSION >= 13
    const NV_ENC_BIT_DEPTH bitDepth =
        bitDepthMinus8 >= 2 ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
    hevcCfg->inputBitDepth = bitDepth;
    hevcCfg->outputBitDepth = bitDepth;
#else
    hevcCfg->pixelBitDepthMinus8 = bitDepthMinus8;
#endif
}

static void setAv1ConfigBitDepth(NV_ENC_CONFIG_AV1 *av1Cfg, uint32_t bitDepthMinus8) {
#if NVENCAPI_MAJOR_VERSION >= 13
    const NV_ENC_BIT_DEPTH bitDepth =
        bitDepthMinus8 >= 2 ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
    av1Cfg->inputBitDepth = bitDepth;
    av1Cfg->outputBitDepth = bitDepth;
#else
    av1Cfg->inputPixelBitDepthMinus8 = bitDepthMinus8;
    av1Cfg->pixelBitDepthMinus8 = bitDepthMinus8;
#endif
}

void clearCodedBuffer(NVBuffer *codedBuffer) {
    codedBuffer->codedSegment.size = 0;
    codedBuffer->codedSegment.bit_offset = 0;
    codedBuffer->codedSegment.status = 0;
    codedBuffer->codedSegment.reserved = 0;
    codedBuffer->codedSegment.buf = codedBuffer->codedData;
    codedBuffer->codedSegment.next = NULL;
}

bool ensureCodedDataBuffer(NVBuffer *codedBuffer, size_t required) {
    if (required <= codedBuffer->codedDataAllocated) {
        return true;
    }

    size_t allocateSize = required;
    if (allocateSize < 4096) {
        allocateSize = 4096;
    }

    LOG("resizing coded buffer from %zu to %zu bytes", codedBuffer->codedDataAllocated, allocateSize);

    void *newBuffer = memalign(16, allocateSize);
    if (newBuffer == NULL) {
        LOG("Unable to allocate coded buffer of %zu bytes", allocateSize);
        LOG("failed to allocate coded buffer of %zu bytes", allocateSize);
        return false;
    }

    if (codedBuffer->codedData != NULL && codedBuffer->codedSegment.size > 0) {
        memcpy(newBuffer, codedBuffer->codedData, codedBuffer->codedSegment.size);
    }
    free(codedBuffer->codedData);

    codedBuffer->codedData = newBuffer;
    codedBuffer->codedDataAllocated = allocateSize;
    codedBuffer->codedSegment.buf = codedBuffer->codedData;

    return true;
}

static bool clearP010EncodeInputPadding(
    NVContext *nvCtx,
    uint32_t copyHeightPixels,
    uint32_t copyWidthBytes,
    uint32_t chromaCopyHeight,
    size_t lumaPlaneBytes,
    bool is422
) {
    NVDriver *drv = nvCtx->drv;
    CudaFunctions *cu = drv->cu;
    const uint16_t lumaValue = (uint16_t)(940u << 6);
    const uint16_t chromaValue = (uint16_t)(512u << 6);
    const uint32_t lumaPlaneHeight = nvCtx->height;
    const uint32_t chromaPlaneHeight = is422 ? nvCtx->height : (nvCtx->height >> 1);
    const size_t pitch = nvCtx->encode->encodeInputPitch;
    const size_t tailBytes = pitch > copyWidthBytes ? (pitch - copyWidthBytes) : 0u;

    if ((pitch & 1u) != 0u) {
        LOG("unexpected odd encode input pitch for P010 clear: %zu", pitch);
        return false;
    }

    uint16_t *lumaRow = malloc(pitch);
    uint16_t *chromaRow = malloc(pitch);
    if (lumaRow == NULL || chromaRow == NULL) {
        free(lumaRow);
        free(chromaRow);
        LOG("failed to allocate temporary host rows for P010 padding clear");
        return false;
    }

    for (size_t i = 0; i < pitch / sizeof(uint16_t); i++) {
        lumaRow[i] = lumaValue;
        chromaRow[i] = chromaValue;
    }

    CUdeviceptr lumaBase = nvCtx->encode->encodeInputBuffer;
    CUdeviceptr chromaBase = nvCtx->encode->encodeInputBuffer + lumaPlaneBytes;

    for (uint32_t row = 0; row < copyHeightPixels && tailBytes > 0; row++) {
        CUdeviceptr dst = lumaBase + (CUdeviceptr)(row * pitch + copyWidthBytes);
        if (cu->cuMemcpyHtoDAsync != NULL) {
            CHECK_CUDA_RESULT_RETURN(
                cu->cuMemcpyHtoDAsync(dst, (const uint8_t *)lumaRow + copyWidthBytes, tailBytes, 0),
                false);
        } else {
            CHECK_CUDA_RESULT_RETURN(
                cu->cuMemcpyHtoD(dst, (const uint8_t *)lumaRow + copyWidthBytes, tailBytes),
                false);
        }
    }

    for (uint32_t row = copyHeightPixels; row < lumaPlaneHeight; row++) {
        CUdeviceptr dst = lumaBase + (CUdeviceptr)(row * pitch);
        if (cu->cuMemcpyHtoDAsync != NULL) {
            CHECK_CUDA_RESULT_RETURN(cu->cuMemcpyHtoDAsync(dst, lumaRow, pitch, 0), false);
        } else {
            CHECK_CUDA_RESULT_RETURN(cu->cuMemcpyHtoD(dst, lumaRow, pitch), false);
        }
    }

    for (uint32_t row = 0; row < chromaCopyHeight && tailBytes > 0; row++) {
        CUdeviceptr dst = chromaBase + (CUdeviceptr)(row * pitch + copyWidthBytes);
        if (cu->cuMemcpyHtoDAsync != NULL) {
            CHECK_CUDA_RESULT_RETURN(
                cu->cuMemcpyHtoDAsync(dst, (const uint8_t *)chromaRow + copyWidthBytes, tailBytes, 0),
                false);
        } else {
            CHECK_CUDA_RESULT_RETURN(
                cu->cuMemcpyHtoD(dst, (const uint8_t *)chromaRow + copyWidthBytes, tailBytes),
                false);
        }
    }

    for (uint32_t row = chromaCopyHeight; row < chromaPlaneHeight; row++) {
        CUdeviceptr dst = chromaBase + (CUdeviceptr)(row * pitch);
        if (cu->cuMemcpyHtoDAsync != NULL) {
            CHECK_CUDA_RESULT_RETURN(cu->cuMemcpyHtoDAsync(dst, chromaRow, pitch, 0), false);
        } else {
            CHECK_CUDA_RESULT_RETURN(cu->cuMemcpyHtoD(dst, chromaRow, pitch), false);
        }
    }

    free(lumaRow);
    free(chromaRow);
    return true;
}

static VAStatus applyH264EncodeCropping(NVContext *nvCtx, const VAEncSequenceParameterBufferH264 *seq) {
    if (!seq->frame_cropping_flag) {
        if (nvCtx->encode->encodeSessionInitialized && nvCtx->encode->encodeCropWidth != 0) {
            return (uint32_t)seq->picture_width_in_mbs * 16 == nvCtx->width &&
                   (uint32_t)seq->picture_height_in_mbs * 16 == nvCtx->height
                ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
        }
        nvCtx->encode->encodeCropWidth = nvCtx->encode->encodeCropHeight = 0;
        return VA_STATUS_SUCCESS;
    }

    // NVENC emits SPS cropping from the session's visible dimensions. Only
    // progressive, top-left input is supported by our staging-copy path.
    if (!seq->seq_fields.bits.frame_mbs_only_flag ||
        seq->frame_crop_left_offset != 0 || seq->frame_crop_top_offset != 0) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const uint32_t chroma = seq->seq_fields.bits.chroma_format_idc;
    const uint32_t cropUnitX = chroma == 0 || chroma == 3 ? 1 : 2;
    const uint32_t cropUnitY = chroma == 1 ? 2 : 1;
    const uint32_t codedWidth = (uint32_t)seq->picture_width_in_mbs * 16;
    const uint32_t codedHeight = (uint32_t)seq->picture_height_in_mbs * 16;
    const uint64_t cropX = (uint64_t)seq->frame_crop_right_offset * cropUnitX;
    const uint64_t cropY = (uint64_t)seq->frame_crop_bottom_offset * cropUnitY;
    if (cropX >= codedWidth || cropY >= codedHeight) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    const uint32_t visibleWidth = codedWidth - (uint32_t)cropX;
    const uint32_t visibleHeight = codedHeight - (uint32_t)cropY;
    if (nvCtx->encode->encodeSessionInitialized) {
        return visibleWidth == nvCtx->width && visibleHeight == nvCtx->height
            ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    if (visibleWidth > nvCtx->width || visibleHeight > nvCtx->height) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    nvCtx->encode->encodeCropWidth = visibleWidth;
    nvCtx->encode->encodeCropHeight = visibleHeight;
    return VA_STATUS_SUCCESS;
}

static bool copySurfaceToEncodeInputBuffer(NVContext *nvCtx, NVSurface *surface) {
    const unsigned long long startUs = nv_getmonotonic_us();
    if (surface->backingImage == NULL) {
        LOG("surface %p has no backing image", (void *) surface);
        return false;
    }

    const NV_ENC_BUFFER_FORMAT inputFmt =
        nvCtx->encode->encodeInputFormat != NV_ENC_BUFFER_FORMAT_UNDEFINED
            ? nvCtx->encode->encodeInputFormat
            : encodeProfileToInputBufferFormat(nvCtx->profile);
    nvCtx->encode->encodeInputFormat = inputFmt;

    bool is444 = false;
    bool is422 = false;
    uint32_t bytesPerSample = 1;
    uint32_t planeCount = 2;
    cudaVideoSurfaceFormat requiredSurfaceFormat = cudaVideoSurfaceFormat_NV12;

    switch (inputFmt) {
    case NV_ENC_BUFFER_FORMAT_NV12:
        requiredSurfaceFormat = cudaVideoSurfaceFormat_NV12;
        break;
    case NV_ENC_BUFFER_FORMAT_YUV420_10BIT:
        requiredSurfaceFormat = cudaVideoSurfaceFormat_P016;
        bytesPerSample = 2;
        break;
#if NVENCAPI_MAJOR_VERSION >= 13
    case NV_ENC_BUFFER_FORMAT_NV16:
        requiredSurfaceFormat = cudaVideoSurfaceFormat_NV16;
        is422 = true;
        break;
    case NV_ENC_BUFFER_FORMAT_P210:
        requiredSurfaceFormat = cudaVideoSurfaceFormat_P216;
        is422 = true;
        bytesPerSample = 2;
        break;
#endif
    case NV_ENC_BUFFER_FORMAT_YUV444:
        requiredSurfaceFormat = cudaVideoSurfaceFormat_YUV444;
        is444 = true;
        planeCount = 3;
        break;
    case NV_ENC_BUFFER_FORMAT_YUV444_10BIT:
        requiredSurfaceFormat = cudaVideoSurfaceFormat_YUV444_16Bit;
        is444 = true;
        bytesPerSample = 2;
        planeCount = 3;
        break;
    default:
        LOG("unsupported encode input buffer format=0x%x", inputFmt);
        return false;
    }

    const uint32_t srcOffsetX = 0;
    const uint32_t srcOffsetY = 0;
    const uint32_t copyWidthPixels = nvCtx->encode->encodeCropWidth != 0 ? nvCtx->width : surface->width;
    const uint32_t copyHeightPixels = nvCtx->encode->encodeCropHeight != 0 ? nvCtx->height : surface->height;

    if (surface->format != requiredSurfaceFormat) {
        LOG(
            "unsupported input surface format=%d for inputFmt=0x%x (required=%d)",
            surface->format,
            inputFmt,
            requiredSurfaceFormat
        );
        return false;
    }
    if (copyWidthPixels == 0 || copyHeightPixels == 0 ||
        srcOffsetX + copyWidthPixels > surface->width ||
        srcOffsetY + copyHeightPixels > surface->height) {
        LOG(
            "invalid visible copy window: surface=%ux%u crop=(%u,%u %ux%u)",
            surface->width,
            surface->height,
            srcOffsetX,
            srcOffsetY,
            copyWidthPixels,
            copyHeightPixels
        );
        return false;
    }
    if (copyWidthPixels > nvCtx->width || copyHeightPixels > nvCtx->height) {
        LOG(
            "input copy area (%ux%u) is larger than encoder session size (%ux%u)",
            copyWidthPixels,
            copyHeightPixels,
            nvCtx->width,
            nvCtx->height
        );
        return false;
    }
    if (!is444) {
        if ((srcOffsetX & 1u) != 0 || (copyWidthPixels & 1u) != 0) {
            LOG("4:2:x encode requires even X/width, got offset=%u width=%u", srcOffsetX, copyWidthPixels);
            return false;
        }
        if (!is422 && ((srcOffsetY & 1u) != 0 || (copyHeightPixels & 1u) != 0)) {
            LOG("4:2:0 encode requires even Y/height, got offset=%u height=%u", srcOffsetY, copyHeightPixels);
            return false;
        }
    }

    const uint32_t copyWidthBytes = copyWidthPixels * bytesPerSample;
    if (nvCtx->encode->encodeInputPitch < copyWidthBytes) {
        LOG(
            "encode input pitch %zu is smaller than copy width bytes %u",
            nvCtx->encode->encodeInputPitch,
            copyWidthBytes
        );
        return false;
    }

    for (uint32_t i = 0; i < planeCount; i++) {
        const bool hasArrayView = surface->backingImage->arrays[i] != NULL;
        const bool hasBufferView =
            surface->backingImage->cudaImages[i].mappedBuffer != 0;
        if (!hasArrayView && !hasBufferView) {
            LOG("surface backing plane %u has neither array nor mapped-buffer view", i);
            return false;
        }
        if (surface->backingImage->strides[i] > 0 &&
            (uint32_t)surface->backingImage->strides[i] < copyWidthBytes) {
            LOG(
                "plane %u stride %d is smaller than copy width bytes %u",
                i,
                surface->backingImage->strides[i],
                copyWidthBytes
            );
            return false;
        }
    }

    LOG(
        "copying surface=%p backing=%p surface=%ux%u session=%ux%u fmt=0x%x into inputBuffer=%p pitch=%zu",
        (void *) surface,
        (void *) surface->backingImage,
        surface->width,
        surface->height,
        nvCtx->width,
        nvCtx->height,
        inputFmt,
        (void *) nvCtx->encode->encodeInputBuffer,
        nvCtx->encode->encodeInputPitch
    );

    const size_t planeBytes = nvCtx->encode->encodeInputPitch * nvCtx->height;
    const size_t lumaPlaneBytes = planeBytes;
    const size_t chromaPlaneBytes = nvCtx->encode->encodeInputPitch * (is422 ? nvCtx->height : (nvCtx->height >> 1));
    const bool fullFrameCopy = copyWidthPixels == nvCtx->width &&
                               copyHeightPixels == nvCtx->height;
    const bool hasStridePadding = nvCtx->encode->encodeInputPitch > copyWidthBytes;
    const bool clearPaddingNv12 = inputFmt == NV_ENC_BUFFER_FORMAT_NV12 &&
                                  (!fullFrameCopy || hasStridePadding);
    const bool clearPaddingP010 = inputFmt == NV_ENC_BUFFER_FORMAT_YUV420_10BIT &&
                                  (!fullFrameCopy || hasStridePadding);
    const bool clearPadding444 = inputFmt == NV_ENC_BUFFER_FORMAT_YUV444 &&
                                 (!fullFrameCopy || hasStridePadding);
    const bool clearPadding = clearPaddingNv12 || clearPaddingP010 || clearPadding444;

    const uint32_t chromaCopyHeight = is444 ? copyHeightPixels
                                            : (is422 ? copyHeightPixels : (copyHeightPixels >> 1));
    const uint32_t chromaSrcY = is444 ? srcOffsetY
                                      : (is422 ? srcOffsetY : (srcOffsetY >> 1));
    const size_t srcXInBytes = (size_t) srcOffsetX * bytesPerSample;
    if (!is444 && chromaCopyHeight == 0) {
        LOG("invalid 4:2:x chroma height=0 for copy height=%u", copyHeightPixels);
        return false;
    }

    if (clearPaddingNv12 && nvCudaFunctions()->cuMemsetD8Async != NULL) {
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemsetD8Async(nvCtx->encode->encodeInputBuffer, 0, lumaPlaneBytes, 0), false);
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemsetD8Async(nvCtx->encode->encodeInputBuffer + lumaPlaneBytes, 0x80, chromaPlaneBytes, 0), false);
    } else if (clearPaddingP010) {
        if (!clearP010EncodeInputPadding(
                nvCtx,
                copyHeightPixels,
                copyWidthBytes,
                chromaCopyHeight,
                lumaPlaneBytes,
                is422)) {
            return false;
        }
    } else if (clearPadding444 && nvCudaFunctions()->cuMemsetD8Async != NULL) {
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemsetD8Async(nvCtx->encode->encodeInputBuffer, 0, lumaPlaneBytes, 0), false);
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemsetD8Async(nvCtx->encode->encodeInputBuffer + planeBytes, 0x80, planeBytes, 0), false);
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemsetD8Async(nvCtx->encode->encodeInputBuffer + (planeBytes * 2), 0x80, planeBytes, 0), false);
    }

    const bool plane0UsesMappedBuffer =
        surface->backingImage->arrays[0] == NULL &&
        surface->backingImage->cudaImages[0].mappedBuffer != 0;
    CUDA_MEMCPY2D plane0Copy = {
        .dstMemoryType = CU_MEMORYTYPE_DEVICE,
        .dstDevice = nvCtx->encode->encodeInputBuffer,
        .dstPitch = nvCtx->encode->encodeInputPitch,
        .WidthInBytes = copyWidthBytes,
        .Height = copyHeightPixels,
    };
    if (plane0UsesMappedBuffer) {
        plane0Copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        plane0Copy.srcDevice =
            surface->backingImage->cudaImages[0].mappedBuffer +
            (CUdeviceptr)(size_t)surface->backingImage->offsets[0] +
            (CUdeviceptr)srcXInBytes +
            (CUdeviceptr)((size_t)srcOffsetY *
                          (size_t)surface->backingImage->strides[0]);
        plane0Copy.srcPitch = (size_t)surface->backingImage->strides[0];
    } else {
        plane0Copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        plane0Copy.srcArray = surface->backingImage->arrays[0];
        plane0Copy.srcXInBytes = srcXInBytes;
        plane0Copy.srcY = srcOffsetY;
    }

    if (nvCudaFunctions()->cuMemcpy2DAsync != NULL) {
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemcpy2DAsync(&plane0Copy, 0), false);
    } else {
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemcpy2D(&plane0Copy), false);
    }

    if (is444) {
        const bool plane1UsesMappedBuffer =
            surface->backingImage->arrays[1] == NULL &&
            surface->backingImage->cudaImages[1].mappedBuffer != 0;
        const bool plane2UsesMappedBuffer =
            surface->backingImage->arrays[2] == NULL &&
            surface->backingImage->cudaImages[2].mappedBuffer != 0;
        CUDA_MEMCPY2D plane1Copy = {
            .dstMemoryType = CU_MEMORYTYPE_DEVICE,
            .dstDevice = nvCtx->encode->encodeInputBuffer + planeBytes,
            .dstPitch = nvCtx->encode->encodeInputPitch,
            .WidthInBytes = copyWidthBytes,
            .Height = copyHeightPixels,
        };
        CUDA_MEMCPY2D plane2Copy = {
            .dstMemoryType = CU_MEMORYTYPE_DEVICE,
            .dstDevice = nvCtx->encode->encodeInputBuffer + (planeBytes * 2),
            .dstPitch = nvCtx->encode->encodeInputPitch,
            .WidthInBytes = copyWidthBytes,
            .Height = copyHeightPixels,
        };
        if (plane1UsesMappedBuffer) {
            plane1Copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            plane1Copy.srcDevice =
                surface->backingImage->cudaImages[1].mappedBuffer +
                (CUdeviceptr)(size_t)surface->backingImage->offsets[1] +
                (CUdeviceptr)srcXInBytes +
                (CUdeviceptr)((size_t)srcOffsetY *
                              (size_t)surface->backingImage->strides[1]);
            plane1Copy.srcPitch = (size_t)surface->backingImage->strides[1];
        } else {
            plane1Copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
            plane1Copy.srcArray = surface->backingImage->arrays[1];
            plane1Copy.srcXInBytes = srcXInBytes;
            plane1Copy.srcY = srcOffsetY;
        }
        if (plane2UsesMappedBuffer) {
            plane2Copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            plane2Copy.srcDevice =
                surface->backingImage->cudaImages[2].mappedBuffer +
                (CUdeviceptr)(size_t)surface->backingImage->offsets[2] +
                (CUdeviceptr)srcXInBytes +
                (CUdeviceptr)((size_t)srcOffsetY *
                              (size_t)surface->backingImage->strides[2]);
            plane2Copy.srcPitch = (size_t)surface->backingImage->strides[2];
        } else {
            plane2Copy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
            plane2Copy.srcArray = surface->backingImage->arrays[2];
            plane2Copy.srcXInBytes = srcXInBytes;
            plane2Copy.srcY = srcOffsetY;
        }

        if (nvCudaFunctions()->cuMemcpy2DAsync != NULL) {
            CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemcpy2DAsync(&plane1Copy, 0), false);
        } else {
            CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemcpy2D(&plane1Copy), false);
        }
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemcpy2D(&plane2Copy), false);
    } else {
        const bool chromaUsesMappedBuffer =
            surface->backingImage->arrays[1] == NULL &&
            surface->backingImage->cudaImages[1].mappedBuffer != 0;
        CUDA_MEMCPY2D chromaCopy = {
            .dstMemoryType = CU_MEMORYTYPE_DEVICE,
            .dstDevice = nvCtx->encode->encodeInputBuffer + lumaPlaneBytes,
            .dstPitch = nvCtx->encode->encodeInputPitch,
            .WidthInBytes = copyWidthBytes,
            .Height = chromaCopyHeight,
        };
        if (chromaUsesMappedBuffer) {
            chromaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            chromaCopy.srcDevice =
                surface->backingImage->cudaImages[1].mappedBuffer +
                (CUdeviceptr)(size_t)surface->backingImage->offsets[1] +
                (CUdeviceptr)srcXInBytes +
                (CUdeviceptr)((size_t)chromaSrcY *
                              (size_t)surface->backingImage->strides[1]);
            chromaCopy.srcPitch = (size_t)surface->backingImage->strides[1];
        } else {
            chromaCopy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
            chromaCopy.srcArray = surface->backingImage->arrays[1];
            chromaCopy.srcXInBytes = srcXInBytes;
            chromaCopy.srcY = chromaSrcY;
        }
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuMemcpy2D(&chromaCopy), false);
    }

    LOG(
        "surface copy completed elapsed_us=%llu clear_padding=%s",
        nv_getmonotonic_us() - startUs,
        clearPadding ? "yes" : "no"
    );
    return true;
}

static void cleanupDirectEncodeRegisteredInput(
        NVContext *nvCtx,
        NV_ENC_REGISTERED_PTR *registeredInput)
{
    if (registeredInput == NULL || *registeredInput == NULL) {
        return;
    }
    if (nvCtx->encode->encodeApi.nvEncUnregisterResource != NULL) {
        noteNvencRegisteredDestroy(*registeredInput);
        checkNvencStatus(
            nvCtx->encode->encodeApi.nvEncUnregisterResource(nvCtx->encode->encoder, *registeredInput),
            "nvEncUnregisterResource(direct CUDAARRAY NV12)"
        );
    }
    *registeredInput = NULL;
}

static bool ensureEncodeInputRegisteredCurrentContext(NVContext *nvCtx) {
    NVDriver *drv = nvCtx->drv;
    CudaFunctions *cu = drv->cu;
    const uint32_t negotiatedApiVersion =
        nvCtx->encode->encodeNvencApiVersion != 0
            ? nvCtx->encode->encodeNvencApiVersion
            : NVENCAPI_VERSION;
    bool allocatedInputNow = false;

    if (nvCtx->encode->encoder == NULL) {
        LOG("ensureEncodeInputRegisteredCurrentContext reject reason=encoder_not_initialized");
        return false;
    }

    if (nvCtx->encode->encodeInputBuffer == 0) {
        const bool inputIs444 =
            nvCtx->encode->encodeInputFormat == NV_ENC_BUFFER_FORMAT_YUV444 ||
            nvCtx->encode->encodeInputFormat == NV_ENC_BUFFER_FORMAT_YUV444_10BIT;
        const bool inputIs422 =
#if NVENCAPI_MAJOR_VERSION >= 13
            nvCtx->encode->encodeInputFormat == NV_ENC_BUFFER_FORMAT_NV16 ||
            nvCtx->encode->encodeInputFormat == NV_ENC_BUFFER_FORMAT_P210;
#else
            false;
#endif
        const uint32_t inputBytesPerSample =
            (nvCtx->encode->encodeInputFormat == NV_ENC_BUFFER_FORMAT_YUV420_10BIT ||
             nvCtx->encode->encodeInputFormat == NV_ENC_BUFFER_FORMAT_YUV444_10BIT
#if NVENCAPI_MAJOR_VERSION >= 13
             || nvCtx->encode->encodeInputFormat == NV_ENC_BUFFER_FORMAT_P210
#endif
            ) ? 2u : 1u;
        const size_t inputWidthBytes = (size_t) nvCtx->width * inputBytesPerSample;
        const size_t inputTotalHeight = inputIs444
            ? (size_t) nvCtx->height * 3u
            : (inputIs422
                ? (size_t) nvCtx->height * 2u
                : (size_t) nvCtx->height + ((size_t) nvCtx->height >> 1));

        CUresult inputAllocResult = cu->cuMemAllocPitch(
            &nvCtx->encode->encodeInputBuffer,
            &nvCtx->encode->encodeInputPitch,
            inputWidthBytes,
            inputTotalHeight,
            16
        );
        if (CHECK_CUDA_RESULT(inputAllocResult)) {
            return false;
        }

        nvCtx->encode->encodeInputBytes = nvCtx->encode->encodeInputPitch * inputTotalHeight;
        noteEncodeInputAlloc(nvCtx->encode->encodeInputBytes);
        allocatedInputNow = true;
        LOG(
            "lazy CUDA encode input allocated context_id=%d ptr=%p pitch=%zu widthBytes=%zu totalHeight=%zu fmt=0x%x",
            (int) nvCtx->contextId,
            (void *) nvCtx->encode->encodeInputBuffer,
            nvCtx->encode->encodeInputPitch,
            inputWidthBytes,
            inputTotalHeight,
            nvCtx->encode->encodeInputFormat
        );
    }

    if (nvCtx->encode->encodeRegisteredInput != NULL) {
        return true;
    }

    NV_ENC_REGISTER_RESOURCE registerParams = {0};
    registerParams.version = nvencStructVersionForApi(
        NV_ENC_REGISTER_RESOURCE_VER,
        negotiatedApiVersion
    );
    registerParams.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    registerParams.width = nvCtx->width;
    registerParams.height = nvCtx->height;
    registerParams.pitch = (uint32_t) nvCtx->encode->encodeInputPitch;
    registerParams.resourceToRegister = (void *) nvCtx->encode->encodeInputBuffer;
    registerParams.bufferFormat = nvCtx->encode->encodeInputFormat;
    registerParams.bufferUsage = NV_ENC_INPUT_IMAGE;

    NVENCSTATUS status = nvCtx->encode->encodeApi.nvEncRegisterResource(
        nvCtx->encode->encoder,
        &registerParams
    );
    if (!checkNvencStatus(status, "nvEncRegisterResource(lazy staging input)")) {
        if (allocatedInputNow && nvCtx->encode->encodeInputBuffer != 0) {
            noteEncodeInputFree(nvCtx->encode->encodeInputBytes);
            CHECK_CUDA_RESULT(cu->cuMemFree(nvCtx->encode->encodeInputBuffer));
            nvCtx->encode->encodeInputBuffer = 0;
            nvCtx->encode->encodeInputPitch = 0;
            nvCtx->encode->encodeInputBytes = 0;
        }
        return false;
    }

    nvCtx->encode->encodeRegisteredInput = registerParams.registeredResource;
    noteNvencRegisteredCreate(nvCtx->encode->encodeRegisteredInput);
    LOG(
        "lazy registered encode input context_id=%d resource=%p",
        (int) nvCtx->contextId,
        nvCtx->encode->encodeRegisteredInput
    );
    return true;
}

static bool tryRegisterDirectEncodeInputCudaArrayNv12(
        NVContext *nvCtx,
        NVSurface *surface,
        NV_ENC_REGISTERED_PTR *registeredInput,
        uint32_t *inputPitch)
{
    BackingImage *backingImage = surface != NULL ? surface->backingImage : NULL;
    CUarray directArray = NULL;
    uint32_t directPitch = 0;
    const char *directSource = "none";

    if (registeredInput == NULL || inputPitch == NULL) {
        return false;
    }
    *registeredInput = NULL;
    *inputPitch = 0;

    if (nvCtx->encode->encoder == NULL) {
        LOG("direct encode cudaarray reject reason=encoder_not_initialized");
        return false;
    }
    if (nvCtx->encode->encodeInputFormat != NV_ENC_BUFFER_FORMAT_NV12) {
        LOG(
            "direct encode cudaarray reject reason=input_format_not_nv12 fmt=0x%x",
            nvCtx->encode->encodeInputFormat
        );
        return false;
    }
    if (surface == NULL || backingImage == NULL) {
        LOG("direct encode cudaarray reject reason=missing_surface_backing");
        return false;
    }
    if (surface->format != cudaVideoSurfaceFormat_NV12) {
        LOG(
            "direct encode cudaarray reject reason=surface_format_not_nv12 surface_format=%d",
            surface->format
        );
        return false;
    }
    if (backingImage->importedGpuCopy &&
        !nvAllowImportedGpuCopyDirectEncodeCudaArrayNv12()) {
        LOG("direct encode cudaarray reject reason=imported_gpu_copy_backing");
        return false;
    }
    if (backingImage->importedGpuCopy) {
        LOG(
            "direct encode cudaarray allowing imported_gpu_copy_backing via "
            "NVD_EXPERIMENTAL_ALLOW_IMPORTED_GPU_COPY_DIRECT_ENCODE"
        );
    }
    // if (backingImage->cudaImages[0].mappedBuffer != 0 ||
    //     backingImage->cudaImages[1].mappedBuffer != 0) {
    //     LOG(
    //         "direct encode cudaarray reject reason=buffer_view_present buffer0=%p buffer1=%p",
    //         (void *) backingImage->cudaImages[0].mappedBuffer,
    //         (void *) backingImage->cudaImages[1].mappedBuffer
    //     );
    //     return false;
    // }

    if (nvEnableExperimentalDirectEncodeCudaArrayTightRepackNv12()) {
        if (!ensureDirectEncodeTightCudaArrayNv12(nvCtx, surface)) {
            LOG(
                "direct encode cudaarray reject reason=tight_repack_unavailable array=%p pitch=%u rows=%u",
                (void *) backingImage->directEncodeTightCudaArray,
                backingImage->directEncodeTightCudaArrayPitch,
                backingImage->directEncodeTightCudaArrayRows
            );
            return false;
        }
        directArray = backingImage->directEncodeTightCudaArray;
        directPitch = backingImage->directEncodeTightCudaArrayPitch;
        directSource = "tight-repack-array";
    } else if (backingImage->directEncodeWholeFrameArray != NULL) {
        directArray = backingImage->directEncodeWholeFrameArray;
        directPitch = backingImage->directEncodeWholeFramePitch;
        directSource = "whole-frame-cached";
    } else if (backingImage->arrays[1] != NULL) {
        if (!directEnsureWholeFrameNv12CudaArray(nvCtx->drv, backingImage)) {
            LOG(
                "direct encode cudaarray reject reason=whole_frame_array_unavailable array0=%p array1=%p",
                (void *) backingImage->arrays[0],
                (void *) backingImage->arrays[1]
            );
            return false;
        }
        directArray = backingImage->directEncodeWholeFrameArray;
        directPitch = backingImage->directEncodeWholeFramePitch;
        directSource = "whole-frame-imported";
    } else if (backingImage->arrays[0] != NULL) {
        directArray = backingImage->arrays[0];
        directPitch =
            backingImage->strides[0] != 0
                ? (uint32_t) backingImage->strides[0]
                : surface->width;
        directSource = "single-array";
    }

    if (directArray == NULL) {
        LOG(
            "direct encode cudaarray reject reason=missing_single_nv12_array array0=%p array1=%p whole=%p",
            (void *) backingImage->arrays[0],
            (void *) backingImage->arrays[1],
            (void *) backingImage->directEncodeWholeFrameArray
        );
        return false;
    }
    if ((directPitch & 3u) != 0) {
        LOG(
            "direct encode cudaarray reject reason=pitch_multiple_of_4_required width=%u",
            directPitch
        );
        return false;
    }

    const uint32_t negotiatedApiVersion =
        nvCtx->encode->encodeNvencApiVersion != 0 ? nvCtx->encode->encodeNvencApiVersion : NVENCAPI_VERSION;
    NV_ENC_REGISTER_RESOURCE registerParams = {0};
    registerParams.version = nvencStructVersionForApi(
        NV_ENC_REGISTER_RESOURCE_VER,
        negotiatedApiVersion
    );
    registerParams.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY;
    registerParams.width =
        nvResolveExperimentalDirectEncodeNv12RegisterWidth(
            "direct encode cudaarray",
            surface->width
        );
    registerParams.height = surface->height;
    registerParams.pitch = directPitch;
    registerParams.resourceToRegister = (void *) directArray;
    registerParams.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    registerParams.bufferUsage = NV_ENC_INPUT_IMAGE;
    registerParams.subResourceIndex = 0;
#if NVENCAPI_MAJOR_VERSION >= 13
    if (nvEnableExperimentalDirectEncodeNv12ChromaOffsetIn() &&
        strcmp(directSource, "tight-repack-array") != 0 &&
        backingImage->offsets[1] > 0) {
        registerParams.chromaOffsetIn[0] =
            nvResolveExperimentalDirectEncodeNv12ChromaOffsetIn(
                "direct encode cudaarray",
                (uint32_t) backingImage->offsets[1],
                registerParams.pitch
            );
        registerParams.chromaOffsetIn[1] = 0;
        LOG("direct encode cudaarray chromaOffset source=%s", directSource);
    }
#endif

    NVENCSTATUS status = nvCtx->encode->encodeApi.nvEncRegisterResource(
        nvCtx->encode->encoder,
        &registerParams
    );
    if (!checkNvencStatus(status, "nvEncRegisterResource(direct CUDAARRAY NV12)")) {
        LOG(
            "direct encode cudaarray reject reason=register_failed source=%s array0=%p array1=%p whole=%p modifier0=0x%llx modifier1=0x%llx width=%u height=%u pitch=%u",
            directSource,
            (void *) backingImage->arrays[0],
            (void *) backingImage->arrays[1],
            (void *) backingImage->directEncodeWholeFrameArray,
            (unsigned long long) backingImage->mods[0],
            (unsigned long long) backingImage->mods[1],
            surface->width,
            surface->height,
            registerParams.pitch
        );
        return false;
    }

    *registeredInput = registerParams.registeredResource;
    *inputPitch = registerParams.pitch;
    noteNvencRegisteredCreate(*registeredInput);
    LOG(
        "direct encode cudaarray registered resource=%p source=%s array0=%p array1=%p whole=%p pitch=%u modifier0=0x%llx modifier1=0x%llx",
        *registeredInput,
        directSource,
        (void *) backingImage->arrays[0],
        (void *) backingImage->arrays[1],
        (void *) backingImage->directEncodeWholeFrameArray,
        *inputPitch,
        (unsigned long long) backingImage->mods[0],
        (unsigned long long) backingImage->mods[1]
    );
    return true;
}

static bool ensureDirectEncodeTightCudaArrayNv12(
        NVContext *nvCtx,
        NVSurface *surface)
{
    NVDriver *drv = nvCtx != NULL ? nvCtx->drv : NULL;
    CudaFunctions *cu = drv != NULL ? drv->cu : NULL;
    BackingImage *backingImage = surface != NULL ? surface->backingImage : NULL;
    const NvDirectEncodeTightRepackSourceMode requestedSourceMode =
        nvDirectEncodeCudaArrayTightRepackSourceMode();
    const uint32_t chromaRows = surface != NULL ? ((surface->height + 1u) / 2u) : 0u;
    const uint32_t totalRows = surface != NULL ? (surface->height + chromaRows) : 0u;
    const size_t copyWidthBytes = surface != NULL ? (size_t) surface->width : 0u;
    bool wholeFrameMappedBufferReady = false;
    bool plane0UsesMappedBuffer = false;
    bool plane1UsesMappedBuffer = false;
    bool useWholeFrameSource = false;
    const char *sourceModeName = "auto";
    CUDA_ARRAY3D_DESCRIPTOR arrayDesc = {0};
    const size_t chromaOffsetRows = surface != NULL ? (size_t) surface->height : 0u;

    if (drv == NULL || cu == NULL || surface == NULL || backingImage == NULL) {
        LOG("direct encode cudaarray tight reject reason=missing_surface_backing");
        return false;
    }
    if (surface->format != cudaVideoSurfaceFormat_NV12 ||
        backingImage->format != NV_FORMAT_NV12) {
        LOG(
            "direct encode cudaarray tight reject reason=format_not_nv12 surface_format=%d backing_format=%d",
            surface->format,
            backingImage->format
        );
        return false;
    }

    if (directEnsureWholeFrameNv12CudaBuffer(drv, backingImage)) {
        wholeFrameMappedBufferReady =
            backingImage->directEncodeWholeFrameCudaImage.mappedBuffer != 0 &&
            backingImage->directEncodeWholeFramePitch == (uint32_t) backingImage->strides[0];
    }
    if (copyWidthBytes == 0u || surface->height == 0u || totalRows == 0u) {
        LOG(
            "direct encode cudaarray tight reject reason=invalid_size width=%u height=%u rows=%u",
            surface->width,
            surface->height,
            totalRows
        );
        return false;
    }

    plane0UsesMappedBuffer =
        backingImage->arrays[0] == NULL &&
        backingImage->cudaImages[0].mappedBuffer != 0;
    plane1UsesMappedBuffer =
        backingImage->arrays[1] == NULL &&
        backingImage->cudaImages[1].mappedBuffer != 0;

    const bool plane0ViewReady =
        plane0UsesMappedBuffer || backingImage->arrays[0] != NULL;
    const bool plane1ViewReady =
        plane1UsesMappedBuffer || backingImage->arrays[1] != NULL;

    switch (requestedSourceMode) {
    case NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_WHOLE_FRAME:
        useWholeFrameSource = true;
        sourceModeName = "whole-frame-buffer";
        break;
    case NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_PER_PLANE:
        useWholeFrameSource = false;
        sourceModeName = "per-plane-view";
        break;
    case NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_AUTO:
    default:
        useWholeFrameSource = wholeFrameMappedBufferReady;
        sourceModeName = useWholeFrameSource ? "whole-frame-buffer" : "per-plane-view";
        break;
    }

    if (useWholeFrameSource && !wholeFrameMappedBufferReady) {
        LOG(
            "direct encode cudaarray tight reject reason=missing_requested_whole_frame_source requested_source=%s",
            sourceModeName
        );
        return false;
    }
    if (!useWholeFrameSource && !plane0ViewReady) {
        LOG("direct encode cudaarray tight reject reason=missing_plane0_view");
        return false;
    }
    if (!useWholeFrameSource && !plane1ViewReady) {
        LOG("direct encode cudaarray tight reject reason=missing_plane1_view");
        return false;
    }

    if (backingImage->directEncodeTightCudaArray != NULL &&
        (backingImage->directEncodeTightCudaArrayPitch != (uint32_t) copyWidthBytes ||
         backingImage->directEncodeTightCudaArrayRows != totalRows)) {
        CHECK_CUDA_RESULT(cu->cuArrayDestroy(backingImage->directEncodeTightCudaArray));
        backingImage->directEncodeTightCudaArray = NULL;
        backingImage->directEncodeTightCudaArrayPitch = 0;
        backingImage->directEncodeTightCudaArrayRows = 0;
    }

    if (backingImage->directEncodeTightCudaArray == NULL) {
        arrayDesc.Width = copyWidthBytes;
        arrayDesc.Height = totalRows;
        arrayDesc.Depth = 0;
        arrayDesc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
        arrayDesc.NumChannels = 1;
        arrayDesc.Flags = CUDA_ARRAY3D_SURFACE_LDST;
        if (CHECK_CUDA_RESULT(cu->cuArray3DCreate(&backingImage->directEncodeTightCudaArray, &arrayDesc))) {
            LOG(
                "direct encode cudaarray tight reject reason=array_alloc_failed widthBytes=%zu rows=%u",
                copyWidthBytes,
                totalRows
            );
            return false;
        }
        backingImage->directEncodeTightCudaArrayPitch = (uint32_t) copyWidthBytes;
        backingImage->directEncodeTightCudaArrayRows = totalRows;
    }

    CUDA_MEMCPY2D lumaCopy = {
        .dstMemoryType = CU_MEMORYTYPE_ARRAY,
        .dstArray = backingImage->directEncodeTightCudaArray,
        .dstY = 0,
        .WidthInBytes = copyWidthBytes,
        .Height = surface->height,
    };
    if (useWholeFrameSource) {
        lumaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        lumaCopy.srcDevice = backingImage->directEncodeWholeFrameCudaImage.mappedBuffer;
        lumaCopy.srcPitch = (size_t) backingImage->directEncodeWholeFramePitch;
    } else if (plane0UsesMappedBuffer) {
        lumaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        lumaCopy.srcDevice =
            backingImage->cudaImages[0].mappedBuffer +
            (CUdeviceptr)(size_t) backingImage->offsets[0];
        lumaCopy.srcPitch = (size_t) backingImage->strides[0];
    } else {
        lumaCopy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        lumaCopy.srcArray = backingImage->arrays[0];
    }
    CHECK_CUDA_RESULT_RETURN(cu->cuMemcpy2D(&lumaCopy), false);

    CUDA_MEMCPY2D chromaCopy = {
        .dstMemoryType = CU_MEMORYTYPE_ARRAY,
        .dstArray = backingImage->directEncodeTightCudaArray,
        .dstY = chromaOffsetRows,
        .WidthInBytes = copyWidthBytes,
        .Height = chromaRows,
    };
    if (useWholeFrameSource) {
        chromaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        chromaCopy.srcDevice =
            backingImage->directEncodeWholeFrameCudaImage.mappedBuffer +
            (CUdeviceptr)(size_t) backingImage->offsets[1];
        chromaCopy.srcPitch = (size_t) backingImage->directEncodeWholeFramePitch;
    } else if (plane1UsesMappedBuffer) {
        chromaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        chromaCopy.srcDevice =
            backingImage->cudaImages[1].mappedBuffer +
            (CUdeviceptr)(size_t) backingImage->offsets[1];
        chromaCopy.srcPitch = (size_t) backingImage->strides[1];
    } else {
        chromaCopy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        chromaCopy.srcArray = backingImage->arrays[1];
    }
    CHECK_CUDA_RESULT_RETURN(cu->cuMemcpy2D(&chromaCopy), false);

    LOG(
        "direct encode cudaarray tight array ready array=%p pitch=%u rows=%u width=%u height=%u source_offset1=%d tight_offset1=%zu source_mode=%s",
        (void *) backingImage->directEncodeTightCudaArray,
        backingImage->directEncodeTightCudaArrayPitch,
        backingImage->directEncodeTightCudaArrayRows,
        surface->width,
        surface->height,
        backingImage->offsets[1],
        chromaOffsetRows * copyWidthBytes,
        sourceModeName
    );
    return true;
}

static bool ensureDirectEncodeTightCudaPtrNv12Buffer(
        NVContext *nvCtx,
        NVSurface *surface)
{
    NVDriver *drv = nvCtx != NULL ? nvCtx->drv : NULL;
    CudaFunctions *cu = drv != NULL ? drv->cu : NULL;
    BackingImage *backingImage = surface != NULL ? surface->backingImage : NULL;
    const NvDirectEncodeTightRepackSourceMode requestedSourceMode =
        nvDirectEncodeTightRepackSourceMode();
    const uint32_t chromaRows = surface != NULL ? ((surface->height + 1u) / 2u) : 0u;
    const uint32_t totalRows = surface != NULL ? (surface->height + chromaRows) : 0u;
    const size_t copyWidthBytes = surface != NULL ? (size_t) surface->width : 0u;
    bool wholeFrameMappedBufferReady = false;
    bool plane0UsesMappedBuffer = false;
    bool plane1UsesMappedBuffer = false;
    bool useWholeFrameSource = false;
    const char *sourceModeName = "auto";

    if (drv == NULL || cu == NULL || surface == NULL || backingImage == NULL) {
        LOG("direct encode cudaptr tight reject reason=missing_surface_backing");
        return false;
    }
    if (surface->format != cudaVideoSurfaceFormat_NV12 ||
        backingImage->format != NV_FORMAT_NV12) {
        LOG(
            "direct encode cudaptr tight reject reason=format_not_nv12 surface_format=%d backing_format=%d",
            surface->format,
            backingImage->format
        );
        return false;
    }

    if (directEnsureWholeFrameNv12CudaBuffer(drv, backingImage)) {
        wholeFrameMappedBufferReady =
            backingImage->directEncodeWholeFrameCudaImage.mappedBuffer != 0 &&
            backingImage->directEncodeWholeFramePitch == (uint32_t) backingImage->strides[0];
    }
    if (copyWidthBytes == 0u || surface->height == 0u || totalRows == 0u) {
        LOG(
            "direct encode cudaptr tight reject reason=invalid_size width=%u height=%u rows=%u",
            surface->width,
            surface->height,
            totalRows
        );
        return false;
    }

    if (backingImage->directEncodeTightCudaBuffer != 0 &&
        (backingImage->directEncodeTightCudaBufferPitch < copyWidthBytes ||
         backingImage->directEncodeTightCudaBufferRows != totalRows)) {
        CHECK_CUDA_RESULT(cu->cuMemFree(backingImage->directEncodeTightCudaBuffer));
        backingImage->directEncodeTightCudaBuffer = 0;
        backingImage->directEncodeTightCudaBufferSize = 0;
        backingImage->directEncodeTightCudaBufferPitch = 0;
        backingImage->directEncodeTightCudaBufferRows = 0;
    }

    if (backingImage->directEncodeTightCudaBuffer == 0) {
        size_t tightPitch = 0;
        CUdeviceptr tightBuffer = 0;
        CUresult allocResult = cu->cuMemAllocPitch(
            &tightBuffer,
            &tightPitch,
            copyWidthBytes,
            totalRows,
            16
        );
        if (CHECK_CUDA_RESULT(allocResult)) {
            LOG(
                "direct encode cudaptr tight reject reason=alloc_failed widthBytes=%zu rows=%u",
                copyWidthBytes,
                totalRows
            );
            return false;
        }
        backingImage->directEncodeTightCudaBuffer = tightBuffer;
        backingImage->directEncodeTightCudaBufferPitch = (uint32_t) tightPitch;
        backingImage->directEncodeTightCudaBufferRows = totalRows;
        backingImage->directEncodeTightCudaBufferSize = tightPitch * totalRows;
    }

    plane0UsesMappedBuffer =
        backingImage->arrays[0] == NULL &&
        backingImage->cudaImages[0].mappedBuffer != 0;
    plane1UsesMappedBuffer =
        backingImage->arrays[1] == NULL &&
        backingImage->cudaImages[1].mappedBuffer != 0;

    const bool plane0ViewReady =
        plane0UsesMappedBuffer || backingImage->arrays[0] != NULL;
    const bool plane1ViewReady =
        plane1UsesMappedBuffer || backingImage->arrays[1] != NULL;

    switch (requestedSourceMode) {
    case NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_WHOLE_FRAME:
        useWholeFrameSource = true;
        sourceModeName = "whole-frame-buffer";
        break;
    case NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_PER_PLANE:
        useWholeFrameSource = false;
        sourceModeName = "per-plane-view";
        break;
    case NV_DIRECT_ENCODE_TIGHT_REPACK_SOURCE_AUTO:
    default:
        useWholeFrameSource = wholeFrameMappedBufferReady;
        sourceModeName = useWholeFrameSource ? "whole-frame-buffer" : "per-plane-view";
        break;
    }

    if (useWholeFrameSource && !wholeFrameMappedBufferReady) {
        LOG(
            "direct encode cudaptr tight reject reason=missing_requested_whole_frame_source requested_source=%s",
            sourceModeName
        );
        return false;
    }
    if (!useWholeFrameSource && !plane0ViewReady) {
        LOG("direct encode cudaptr tight reject reason=missing_plane0_view");
        return false;
    }
    if (!useWholeFrameSource && !plane1ViewReady) {
        LOG("direct encode cudaptr tight reject reason=missing_plane1_view");
        return false;
    }

    const size_t tightPitch = backingImage->directEncodeTightCudaBufferPitch;
    const size_t lumaPlaneBytes = tightPitch * surface->height;
    const size_t chromaPlaneBytes = tightPitch * chromaRows;
    if (tightPitch > copyWidthBytes && cu->cuMemsetD8Async != NULL) {
        CHECK_CUDA_RESULT_RETURN(
            cu->cuMemsetD8Async(
                backingImage->directEncodeTightCudaBuffer,
                0,
                lumaPlaneBytes,
                0),
            false);
        CHECK_CUDA_RESULT_RETURN(
            cu->cuMemsetD8Async(
                backingImage->directEncodeTightCudaBuffer + lumaPlaneBytes,
                0x80,
                chromaPlaneBytes,
                0),
            false);
        if (optionalCuCtxSynchronize != NULL) {
            CHECK_CUDA_RESULT_RETURN(optionalCuCtxSynchronize(), false);
        }
    }

    CUDA_MEMCPY2D lumaCopy = {
        .dstMemoryType = CU_MEMORYTYPE_DEVICE,
        .dstDevice = backingImage->directEncodeTightCudaBuffer,
        .dstPitch = tightPitch,
        .WidthInBytes = copyWidthBytes,
        .Height = surface->height,
    };
    if (useWholeFrameSource) {
        lumaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        lumaCopy.srcDevice = backingImage->directEncodeWholeFrameCudaImage.mappedBuffer;
        lumaCopy.srcPitch = (size_t) backingImage->directEncodeWholeFramePitch;
    } else if (plane0UsesMappedBuffer) {
        lumaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        lumaCopy.srcDevice =
            backingImage->cudaImages[0].mappedBuffer +
            (CUdeviceptr)(size_t) backingImage->offsets[0];
        lumaCopy.srcPitch = (size_t) backingImage->strides[0];
    } else {
        lumaCopy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        lumaCopy.srcArray = backingImage->arrays[0];
    }
    CHECK_CUDA_RESULT_RETURN(cu->cuMemcpy2D(&lumaCopy), false);

    CUDA_MEMCPY2D chromaCopy = {
        .dstMemoryType = CU_MEMORYTYPE_DEVICE,
        .dstDevice = backingImage->directEncodeTightCudaBuffer + lumaPlaneBytes,
        .dstPitch = tightPitch,
        .WidthInBytes = copyWidthBytes,
        .Height = chromaRows,
    };
    if (useWholeFrameSource) {
        chromaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        chromaCopy.srcDevice =
            backingImage->directEncodeWholeFrameCudaImage.mappedBuffer +
            (CUdeviceptr)(size_t) backingImage->offsets[1];
        chromaCopy.srcPitch = (size_t) backingImage->directEncodeWholeFramePitch;
    } else if (plane1UsesMappedBuffer) {
        chromaCopy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        chromaCopy.srcDevice =
            backingImage->cudaImages[1].mappedBuffer +
            (CUdeviceptr)(size_t) backingImage->offsets[1];
        chromaCopy.srcPitch = (size_t) backingImage->strides[1];
    } else {
        chromaCopy.srcMemoryType = CU_MEMORYTYPE_ARRAY;
        chromaCopy.srcArray = backingImage->arrays[1];
    }
    CHECK_CUDA_RESULT_RETURN(cu->cuMemcpy2D(&chromaCopy), false);

    LOG(
        "direct encode cudaptr tight buffer ready ptr=%p size=%llu pitch=%u rows=%u width=%u height=%u source_offset1=%d tight_offset1=%zu source_mode=%s",
        (void *) backingImage->directEncodeTightCudaBuffer,
        (unsigned long long) backingImage->directEncodeTightCudaBufferSize,
        backingImage->directEncodeTightCudaBufferPitch,
        backingImage->directEncodeTightCudaBufferRows,
        surface->width,
        surface->height,
        backingImage->offsets[1],
        lumaPlaneBytes,
        sourceModeName
    );
    return true;
}

static bool tryRegisterDirectEncodeInputCudaPtrNv12(
        NVContext *nvCtx,
        NVSurface *surface,
        NV_ENC_REGISTERED_PTR *registeredInput,
        uint32_t *inputPitch)
{
    BackingImage *backingImage = surface != NULL ? surface->backingImage : NULL;
    CUdeviceptr directPtr = 0;
    uint32_t directPitch = 0;
    const char *directSource = "none";

    if (registeredInput == NULL || inputPitch == NULL) {
        return false;
    }
    *registeredInput = NULL;
    *inputPitch = 0;

    if (nvCtx->encode->encoder == NULL) {
        LOG("direct encode cudaptr reject reason=encoder_not_initialized");
        return false;
    }
    if (nvCtx->encode->encodeInputFormat != NV_ENC_BUFFER_FORMAT_NV12) {
        LOG(
            "direct encode cudaptr reject reason=input_format_not_nv12 fmt=0x%x",
            nvCtx->encode->encodeInputFormat
        );
        return false;
    }
    if (surface == NULL || backingImage == NULL) {
        LOG("direct encode cudaptr reject reason=missing_surface_backing");
        return false;
    }
    if (surface->format != cudaVideoSurfaceFormat_NV12) {
        LOG(
            "direct encode cudaptr reject reason=surface_format_not_nv12 surface_format=%d",
            surface->format
        );
        return false;
    }
    if (backingImage->importedGpuCopy &&
        !nvAllowImportedGpuCopyDirectEncodeCudaArrayNv12()) {
        LOG("direct encode cudaptr reject reason=imported_gpu_copy_backing");
        return false;
    }
    if (backingImage->importedGpuCopy) {
        LOG(
            "direct encode cudaptr allowing imported_gpu_copy_backing via "
            "NVD_EXPERIMENTAL_ALLOW_IMPORTED_GPU_COPY_DIRECT_ENCODE"
        );
    }

    if (nvEnableExperimentalDirectEncodeCudaPtrTightRepackNv12()) {
        if (!ensureDirectEncodeTightCudaPtrNv12Buffer(nvCtx, surface)) {
            LOG(
                "direct encode cudaptr reject reason=tight_repack_unavailable ptr=%p size=%llu",
                (void *) backingImage->directEncodeTightCudaBuffer,
                (unsigned long long) backingImage->directEncodeTightCudaBufferSize
            );
            return false;
        }
        directPtr = backingImage->directEncodeTightCudaBuffer;
        directPitch = backingImage->directEncodeTightCudaBufferPitch;
        directSource = "tight-repack-buffer";
    } else {
        if (!directEnsureWholeFrameNv12CudaBuffer(nvCtx->drv, backingImage)) {
            LOG(
                "direct encode cudaptr reject reason=whole_frame_buffer_unavailable ptr=%p size=%llu",
                (void *) backingImage->directEncodeWholeFrameCudaImage.mappedBuffer,
                (unsigned long long) backingImage->directEncodeWholeFrameCudaImage.mappedBufferSize
            );
            return false;
        }

        directPtr = backingImage->directEncodeWholeFrameCudaImage.mappedBuffer;
        directPitch = backingImage->directEncodeWholeFramePitch;
        directSource = "whole-frame-buffer";
    }

    if (directPtr == 0) {
        LOG("direct encode cudaptr reject reason=missing_mapped_buffer");
        return false;
    }
    if ((directPitch & 3u) != 0) {
        LOG(
            "direct encode cudaptr reject reason=pitch_multiple_of_4_required width=%u",
            directPitch
        );
        return false;
    }

    const uint32_t negotiatedApiVersion =
        nvCtx->encode->encodeNvencApiVersion != 0 ? nvCtx->encode->encodeNvencApiVersion : NVENCAPI_VERSION;
    NV_ENC_REGISTER_RESOURCE registerParams = {0};
    registerParams.version = nvencStructVersionForApi(
        NV_ENC_REGISTER_RESOURCE_VER,
        negotiatedApiVersion
    );
    registerParams.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    registerParams.width =
        nvResolveExperimentalDirectEncodeNv12RegisterWidth(
            "direct encode cudaptr",
            surface->width
        );
    registerParams.height = surface->height;
    registerParams.pitch = directPitch;
    registerParams.resourceToRegister = (void *) directPtr;
    registerParams.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    registerParams.bufferUsage = NV_ENC_INPUT_IMAGE;
#if NVENCAPI_MAJOR_VERSION >= 13
    if (nvEnableExperimentalDirectEncodeNv12ChromaOffsetIn() &&
        strcmp(directSource, "whole-frame-buffer") == 0 &&
        backingImage->offsets[1] > 0) {
        registerParams.chromaOffsetIn[0] =
            nvResolveExperimentalDirectEncodeNv12ChromaOffsetIn(
                "direct encode cudaptr",
                (uint32_t) backingImage->offsets[1],
                registerParams.pitch
            );
        registerParams.chromaOffsetIn[1] = 0;
        LOG("direct encode cudaptr chromaOffset source=%s", directSource);
    }
#endif

    NVENCSTATUS status = nvCtx->encode->encodeApi.nvEncRegisterResource(
        nvCtx->encode->encoder,
        &registerParams
    );
    if (!checkNvencStatus(status, "nvEncRegisterResource(direct CUDAPTR NV12)")) {
        LOG(
            "direct encode cudaptr reject reason=register_failed source=%s ptr=%p size=%llu width=%u height=%u pitch=%u modifier0=0x%llx modifier1=0x%llx",
            directSource,
            (void *) directPtr,
            (unsigned long long) (nvEnableExperimentalDirectEncodeCudaPtrTightRepackNv12()
                ? backingImage->directEncodeTightCudaBufferSize
                : backingImage->directEncodeWholeFrameCudaImage.mappedBufferSize),
            surface->width,
            surface->height,
            registerParams.pitch,
            (unsigned long long) backingImage->mods[0],
            (unsigned long long) backingImage->mods[1]
        );
        return false;
    }

    *registeredInput = registerParams.registeredResource;
    *inputPitch = registerParams.pitch;
    noteNvencRegisteredCreate(*registeredInput);
    LOG(
        "direct encode cudaptr registered resource=%p source=%s ptr=%p size=%llu pitch=%u modifier0=0x%llx modifier1=0x%llx",
        *registeredInput,
        directSource,
        (void *) directPtr,
        (unsigned long long) (nvEnableExperimentalDirectEncodeCudaPtrTightRepackNv12()
            ? backingImage->directEncodeTightCudaBufferSize
            : backingImage->directEncodeWholeFrameCudaImage.mappedBufferSize),
        *inputPitch,
        (unsigned long long) backingImage->mods[0],
        (unsigned long long) backingImage->mods[1]
    );
    return true;
}

static bool destroyEncodeSession(NVContext *nvCtx) {
    NVDriver *drv = nvCtx->drv;
    bool hadError = false;

    LOG(
        "destroying encode session context_id=%d initialized=%d encoder=%p registered=%p bitstream=%p inputBuffer=%p",
        (int) nvCtx->contextId,
        nvCtx->encode->encodeSessionInitialized,
        nvCtx->encode->encoder,
        nvCtx->encode->encodeRegisteredInput,
        nvCtx->encode->encodeBitstream,
        (void *) nvCtx->encode->encodeInputBuffer
    );
    freeBuffer(&nvCtx->encode->encodePackedHeaders);
    nvCtx->encode->encodePackedHeaderType = 0;
    nvCtx->encode->encodePackedHeaderBitLength = 0;
    nvCtx->encode->encodePackedHeaderHasEmulationBytes = false;
    nvCtx->encode->encodePackedHeaderHasSequence = false;
    nvCtx->encode->encodePackedHeaderHasPicture = false;

    if (nvCtx->encode->encoder != NULL) {
        bool destroyPushed = false;
        LOG(
            "destroyEncodeSession context_id=%d begin pre-destroy cuCtxPushCurrent encoder=%p",
            (int) nvCtx->contextId,
            nvCtx->encode->encoder
        );
        if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPushCurrent(drv->cudaContext))) {
            hadError = true;
            LOG("destroyEncodeSession context_id=%d failed pre-destroy cuCtxPushCurrent", (int) nvCtx->contextId);
        } else {
            destroyPushed = true;
            LOG("destroyEncodeSession context_id=%d done pre-destroy cuCtxPushCurrent", (int) nvCtx->contextId);
            pthread_once(&cuda_ctx_sync_once, initCudaCtxSynchronizeSymbol);
            if (optionalCuCtxSynchronize != NULL) {
                LOG("destroyEncodeSession context_id=%d begin pre-destroy cuCtxSynchronize", (int) nvCtx->contextId);
                if (CHECK_CUDA_RESULT(optionalCuCtxSynchronize())) {
                    hadError = true;
                    LOG("destroyEncodeSession context_id=%d failed pre-destroy cuCtxSynchronize", (int) nvCtx->contextId);
                }
                LOG("destroyEncodeSession context_id=%d done pre-destroy cuCtxSynchronize", (int) nvCtx->contextId);
            }
        }
        if (nvCtx->encode->encodeRegisteredInput != NULL && nvCtx->encode->encodeApi.nvEncUnregisterResource != NULL) {
            LOG(
                "destroyEncodeSession context_id=%d begin nvEncUnregisterResource registered=%p encoder=%p",
                (int) nvCtx->contextId,
                nvCtx->encode->encodeRegisteredInput,
                nvCtx->encode->encoder
            );
            noteNvencRegisteredDestroy(nvCtx->encode->encodeRegisteredInput);
            checkNvencStatus(nvCtx->encode->encodeApi.nvEncUnregisterResource(nvCtx->encode->encoder, nvCtx->encode->encodeRegisteredInput), "nvEncUnregisterResource");
            LOG("destroyEncodeSession context_id=%d done nvEncUnregisterResource", (int) nvCtx->contextId);
            nvCtx->encode->encodeRegisteredInput = NULL;
        }
        if (nvCtx->encode->encodeBitstream != NULL && nvCtx->encode->encodeApi.nvEncDestroyBitstreamBuffer != NULL) {
            LOG(
                "destroyEncodeSession context_id=%d begin nvEncDestroyBitstreamBuffer bitstream=%p encoder=%p",
                (int) nvCtx->contextId,
                nvCtx->encode->encodeBitstream,
                nvCtx->encode->encoder
            );
            noteNvencBitstreamDestroy(nvCtx->encode->encodeBitstream);
            checkNvencStatus(nvCtx->encode->encodeApi.nvEncDestroyBitstreamBuffer(nvCtx->encode->encoder, nvCtx->encode->encodeBitstream), "nvEncDestroyBitstreamBuffer");
            LOG("destroyEncodeSession context_id=%d done nvEncDestroyBitstreamBuffer", (int) nvCtx->contextId);
            nvCtx->encode->encodeBitstream = NULL;
        }
        if (nvCtx->encode->encodeApi.nvEncDestroyEncoder != NULL) {
            LOG(
                "destroyEncodeSession context_id=%d begin nvEncDestroyEncoder encoder=%p",
                (int) nvCtx->contextId,
                nvCtx->encode->encoder
            );
            noteNvencSessionDestroy(nvCtx->encode->encoder);
            checkNvencStatus(nvCtx->encode->encodeApi.nvEncDestroyEncoder(nvCtx->encode->encoder), "nvEncDestroyEncoder");
            LOG("destroyEncodeSession context_id=%d done nvEncDestroyEncoder", (int) nvCtx->contextId);
        }
        if (destroyPushed) {
            LOG("destroyEncodeSession context_id=%d begin pre-destroy cuCtxPopCurrent", (int) nvCtx->contextId);
            if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPopCurrent(NULL))) {
                hadError = true;
                LOG("destroyEncodeSession context_id=%d failed pre-destroy cuCtxPopCurrent", (int) nvCtx->contextId);
            }
            LOG("destroyEncodeSession context_id=%d done pre-destroy cuCtxPopCurrent", (int) nvCtx->contextId);
        }
        nvCtx->encode->encoder = NULL;
    }

    if (nvCtx->encode->encodeInputBuffer != 0) {
        bool pushed = false;
        LOG(
            "destroyEncodeSession context_id=%d begin cuCtxPushCurrent inputBuffer=%p",
            (int) nvCtx->contextId,
            (void *) nvCtx->encode->encodeInputBuffer
        );
        if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPushCurrent(drv->cudaContext))) {
            hadError = true;
            LOG("destroyEncodeSession context_id=%d failed to push CUDA context before input free", (int) nvCtx->contextId);
        } else {
            pushed = true;
            LOG("destroyEncodeSession context_id=%d done cuCtxPushCurrent", (int) nvCtx->contextId);
            pthread_once(&cuda_ctx_sync_once, initCudaCtxSynchronizeSymbol);
            if (optionalCuCtxSynchronize != NULL) {
                LOG("destroyEncodeSession context_id=%d begin cuCtxSynchronize", (int) nvCtx->contextId);
                if (CHECK_CUDA_RESULT(optionalCuCtxSynchronize())) {
                    hadError = true;
                    LOG("destroyEncodeSession context_id=%d cuCtxSynchronize failed before input free", (int) nvCtx->contextId);
                }
                LOG("destroyEncodeSession context_id=%d done cuCtxSynchronize", (int) nvCtx->contextId);
            }
            LOG(
                "destroyEncodeSession context_id=%d begin cuMemFree inputBuffer=%p bytes=%zu",
                (int) nvCtx->contextId,
                (void *) nvCtx->encode->encodeInputBuffer,
                nvCtx->encode->encodeInputBytes
            );
            if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuMemFree(nvCtx->encode->encodeInputBuffer))) {
                hadError = true;
                LOG(
                    "destroyEncodeSession context_id=%d cuMemFree failed for inputBuffer=%p bytes=%zu pitch=%zu",
                    (int) nvCtx->contextId,
                    (void *) nvCtx->encode->encodeInputBuffer,
                    nvCtx->encode->encodeInputBytes,
                    nvCtx->encode->encodeInputPitch
                );
            } else if (nvCtx->encode->encodeInputBytes > 0) {
                noteEncodeInputFree(nvCtx->encode->encodeInputBytes);
            }
            LOG("destroyEncodeSession context_id=%d done cuMemFree", (int) nvCtx->contextId);
        }

        if (pushed) {
            LOG("destroyEncodeSession context_id=%d begin cuCtxPopCurrent", (int) nvCtx->contextId);
            if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPopCurrent(NULL))) {
                hadError = true;
                LOG("destroyEncodeSession context_id=%d failed to pop CUDA context after input free", (int) nvCtx->contextId);
            }
            LOG("destroyEncodeSession context_id=%d done cuCtxPopCurrent", (int) nvCtx->contextId);
        }

        nvCtx->encode->encodeInputBuffer = 0;
        nvCtx->encode->encodeInputBytes = 0;
        nvCtx->encode->encodeInputPitch = 0;
    }

    memset(&nvCtx->encode->encodeApi, 0, sizeof(nvCtx->encode->encodeApi));
    nvCtx->encode->encodeNvencApiVersion = 0;
    nvCtx->encode->encodeSessionInitialized = false;
    nvCtx->encode->encodeConfigDirty = false;

    LOG("encode session destroyed context_id=%d", (int) nvCtx->contextId);
    const uint64_t liveEncodeSessions =
        counterLoad(&nvencSessionOpenCount) -
        counterLoad(&nvencSessionDestroyCount);
    if (liveEncodeSessions == 0) {
        size_t otherLiveCodecContexts = 0;
        uint32_t activeInstances = 0;
        bool canRunDriverGlobalLastSessionCleanup = false;

        pthread_mutex_lock(&drv->objectCreationMutex);
        otherLiveCodecContexts = countOtherLiveCodecContextsLocked(drv, nvCtx->contextId);
        activeInstances = nvDriverInstanceCount();
        canRunDriverGlobalLastSessionCleanup =
            otherLiveCodecContexts == 0 && activeInstances == 1;

        if (!canRunDriverGlobalLastSessionCleanup) {
            pthread_mutex_unlock(&drv->objectCreationMutex);
            LOG(
                "Deferring driver-global last-session cleanup context_id=%d live_encode_sessions=%llu other_codec_contexts=%zu driver_instances=%u",
                (int) nvCtx->contextId,
                (unsigned long long) liveEncodeSessions,
                otherLiveCodecContexts,
                activeInstances
            );
        } else {
            directAdvanceResourceEpoch();
            bool releasePushed = false;
            LOG(
                "destroyEncodeSession context_id=%d begin releaseOldImportGpuCopyBackingCudaViewsAfterLastSession",
                (int) nvCtx->contextId
            );
            if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPushCurrent(drv->cudaContext))) {
                hadError = true;
                LOG(
                    "destroyEncodeSession context_id=%d failed cuCtxPushCurrent before releaseOldImportGpuCopyBackingCudaViewsAfterLastSession",
                    (int) nvCtx->contextId
                );
            } else {
                releasePushed = true;
                directReleaseOldImportGpuCopyBackingCudaViews(drv);
            }
            if (releasePushed) {
                if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPopCurrent(NULL))) {
                    hadError = true;
                    LOG(
                        "destroyEncodeSession context_id=%d failed cuCtxPopCurrent after releaseOldImportGpuCopyBackingCudaViewsAfterLastSession",
                        (int) nvCtx->contextId
                    );
                }
            }
            LOG(
                "destroyEncodeSession context_id=%d done releaseOldImportGpuCopyBackingCudaViewsAfterLastSession",
                (int) nvCtx->contextId
            );
            if (isTruthyEnv(getenv("NVD_EXPERIMENTAL_PURGE_OLD_IMPORT_GPU_COPY_BACKINGS_ON_LAST_SESSION_DESTROY"))) {
                bool purgePushed = false;
                LOG(
                    "destroyEncodeSession context_id=%d begin purgeOldImportGpuCopyBackingsAfterLastSession",
                    (int) nvCtx->contextId
                );
                if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPushCurrent(drv->cudaContext))) {
                    hadError = true;
                    LOG(
                        "destroyEncodeSession context_id=%d failed cuCtxPushCurrent before purgeOldImportGpuCopyBackingsAfterLastSession",
                        (int) nvCtx->contextId
                    );
                } else {
                    purgePushed = true;
                    directPurgeOldImportGpuCopyBackings(drv);
                }
                if (purgePushed) {
                    if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPopCurrent(NULL))) {
                        hadError = true;
                        LOG(
                            "destroyEncodeSession context_id=%d failed cuCtxPopCurrent after purgeOldImportGpuCopyBackingsAfterLastSession",
                            (int) nvCtx->contextId
                        );
                    }
                }
                LOG(
                    "destroyEncodeSession context_id=%d done purgeOldImportGpuCopyBackingsAfterLastSession",
                    (int) nvCtx->contextId
                );
            }
            if (nvEnableExperimentalDirectEncodeCudaArrayNv12() ||
                nvEnableExperimentalDirectEncodeCudaPtrNv12()) {
                LOG(
                    "destroyEncodeSession context_id=%d skipping CUDA recycle after last session while experimental direct NV12 path is enabled",
                    (int) nvCtx->contextId
                );
            } else {
                LOG("destroyEncodeSession context_id=%d begin recycleCudaContextAfterLastSession", (int) nvCtx->contextId);
                recycleCudaContextAfterLastSession(drv, "all_sessions_destroyed");
                LOG("destroyEncodeSession context_id=%d done recycleCudaContextAfterLastSession", (int) nvCtx->contextId);
            }
            pthread_mutex_unlock(&drv->objectCreationMutex);
        }
    }
    return !hadError;
}

static bool reconfigureEncodeSession(NVContext *nvCtx) {
    if (!nvCtx->encode->encodeConfigDirty) {
        return true;
    }

    NV_ENC_CONFIG config = nvCtx->encode->encodeConfig;
    NV_ENC_INITIALIZE_PARAMS params = nvCtx->encode->encodeInitParams;
    configureEncodeRateControl(nvCtx, &config.rcParams);
    params.encodeConfig = &config;
    params.frameRateNum = nvCtx->encode->encodeFrameRateNum > 0 ? nvCtx->encode->encodeFrameRateNum : 30;
    params.frameRateDen = nvCtx->encode->encodeFrameRateDen > 0 ? nvCtx->encode->encodeFrameRateDen : 1;
    if (memcmp(&config.rcParams, &nvCtx->encode->encodeConfig.rcParams, sizeof(config.rcParams)) == 0 &&
        params.frameRateNum == nvCtx->encode->encodeInitParams.frameRateNum &&
        params.frameRateDen == nvCtx->encode->encodeInitParams.frameRateDen) {
        nvCtx->encode->encodeConfigDirty = false;
        return true;
    }

    if (nvCtx->encode->encodeApi.nvEncReconfigureEncoder == NULL) {
        LOG("NVENC cannot apply updated rate-control parameters: reconfigure API unavailable");
        return false;
    }
    NV_ENC_RECONFIGURE_PARAMS reconfigure = {0};
    reconfigure.version = nvencStructVersionForApi(
        NV_ENC_RECONFIGURE_PARAMS_VER, nvCtx->encode->encodeNvencApiVersion);
    reconfigure.reInitEncodeParams = params;
    if (!checkNvencStatus(
            nvCtx->encode->encodeApi.nvEncReconfigureEncoder(nvCtx->encode->encoder, &reconfigure),
            "nvEncReconfigureEncoder")) {
        return false;
    }

    nvCtx->encode->encodeConfig = config;
    nvCtx->encode->encodeInitParams = params;
    nvCtx->encode->encodeInitParams.encodeConfig = &nvCtx->encode->encodeConfig;
    nvCtx->encode->encodeConfigDirty = false;
    LOG("reconfigured encoder: bitrate=%u maxBitrate=%u fps=%u/%u",
        config.rcParams.averageBitRate, config.rcParams.maxBitRate,
        params.frameRateNum, params.frameRateDen);
    return true;
}

static bool initEncodeSession(NVContext *nvCtx) {
    if (nvCtx->encode->encodeSessionInitialized) {
        return reconfigureEncodeSession(nvCtx);
    }

    NVDriver *drv = nvCtx->drv;
    if (drv->nv == NULL) {
        LOG("NVENC loader is unavailable");
        LOG("cannot initialize session: NVENC loader is unavailable");
        return false;
    }
    if (!isEncodeProfileSupportedByDriver(drv, nvCtx->profile)) {
        LOG("%s NVENC is not supported on this system", getEncodeCodecName(nvCtx->profile));
        LOG("cannot initialize session: %s NVENC is unavailable", getEncodeCodecName(nvCtx->profile));
        return false;
    }

    NV_ENC_BUFFER_FORMAT inputBufferFormat = nvCtx->encode->encodeInputFormat;
    if (inputBufferFormat == NV_ENC_BUFFER_FORMAT_UNDEFINED && nvCtx->renderTarget != NULL) {
        inputBufferFormat = surfaceFormatToEncodeInputBufferFormat(
            nvCtx->renderTarget->format,
            nvCtx->renderTarget->chromaFormat,
            nvCtx->renderTarget->bitDepth
        );
    }
    if (inputBufferFormat == NV_ENC_BUFFER_FORMAT_UNDEFINED) {
        inputBufferFormat = encodeProfileToInputBufferFormat(nvCtx->profile);
    }
    GUID encodeGuid = vaProfileToEncodeGuid(nvCtx->profile);
    GUID profileGuid = vaProfileToEncodeProfileGuid(nvCtx->profile, inputBufferFormat);
    nvCtx->encode->encodeInputFormat = inputBufferFormat;

    const int rtSurfaceFormat = nvCtx->renderTarget ? (int) nvCtx->renderTarget->format : -1;
    const int rtChromaFormat = nvCtx->renderTarget ? (int) nvCtx->renderTarget->chromaFormat : -1;
    const int rtBitDepth = nvCtx->renderTarget ? nvCtx->renderTarget->bitDepth : -1;

    LOG(
        "initializing encode session profile=%d size=%ux%u rc=0x%x bitrate=%u target=%u fps=%u/%u intra=%u idr=%u ip=%u inputFmt=0x%x rtSurface=%d rtChroma=%d rtBitDepth=%d initialQp=%u minQp=%u maxQp=%u",
        nvCtx->profile,
        nvCtx->width,
        nvCtx->height,
        nvCtx->encode->encodeRateControl,
        nvCtx->encode->encodeBitrate,
        nvCtx->encode->encodeTargetPercentage,
        nvCtx->encode->encodeFrameRateNum,
        nvCtx->encode->encodeFrameRateDen,
        nvCtx->encode->encodeIntraPeriod,
        nvCtx->encode->encodeIntraIDRPeriod,
        nvCtx->encode->encodeIPPeriod,
        inputBufferFormat,
        rtSurfaceFormat,
        rtChromaFormat,
        rtBitDepth,
        nvCtx->encode->encodeInitialQp,
        nvCtx->encode->encodeMinQp,
        nvCtx->encode->encodeMaxQp
    );

    const uint32_t negotiatedApiVersion = negotiateNvencApiVersion(drv, "encode session");
    nvCtx->encode->encodeNvencApiVersion = negotiatedApiVersion;

    memset(&nvCtx->encode->encodeApi, 0, sizeof(nvCtx->encode->encodeApi));
    nvCtx->encode->encodeApi.version = nvencStructVersionForApi(
        NV_ENCODE_API_FUNCTION_LIST_VER,
        negotiatedApiVersion
    );
    if (!checkNvencStatus(drv->nv->NvEncodeAPICreateInstance(&nvCtx->encode->encodeApi), "NvEncodeAPICreateInstance")) {
        return false;
    }

    if (nvCtx->encode->encodeApi.nvEncOpenEncodeSessionEx == NULL ||
        nvCtx->encode->encodeApi.nvEncInitializeEncoder == NULL ||
        nvCtx->encode->encodeApi.nvEncRegisterResource == NULL ||
        nvCtx->encode->encodeApi.nvEncMapInputResource == NULL ||
        nvCtx->encode->encodeApi.nvEncUnmapInputResource == NULL ||
        nvCtx->encode->encodeApi.nvEncEncodePicture == NULL ||
        nvCtx->encode->encodeApi.nvEncCreateBitstreamBuffer == NULL ||
        nvCtx->encode->encodeApi.nvEncLockBitstream == NULL ||
        nvCtx->encode->encodeApi.nvEncUnlockBitstream == NULL ||
        nvCtx->encode->encodeApi.nvEncDestroyEncoder == NULL) {
        LOG("Required NVENC functions are not available");
        LOG("cannot initialize session: required NVENC symbols are missing");
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams = {0};
    openParams.version = nvencStructVersionForApi(
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER,
        negotiatedApiVersion
    );
    openParams.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    openParams.device = drv->cudaContext;
    openParams.apiVersion = negotiatedApiVersion;

    NVENCSTATUS status = NV_ENC_SUCCESS;

    status = nvCtx->encode->encodeApi.nvEncOpenEncodeSessionEx(&openParams, &nvCtx->encode->encoder);
    if (!checkNvencStatus(status, "nvEncOpenEncodeSessionEx")) {
        LOG(
            "nvEncOpenEncodeSessionEx failed context_id=%d profile=%d entrypoint=%d size=%ux%u inputFmt=0x%x api=0x%x cuda_ctx=%p",
            (int) nvCtx->contextId,
            (int) nvCtx->profile,
            (int) nvCtx->entrypoint,
            nvCtx->width,
            nvCtx->height,
            (unsigned int) nvCtx->encode->encodeInputFormat,
            negotiatedApiVersion,
            drv->cudaContext
        );
        return false;
    }
    noteNvencSessionOpen(nvCtx->encode->encoder);
    LOG("nvEncOpenEncodeSessionEx succeeded context_id=%d encoder=%p", (int) nvCtx->contextId, nvCtx->encode->encoder);

    NV_ENC_PRESET_CONFIG preset = {0};
    preset.version = nvencStructVersionForApi(NV_ENC_PRESET_CONFIG_VER, negotiatedApiVersion);
    preset.presetCfg.version = nvencStructVersionForApi(NV_ENC_CONFIG_VER, negotiatedApiVersion);
    if (nvCtx->encode->encodeApi.nvEncGetEncodePresetConfigEx != NULL) {
        checkNvencStatus(
            nvCtx->encode->encodeApi.nvEncGetEncodePresetConfigEx(
                nvCtx->encode->encoder,
                encodeGuid,
                NV_ENC_PRESET_P4_GUID,
                NV_ENC_TUNING_INFO_LOW_LATENCY,
                &preset
            ),
            "nvEncGetEncodePresetConfigEx");
    } else if (nvCtx->encode->encodeApi.nvEncGetEncodePresetConfig != NULL) {
        checkNvencStatus(
            nvCtx->encode->encodeApi.nvEncGetEncodePresetConfig(
                nvCtx->encode->encoder,
                encodeGuid,
                NV_ENC_PRESET_P4_GUID,
                &preset
            ),
            "nvEncGetEncodePresetConfig");
    }

    NV_ENC_CONFIG encodeConfig = preset.presetCfg;
    if (encodeConfig.version == 0) {
        memset(&encodeConfig, 0, sizeof(encodeConfig));
        encodeConfig.version = nvencStructVersionForApi(NV_ENC_CONFIG_VER, negotiatedApiVersion);
    } else {
        encodeConfig.version = nvencStructVersionForApi(NV_ENC_CONFIG_VER, negotiatedApiVersion);
    }

    encodeConfig.profileGUID = profileGuid;
    encodeConfig.gopLength = nvCtx->encode->encodeIntraPeriod > 0 ? nvCtx->encode->encodeIntraPeriod : NVENC_INFINITE_GOPLENGTH;
    encodeConfig.frameIntervalP = 1;
    encodeConfig.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;
    configureEncodeRateControl(nvCtx, &encodeConfig.rcParams);

    uint32_t codecIdrPeriod = nvCtx->encode->encodeIntraIDRPeriod > 0 ? nvCtx->encode->encodeIntraIDRPeriod : encodeConfig.gopLength;
    if (isH264EncodeProfile(nvCtx->profile)) {
        const uint32_t h264ChromaFormatIDC =
            (inputBufferFormat == NV_ENC_BUFFER_FORMAT_YUV444 ||
             inputBufferFormat == NV_ENC_BUFFER_FORMAT_YUV444_10BIT) ? 3u : 1u;
        const uint32_t h264BitDepthMinus8 =
            (inputBufferFormat == NV_ENC_BUFFER_FORMAT_YUV420_10BIT ||
             inputBufferFormat == NV_ENC_BUFFER_FORMAT_YUV444_10BIT) ? 2u : 0u;
        encodeConfig.encodeCodecConfig.h264Config.idrPeriod = codecIdrPeriod;
        encodeConfig.encodeCodecConfig.h264Config.repeatSPSPPS = 1;
        encodeConfig.encodeCodecConfig.h264Config.chromaFormatIDC = h264ChromaFormatIDC;
        setH264ConfigBitDepth(&encodeConfig.encodeCodecConfig.h264Config, h264BitDepthMinus8);
        encodeConfig.encodeCodecConfig.h264Config.maxNumRefFrames = 2;
    } else if (isHEVCEncodeProfile(nvCtx->profile)) {
        uint32_t hevcChromaFormatIDC = 1;
        if (isHEVC444EncodeProfile(nvCtx->profile)) {
            hevcChromaFormatIDC = 3;
        } else if (isHEVC422EncodeProfile(nvCtx->profile)) {
            hevcChromaFormatIDC = 2;
        }
        uint32_t hevcBitDepthMinus8 = 0;
        if (inputBufferFormat == NV_ENC_BUFFER_FORMAT_YUV420_10BIT ||
            inputBufferFormat == NV_ENC_BUFFER_FORMAT_YUV444_10BIT
#if NVENCAPI_MAJOR_VERSION >= 13
            || inputBufferFormat == NV_ENC_BUFFER_FORMAT_P210
#endif
           ) {
            hevcBitDepthMinus8 = 2;
        }
        encodeConfig.encodeCodecConfig.hevcConfig.idrPeriod = codecIdrPeriod;
        encodeConfig.encodeCodecConfig.hevcConfig.repeatSPSPPS = 1;
        encodeConfig.encodeCodecConfig.hevcConfig.chromaFormatIDC = hevcChromaFormatIDC;
        setHevcConfigBitDepth(&encodeConfig.encodeCodecConfig.hevcConfig, hevcBitDepthMinus8);
        encodeConfig.encodeCodecConfig.hevcConfig.maxNumRefFramesInDPB = 2;
    } else if (isAV1EncodeProfile(nvCtx->profile)) {
        const uint32_t av1BitDepthMinus8 =
            inputBufferFormat == NV_ENC_BUFFER_FORMAT_YUV420_10BIT ? 2 : 0;
        encodeConfig.encodeCodecConfig.av1Config.idrPeriod = codecIdrPeriod;
        encodeConfig.encodeCodecConfig.av1Config.repeatSeqHdr = 1;
        encodeConfig.encodeCodecConfig.av1Config.chromaFormatIDC = 1;
        setAv1ConfigBitDepth(&encodeConfig.encodeCodecConfig.av1Config, av1BitDepthMinus8);
        encodeConfig.encodeCodecConfig.av1Config.maxNumRefFramesInDPB = 2;
    } else {
        LOG("unsupported encode profile=%d during session initialization", nvCtx->profile);
        destroyEncodeSession(nvCtx);
        return false;
    }

    NV_ENC_INITIALIZE_PARAMS initParams = {0};
    initParams.version = nvencStructVersionForApi(NV_ENC_INITIALIZE_PARAMS_VER, negotiatedApiVersion);
    initParams.encodeGUID = encodeGuid;
    initParams.presetGUID = NV_ENC_PRESET_P4_GUID;
    initParams.encodeWidth = nvCtx->width;
    initParams.encodeHeight = nvCtx->height;
    initParams.darWidth = nvCtx->width;
    initParams.darHeight = nvCtx->height;
    initParams.frameRateNum = nvCtx->encode->encodeFrameRateNum > 0 ? nvCtx->encode->encodeFrameRateNum : 30;
    initParams.frameRateDen = nvCtx->encode->encodeFrameRateDen > 0 ? nvCtx->encode->encodeFrameRateDen : 1;
    initParams.enableEncodeAsync = 0;
    initParams.enablePTD = 1;
    initParams.tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY;
    initParams.encodeConfig = &encodeConfig;

    LOG(
        "encoder config prepared: codec=%s gop=%u idr=%u frameIntervalP=%u bitrate=%u rcMode=%d fps=%u/%u inputFmt=0x%x",
        getEncodeCodecName(nvCtx->profile),
        encodeConfig.gopLength,
        codecIdrPeriod,
        encodeConfig.frameIntervalP,
        encodeConfig.rcParams.averageBitRate,
        encodeConfig.rcParams.rateControlMode,
        initParams.frameRateNum,
        initParams.frameRateDen,
        inputBufferFormat
    );

    status = nvCtx->encode->encodeApi.nvEncInitializeEncoder(nvCtx->encode->encoder, &initParams);
    if (!checkNvencStatus(status, "nvEncInitializeEncoder")) {
        destroyEncodeSession(nvCtx);
        return false;
    }
    LOG("nvEncInitializeEncoder succeeded");

    NV_ENC_CREATE_BITSTREAM_BUFFER bitstreamParams = {0};
    bitstreamParams.version = nvencStructVersionForApi(
        NV_ENC_CREATE_BITSTREAM_BUFFER_VER,
        negotiatedApiVersion
    );
    status = nvCtx->encode->encodeApi.nvEncCreateBitstreamBuffer(nvCtx->encode->encoder, &bitstreamParams);
    if (!checkNvencStatus(status, "nvEncCreateBitstreamBuffer")) {
        destroyEncodeSession(nvCtx);
        return false;
    }
    nvCtx->encode->encodeBitstream = bitstreamParams.bitstreamBuffer;
    noteNvencBitstreamCreate(nvCtx->encode->encodeBitstream);
    LOG("bitstream buffer created context_id=%d handle=%p", (int) nvCtx->contextId, nvCtx->encode->encodeBitstream);

    const bool deferLegacyStagingInput =
        (nvEnableExperimentalDirectEncodeCudaArrayNv12() ||
         nvEnableExperimentalDirectEncodeCudaPtrNv12()) &&
        inputBufferFormat == NV_ENC_BUFFER_FORMAT_NV12;
    if (!deferLegacyStagingInput) {
        if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPushCurrent(drv->cudaContext))) {
            destroyEncodeSession(nvCtx);
            return false;
        }
        if (!ensureEncodeInputRegisteredCurrentContext(nvCtx)) {
            nvCudaFunctions()->cuCtxPopCurrent(NULL);
            destroyEncodeSession(nvCtx);
            return false;
        }
        if (CHECK_CUDA_RESULT(nvCudaFunctions()->cuCtxPopCurrent(NULL))) {
            destroyEncodeSession(nvCtx);
            return false;
        }
    } else {
        LOG(
            "deferring legacy staging input allocation/register for context_id=%d while experimental direct NV12 path is enabled",
            (int) nvCtx->contextId
        );
    }

    nvCtx->encode->encodeConfig = encodeConfig;
    nvCtx->encode->encodeInitParams = initParams;
    nvCtx->encode->encodeInitParams.encodeConfig = &nvCtx->encode->encodeConfig;
    nvCtx->encode->encodeConfigDirty = false;
    nvCtx->encode->encodeSessionInitialized = true;
    LOG("encode session initialized successfully context_id=%d", (int) nvCtx->contextId);
    return true;
}

static bool encodeGuidListContains(const GUID *guidList, uint32_t guidCount, const GUID *targetGuid) {
    if (guidList == NULL || targetGuid == NULL) {
        return false;
    }
    for (uint32_t i = 0; i < guidCount; i++) {
        if (guidEqual(&guidList[i], targetGuid)) {
            return true;
        }
    }
    return false;
}

static bool queryEncodeCapabilityFromSession(
    NV_ENCODE_API_FUNCTION_LIST *api,
    void *encoder,
    uint32_t negotiatedApiVersion,
    const GUID *encodeGuid,
    NV_ENC_CAPS capsToQuery,
    const char *capName
) {
    NV_ENC_CAPS_PARAM capsParam = {0};
    capsParam.version = nvencStructVersionForApi(NV_ENC_CAPS_PARAM_VER, negotiatedApiVersion);
    capsParam.capsToQuery = capsToQuery;

    int capsValue = 0;
    const bool ok = checkNvencStatus(
        api->nvEncGetEncodeCaps(encoder, *encodeGuid, &capsParam, &capsValue),
        "nvEncGetEncodeCaps"
    );
    if (!ok) {
        return false;
    }

    LOG(
        "encode caps probe result: %s capsToQuery=%d value=%d",
        capName,
        (int) capsToQuery,
        capsValue
    );
    return capsValue > 0;
}

static void resetEncodeSupport(NVDriver *drv) {
    drv->supportsEncodeH264 = false;
    drv->supportsEncodeHEVC = false;
    drv->supportsEncodeAV1 = false;
    drv->supportsEncodeH26410Bit = false;
    drv->supportsEncodeH264444 = false;
    drv->supportsEncodeAV110Bit = false;
    drv->supportsEncodeHEVC10Bit = false;
    drv->supportsEncodeHEVC422 = false;
    drv->supportsEncodeHEVC444 = false;
}

static void applyEncodeProbeCacheToDriver(NVDriver *drv, const EncodeProbeCache *cache) {
    drv->supportsEncodeH264 = cache->supportsEncodeH264;
    drv->supportsEncodeH26410Bit = cache->supportsEncodeH26410Bit;
    drv->supportsEncodeH264444 = cache->supportsEncodeH264444;
    drv->supportsEncodeHEVC = cache->supportsEncodeHEVC;
    drv->supportsEncodeAV1 = cache->supportsEncodeAV1;
    drv->supportsEncodeAV110Bit = cache->supportsEncodeAV110Bit;
    drv->supportsEncodeHEVC10Bit = cache->supportsEncodeHEVC10Bit;
    drv->supportsEncodeHEVC422 = cache->supportsEncodeHEVC422;
    drv->supportsEncodeHEVC444 = cache->supportsEncodeHEVC444;
}

static void updateEncodeProbeCacheFromDriver(const NVDriver *drv, EncodeProbeCache *cache) {
    cache->supportsEncodeH264 = drv->supportsEncodeH264;
    cache->supportsEncodeH26410Bit = drv->supportsEncodeH26410Bit;
    cache->supportsEncodeH264444 = drv->supportsEncodeH264444;
    cache->supportsEncodeHEVC = drv->supportsEncodeHEVC;
    cache->supportsEncodeAV1 = drv->supportsEncodeAV1;
    cache->supportsEncodeAV110Bit = drv->supportsEncodeAV110Bit;
    cache->supportsEncodeHEVC10Bit = drv->supportsEncodeHEVC10Bit;
    cache->supportsEncodeHEVC422 = drv->supportsEncodeHEVC422;
    cache->supportsEncodeHEVC444 = drv->supportsEncodeHEVC444;
}

void probeEncodeSupport(NVDriver *drv) {
    resetEncodeSupport(drv);
    if (!drv->enableNvenc) {
        return;
    }
    pthread_mutex_lock(&nvenc_loader_mutex);
    if (nv == NULL && nvenc_load_functions(&nv, NULL) != 0) {
        nv = NULL;
        LOG("NVENC library not available, encode entrypoints will be disabled");
    }
    drv->nv = nv;
    pthread_mutex_unlock(&nvenc_loader_mutex);
    const bool cacheEnabled = isEncodeProbeCacheEnabled();

    if (cacheEnabled) {
        pthread_mutex_lock(&encode_probe_cache_mutex);
        if (encodeProbeCache.valid && encodeProbeCache.gpuId == drv->cudaGpuId) {
            applyEncodeProbeCacheToDriver(drv, &encodeProbeCache);
            pthread_mutex_unlock(&encode_probe_cache_mutex);
            LOG("encode capability probe cache hit: gpu=%d", drv->cudaGpuId);
            return;
        }
        pthread_mutex_unlock(&encode_probe_cache_mutex);
    } else {
        LOG("encode capability probe cache disabled via NVD_ENCODE_PROBE_CACHE=0");
    }

    if (drv->nv == NULL) {
        LOG("encode capability probe skipped: NVENC loader is unavailable");
        return;
    }

    const uint32_t negotiatedApiVersion = negotiateNvencApiVersion(drv, "encode probe");
    char persistentCachePath[PATH_MAX] = {0};
    if (cacheEnabled) {
        if (buildEncodeProbePersistentCachePath(drv, negotiatedApiVersion, persistentCachePath, sizeof(persistentCachePath)) &&
            loadEncodeProbePersistentCache(persistentCachePath, drv)) {
            pthread_mutex_lock(&encode_probe_cache_mutex);
            encodeProbeCache.valid = true;
            encodeProbeCache.gpuId = drv->cudaGpuId;
            updateEncodeProbeCacheFromDriver(drv, &encodeProbeCache);
            pthread_mutex_unlock(&encode_probe_cache_mutex);
            LOG("encode capability probe persistent cache hit: %s", persistentCachePath);
            return;
        }
    }

    NV_ENCODE_API_FUNCTION_LIST api = {0};
    api.version = nvencStructVersionForApi(NV_ENCODE_API_FUNCTION_LIST_VER, negotiatedApiVersion);
    if (!checkNvencStatus(drv->nv->NvEncodeAPICreateInstance(&api), "NvEncodeAPICreateInstance")) {
        return;
    }

    if (api.nvEncOpenEncodeSessionEx == NULL ||
        api.nvEncGetEncodeGUIDCount == NULL ||
        api.nvEncGetEncodeGUIDs == NULL ||
        api.nvEncDestroyEncoder == NULL) {
        LOG(
            "encode capability probe skipped: required symbols missing open=%p getGuidCount=%p getGuids=%p destroy=%p",
            (void *) api.nvEncOpenEncodeSessionEx,
            (void *) api.nvEncGetEncodeGUIDCount,
            (void *) api.nvEncGetEncodeGUIDs,
            (void *) api.nvEncDestroyEncoder
        );
        return;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams = {0};
    openParams.version = nvencStructVersionForApi(
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER,
        negotiatedApiVersion
    );
    openParams.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    openParams.device = drv->cudaContext;
    openParams.apiVersion = negotiatedApiVersion;

    void *encoder = NULL;
    GUID *encodeGuids = NULL;
    uint32_t encodeGuidCount = 0;
    bool cacheable = false;

    if (!checkNvencStatus(api.nvEncOpenEncodeSessionEx(&openParams, &encoder), "nvEncOpenEncodeSessionEx")) {
        LOG("encode capability probe: nvEncOpenEncodeSessionEx failed");
        return;
    }
    cacheable = true;

    if (checkNvencStatus(api.nvEncGetEncodeGUIDCount(encoder, &encodeGuidCount), "nvEncGetEncodeGUIDCount") &&
        encodeGuidCount > 0) {
        encodeGuids = calloc(encodeGuidCount, sizeof(GUID));
        if (encodeGuids != NULL &&
            !checkNvencStatus(
                api.nvEncGetEncodeGUIDs(encoder, encodeGuids, encodeGuidCount, &encodeGuidCount),
                "nvEncGetEncodeGUIDs"
            )) {
            free(encodeGuids);
            encodeGuids = NULL;
            encodeGuidCount = 0;
        }
    }

    drv->supportsEncodeH264 =
        encodeGuidListContains(encodeGuids, encodeGuidCount, &NV_ENC_CODEC_H264_GUID);
    drv->supportsEncodeHEVC =
        encodeGuidListContains(encodeGuids, encodeGuidCount, &NV_ENC_CODEC_HEVC_GUID);
    drv->supportsEncodeAV1 =
        encodeGuidListContains(encodeGuids, encodeGuidCount, &NV_ENC_CODEC_AV1_GUID);

    LOG(
        "encode capability probe result: codec=H.264 supported=%d guidCount=%u",
        drv->supportsEncodeH264,
        encodeGuidCount
    );
    LOG(
        "encode capability probe result: codec=HEVC supported=%d guidCount=%u",
        drv->supportsEncodeHEVC,
        encodeGuidCount
    );
    LOG(
        "encode capability probe result: codec=AV1 supported=%d guidCount=%u",
        drv->supportsEncodeAV1,
        encodeGuidCount
    );

    if (api.nvEncGetEncodeCaps == NULL) {
        LOG(
            "encode caps probe skipped: open=%p getCaps=%p destroy=%p",
            (void *) api.nvEncOpenEncodeSessionEx,
            (void *) api.nvEncGetEncodeCaps,
            (void *) api.nvEncDestroyEncoder
        );
        goto cleanup;
    }

    if (drv->supportsEncodeH264) {
#if NVENCAPI_MAJOR_VERSION >= 13
        drv->supportsEncodeH26410Bit = queryEncodeCapabilityFromSession(
            &api,
            encoder,
            negotiatedApiVersion,
            &NV_ENC_CODEC_H264_GUID,
            NV_ENC_CAPS_SUPPORT_10BIT_ENCODE,
            "H.264 10-bit encode"
        );
#else
        LOG("H.264 10-bit encode probe skipped: ffnvcodec headers are older than 13.x");
#endif
        drv->supportsEncodeH264444 = queryEncodeCapabilityFromSession(
            &api,
            encoder,
            negotiatedApiVersion,
            &NV_ENC_CODEC_H264_GUID,
            NV_ENC_CAPS_SUPPORT_YUV444_ENCODE,
            "H.264 YUV444 encode"
        );
    }
    if (drv->supportsEncodeAV1) {
        drv->supportsEncodeAV110Bit = queryEncodeCapabilityFromSession(
            &api,
            encoder,
            negotiatedApiVersion,
            &NV_ENC_CODEC_AV1_GUID,
            NV_ENC_CAPS_SUPPORT_10BIT_ENCODE,
            "AV1 10-bit encode"
        );
    }
    if (drv->supportsEncodeHEVC) {
        drv->supportsEncodeHEVC10Bit = queryEncodeCapabilityFromSession(
            &api,
            encoder,
            negotiatedApiVersion,
            &NV_ENC_CODEC_HEVC_GUID,
            NV_ENC_CAPS_SUPPORT_10BIT_ENCODE,
            "HEVC 10-bit encode"
        );
#if NVENCAPI_MAJOR_VERSION >= 13
        drv->supportsEncodeHEVC422 = queryEncodeCapabilityFromSession(
            &api,
            encoder,
            negotiatedApiVersion,
            &NV_ENC_CODEC_HEVC_GUID,
            NV_ENC_CAPS_SUPPORT_YUV422_ENCODE,
            "HEVC YUV422 encode"
        );
#else
        LOG("HEVC YUV422 encode probe skipped: ffnvcodec headers are older than 13.x");
#endif
        drv->supportsEncodeHEVC444 = queryEncodeCapabilityFromSession(
            &api,
            encoder,
            negotiatedApiVersion,
            &NV_ENC_CODEC_HEVC_GUID,
            NV_ENC_CAPS_SUPPORT_YUV444_ENCODE,
            "HEVC YUV444 encode"
        );
    }

cleanup:
    if (cacheable && cacheEnabled) {
        pthread_mutex_lock(&encode_probe_cache_mutex);
        encodeProbeCache.valid = true;
        encodeProbeCache.gpuId = drv->cudaGpuId;
        updateEncodeProbeCacheFromDriver(drv, &encodeProbeCache);
        pthread_mutex_unlock(&encode_probe_cache_mutex);
        if (persistentCachePath[0] != '\0') {
            storeEncodeProbePersistentCache(persistentCachePath, drv);
        }
    }
    free(encodeGuids);
    if (encoder != NULL) {
        checkNvencStatus(api.nvEncDestroyEncoder(encoder), "nvEncDestroyEncoder");
    }
}

VAStatus nvEncodeEndPicture(VADriverContextP ctx, NVContext *nvCtx) {
    NVDriver *drv = (NVDriver*) ctx->pDriverData;
    NVSurface *surface = nvCtx->renderTarget;
    const uint32_t negotiatedApiVersion =
        nvCtx->encode->encodeNvencApiVersion != 0 ? nvCtx->encode->encodeNvencApiVersion : NVENCAPI_VERSION;
    NV_ENC_MAP_INPUT_RESOURCE mapInput = {0};
    NV_ENC_REGISTERED_PTR directRegisteredInput = NULL;
    uint32_t inputPitchForFrame = 0;
    const uint64_t encodeInputTimestamp = nvCtx->encode->encodeFrameIdx;
    bool usingDirectEncodeInput = false;
    bool allowDirectCudaPtrRetry = nvEnableExperimentalDirectEncodeCudaPtrNv12();
    bool allowDirectCudaArrayRetry = nvEnableExperimentalDirectEncodeCudaArrayNv12();
    LOG(
        "begin: surface=%p codedBuffer=%u forceIDR=%d frameIdx=%llu sessionInitialized=%d",
        (void *) surface,
        nvCtx->encode->encodeCodedBuffer,
        nvCtx->encode->encodeForceIDR,
        (unsigned long long) nvCtx->encode->encodeFrameIdx,
        nvCtx->encode->encodeSessionInitialized
    );

    if (surface == NULL) {
        LOG("failed: render target surface is NULL");
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    if (nvCtx->encode->encodeCodedBuffer == VA_INVALID_ID) {
        LOG("failed: coded buffer id is invalid");
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    NVBuffer *codedBuffer = (NVBuffer *) getObjectPtr(drv, OBJECT_TYPE_BUFFER, nvCtx->encode->encodeCodedBuffer);
    if (codedBuffer == NULL || codedBuffer->bufferType != VAEncCodedBufferType) {
        LOG(
            "failed: coded buffer lookup failed id=%u buffer=%p type=%d",
            nvCtx->encode->encodeCodedBuffer,
            (void *) codedBuffer,
            codedBuffer == NULL ? -1 : (int) codedBuffer->bufferType
        );
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    clearCodedBuffer(codedBuffer);
    LOG("coded buffer cleared id=%u allocated=%zu", nvCtx->encode->encodeCodedBuffer, codedBuffer->codedDataAllocated);

    CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuCtxPushCurrent(drv->cudaContext), VA_STATUS_ERROR_OPERATION_FAILED);
    if (!drv->backend->realiseSurface(drv, surface)) {
        LOG("realiseSurface failed for surface=%p", (void *) surface);
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    BackingImage *backingImage = surface->backingImage;
    if (backingImage != NULL) {
        LOG(
            "surface realized: size=%ux%u format=%d backing=%p backingSize=%ux%u backingFmt=%d importedGpuCopy=%d "
            "stride={%d,%d,%d} offset={%d,%d,%d} size={%u,%u,%u} mod={0x%llx,0x%llx,0x%llx}",
            surface->width,
            surface->height,
            surface->format,
            (void *) backingImage,
            backingImage->width,
            backingImage->height,
            backingImage->format,
            backingImage->importedGpuCopy ? 1 : 0,
            backingImage->strides[0],
            backingImage->strides[1],
            backingImage->strides[2],
            backingImage->offsets[0],
            backingImage->offsets[1],
            backingImage->offsets[2],
            backingImage->size[0],
            backingImage->size[1],
            backingImage->size[2],
            (unsigned long long) backingImage->mods[0],
            (unsigned long long) backingImage->mods[1],
            (unsigned long long) backingImage->mods[2]
        );
    } else {
        LOG(
            "surface realized: size=%ux%u format=%d backing=%p",
            surface->width,
            surface->height,
            surface->format,
            (void *) surface->backingImage
        );
    }
    if (!nvCtx->encode->encodeSessionInitialized &&
        (nvCtx->width != surface->width || nvCtx->height != surface->height)) {
        LOG(
            "adjusting encode coded size from %ux%u to first surface size %ux%u",
            nvCtx->width,
            nvCtx->height,
            surface->width,
            surface->height
        );
        nvCtx->width = surface->width;
        nvCtx->height = surface->height;
    }

    if (!nvCtx->encode->encodeSessionInitialized && nvCtx->encode->encodeCropWidth != 0) {
        if (nvCtx->encode->encodeCropWidth > surface->width || nvCtx->encode->encodeCropHeight > surface->height) {
            CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        nvCtx->width = nvCtx->encode->encodeCropWidth;
        nvCtx->height = nvCtx->encode->encodeCropHeight;
    }

    if (!initEncodeSession(nvCtx)) {
        LOG("initEncodeSession failed");
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    // Direct registrations describe the full surface, including its chroma
    // offset. Crop through staging until those paths support a visible window.
    if (surface->width != nvCtx->width || surface->height != nvCtx->height) {
        allowDirectCudaPtrRetry = false;
        allowDirectCudaArrayRetry = false;
    }
prepare_input:
    memset(&mapInput, 0, sizeof(mapInput));
    mapInput.version = nvencStructVersionForApi(NV_ENC_MAP_INPUT_RESOURCE_VER, negotiatedApiVersion);
    inputPitchForFrame = (uint32_t) nvCtx->encode->encodeInputPitch;

    if (!usingDirectEncodeInput && allowDirectCudaPtrRetry &&
        tryRegisterDirectEncodeInputCudaPtrNv12(
            nvCtx,
            surface,
            &directRegisteredInput,
            &inputPitchForFrame)) {
        mapInput.registeredResource = directRegisteredInput;
        if (checkNvencStatus(
                nvCtx->encode->encodeApi.nvEncMapInputResource(nvCtx->encode->encoder, &mapInput),
                "nvEncMapInputResource(direct CUDAPTR NV12)")) {
            noteNvencMappedCreate(mapInput.mappedResource);
            LOG(
                "mapped direct input resource mappedResource=%p mappedBufferFmt=0x%x",
                mapInput.mappedResource,
                mapInput.mappedBufferFmt
            );
            if (mapInput.mappedBufferFmt == NV_ENC_BUFFER_FORMAT_NV12) {
                usingDirectEncodeInput = true;
                LOG(
                    "encode input prepared path=direct-cudaptr pitch=%u buffer=%p",
                    inputPitchForFrame,
                    (void *) (nvEnableExperimentalDirectEncodeCudaPtrTightRepackNv12()
                        ? surface->backingImage->directEncodeTightCudaBuffer
                        : surface->backingImage->directEncodeWholeFrameCudaImage.mappedBuffer)
                );
            } else {
                LOG(
                    "direct encode cudaptr reject reason=mapped_format_mismatch mappedFmt=0x%x expected=0x%x",
                    mapInput.mappedBufferFmt,
                    NV_ENC_BUFFER_FORMAT_NV12
                );
                noteNvencMappedDestroy(mapInput.mappedResource);
                checkNvencStatus(
                    nvCtx->encode->encodeApi.nvEncUnmapInputResource(nvCtx->encode->encoder, mapInput.mappedResource),
                    "nvEncUnmapInputResource(direct CUDAPTR NV12)"
                );
                mapInput.mappedResource = NULL;
                cleanupDirectEncodeRegisteredInput(nvCtx, &directRegisteredInput);
            }
        } else {
            LOG("direct encode cudaptr reject reason=map_failed");
            cleanupDirectEncodeRegisteredInput(nvCtx, &directRegisteredInput);
        }
        allowDirectCudaPtrRetry = false;
    }

    if (!usingDirectEncodeInput && allowDirectCudaArrayRetry &&
        tryRegisterDirectEncodeInputCudaArrayNv12(
            nvCtx,
            surface,
            &directRegisteredInput,
            &inputPitchForFrame)) {
        mapInput.registeredResource = directRegisteredInput;
        if (checkNvencStatus(
                nvCtx->encode->encodeApi.nvEncMapInputResource(nvCtx->encode->encoder, &mapInput),
                "nvEncMapInputResource(direct CUDAARRAY NV12)")) {
            noteNvencMappedCreate(mapInput.mappedResource);
            LOG(
                "mapped direct input resource mappedResource=%p mappedBufferFmt=0x%x",
                mapInput.mappedResource,
                mapInput.mappedBufferFmt
            );
            if (mapInput.mappedBufferFmt == NV_ENC_BUFFER_FORMAT_NV12) {
                usingDirectEncodeInput = true;
                LOG(
                    "encode input prepared path=direct-cudaarray pitch=%u array0=%p array1=%p",
                    inputPitchForFrame,
                    (void *) surface->backingImage->arrays[0],
                    (void *) surface->backingImage->arrays[1]
                );
            } else {
                LOG(
                    "direct encode cudaarray reject reason=mapped_format_mismatch mappedFmt=0x%x expected=0x%x",
                    mapInput.mappedBufferFmt,
                    NV_ENC_BUFFER_FORMAT_NV12
                );
                noteNvencMappedDestroy(mapInput.mappedResource);
                checkNvencStatus(
                    nvCtx->encode->encodeApi.nvEncUnmapInputResource(nvCtx->encode->encoder, mapInput.mappedResource),
                    "nvEncUnmapInputResource(direct CUDAARRAY NV12)"
                );
                mapInput.mappedResource = NULL;
                cleanupDirectEncodeRegisteredInput(nvCtx, &directRegisteredInput);
            }
        } else {
            LOG("direct encode cudaarray reject reason=map_failed");
            cleanupDirectEncodeRegisteredInput(nvCtx, &directRegisteredInput);
        }
        allowDirectCudaArrayRetry = false;
    }

    if (!usingDirectEncodeInput) {
        if (!ensureEncodeInputRegisteredCurrentContext(nvCtx)) {
            LOG("failed to lazily prepare staging input buffer");
            CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        if (!copySurfaceToEncodeInputBuffer(nvCtx, surface)) {
            LOG("copySurfaceToEncodeInputBuffer failed");
            CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
        LOG("surface copy finished, entering NVENC map/encode");

        mapInput.registeredResource = nvCtx->encode->encodeRegisteredInput;
        if (!checkNvencStatus(
                nvCtx->encode->encodeApi.nvEncMapInputResource(nvCtx->encode->encoder, &mapInput),
                "nvEncMapInputResource")) {
            LOG("nvEncMapInputResource failed");
            return VA_STATUS_ERROR_ENCODING_ERROR;
        }
        noteNvencMappedCreate(mapInput.mappedResource);
        LOG("mapped input resource mappedResource=%p", mapInput.mappedResource);
        LOG(
            "encode input prepared path=copy-to-staging pitch=%u entering NVENC map/encode",
            inputPitchForFrame
        );
    } else {
        CHECK_CUDA_RESULT_RETURN(nvCudaFunctions()->cuCtxPopCurrent(NULL), VA_STATUS_ERROR_OPERATION_FAILED);
    }

    NV_ENC_PIC_PARAMS picParams = {0};
    picParams.version = nvencStructVersionForApi(NV_ENC_PIC_PARAMS_VER, negotiatedApiVersion);
    picParams.inputWidth = nvCtx->width;
    picParams.inputHeight = nvCtx->height;
    picParams.inputPitch = inputPitchForFrame;
    picParams.inputBuffer = mapInput.mappedResource;
    picParams.outputBitstream = nvCtx->encode->encodeBitstream;
    picParams.inputTimeStamp = encodeInputTimestamp;
    picParams.bufferFmt = usingDirectEncodeInput
        ? mapInput.mappedBufferFmt
        : (nvCtx->encode->encodeInputFormat != NV_ENC_BUFFER_FORMAT_UNDEFINED
            ? nvCtx->encode->encodeInputFormat
            : NV_ENC_BUFFER_FORMAT_NV12);
    picParams.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    const bool usePackedHeaders =
        (isH264EncodeProfile(nvCtx->profile) || isHEVCEncodeProfile(nvCtx->profile)) &&
        nvCtx->encode->encodePackedHeaders.size > 0;
    const bool useClientCodecHeaders =
        usePackedHeaders &&
        nvCtx->encode->encodePackedHeaderHasSequence &&
        nvCtx->encode->encodePackedHeaderHasPicture;
    if (nvCtx->encode->encodeForceIDR) {
        if (isAV1EncodeProfile(nvCtx->profile)) {
            picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEINTRA | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        } else if (isHEVCEncodeProfile(nvCtx->profile)) {
            picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR;
            if (!useClientCodecHeaders) {
                picParams.encodePicFlags |= NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
            }
        } else {
            picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR;
            if (!useClientCodecHeaders) {
                picParams.encodePicFlags |= NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
            }
        }
    }
    LOG(
        "submitting encode picture: width=%u height=%u session=%ux%u pitch=%u flags=0x%x timestamp=%llu path=%s bufferFmt=0x%x packedHeaders=%llu clientHeaderPolicy=%s",
        picParams.inputWidth,
        picParams.inputHeight,
        nvCtx->width,
        nvCtx->height,
        picParams.inputPitch,
        picParams.encodePicFlags,
        (unsigned long long) picParams.inputTimeStamp,
        usingDirectEncodeInput ? "direct" : "staging",
        picParams.bufferFmt,
        (unsigned long long) nvCtx->encode->encodePackedHeaders.size,
        nvClientPackedHeadersPolicy()
    );

    VAStatus status = VA_STATUS_SUCCESS;
    if (!checkNvencStatus(nvCtx->encode->encodeApi.nvEncEncodePicture(nvCtx->encode->encoder, &picParams), "nvEncEncodePicture")) {
        LOG("nvEncEncodePicture failed");
        if (usingDirectEncodeInput) {
            LOG("direct encode cudaarray path failed during encode; retrying with staging copy");
            if (mapInput.mappedResource != NULL) {
                noteNvencMappedDestroy(mapInput.mappedResource);
                checkNvencStatus(
                    nvCtx->encode->encodeApi.nvEncUnmapInputResource(nvCtx->encode->encoder, mapInput.mappedResource),
                    "nvEncUnmapInputResource(direct CUDAARRAY NV12)"
                );
                mapInput.mappedResource = NULL;
            }
            cleanupDirectEncodeRegisteredInput(nvCtx, &directRegisteredInput);
            usingDirectEncodeInput = false;
            goto prepare_input;
        }
        status = VA_STATUS_ERROR_ENCODING_ERROR;
        goto out_unmap;
    }
    LOG("nvEncEncodePicture succeeded");
    nvCtx->encode->encodeFrameIdx++;

    NV_ENC_LOCK_BITSTREAM lockBitstream = {0};
    lockBitstream.version = nvencStructVersionForApi(NV_ENC_LOCK_BITSTREAM_VER, negotiatedApiVersion);
    lockBitstream.outputBitstream = nvCtx->encode->encodeBitstream;
    lockBitstream.doNotWait = 0;

    if (!checkNvencStatus(nvCtx->encode->encodeApi.nvEncLockBitstream(nvCtx->encode->encoder, &lockBitstream), "nvEncLockBitstream")) {
        LOG("nvEncLockBitstream failed");
        status = VA_STATUS_ERROR_ENCODING_ERROR;
        goto out_unmap;
    }
    LOG(
        "bitstream locked: size=%u bufferPtr=%p frameIdx=%u picType=%u",
        lockBitstream.bitstreamSizeInBytes,
        lockBitstream.bitstreamBufferPtr,
        lockBitstream.frameIdx,
        lockBitstream.pictureType
    );
    if (lockBitstream.bitstreamSizeInBytes == 0) {
        LOG(
            "zero-sized bitstream output detected context_id=%d timestamp=%llu frameIdx=%u picType=%u",
            (int) nvCtx->contextId,
            (unsigned long long) picParams.inputTimeStamp,
            lockBitstream.frameIdx,
            lockBitstream.pictureType
        );
    }

    const size_t packedHeaderBytes =
        usePackedHeaders ? nvCtx->encode->encodePackedHeaders.size : 0;
    const size_t totalBitstreamBytes =
        packedHeaderBytes + lockBitstream.bitstreamSizeInBytes;

    if (!ensureCodedDataBuffer(codedBuffer, totalBitstreamBytes)) {
        checkNvencStatus(nvCtx->encode->encodeApi.nvEncUnlockBitstream(nvCtx->encode->encoder, nvCtx->encode->encodeBitstream), "nvEncUnlockBitstream");
        LOG("ensureCodedDataBuffer failed for %zu bytes", totalBitstreamBytes);
        status = VA_STATUS_ERROR_ALLOCATION_FAILED;
        goto out_unmap;
    }

    if (packedHeaderBytes > 0) {
        memcpy(codedBuffer->codedData, nvCtx->encode->encodePackedHeaders.buf, packedHeaderBytes);
    }
    if (lockBitstream.bitstreamSizeInBytes > 0) {
        memcpy(PTROFF(codedBuffer->codedData, packedHeaderBytes),
               lockBitstream.bitstreamBufferPtr,
               lockBitstream.bitstreamSizeInBytes);
    }
    codedBuffer->codedSegment.size = totalBitstreamBytes;
    codedBuffer->codedSegment.bit_offset = 0;
    codedBuffer->codedSegment.status = 0;
    codedBuffer->codedSegment.reserved = 0;
    codedBuffer->codedSegment.buf = codedBuffer->codedData;
    codedBuffer->codedSegment.next = NULL;
    LOG(
        "coded segment prepared: size=%u status=0x%x buffer=%p packedHeaders=%zu",
        codedBuffer->codedSegment.size,
        codedBuffer->codedSegment.status,
        codedBuffer->codedSegment.buf,
        packedHeaderBytes
    );

    checkNvencStatus(nvCtx->encode->encodeApi.nvEncUnlockBitstream(nvCtx->encode->encoder, nvCtx->encode->encodeBitstream), "nvEncUnlockBitstream");
    LOG("bitstream unlocked");

out_unmap:
    if (mapInput.mappedResource != NULL) {
        noteNvencMappedDestroy(mapInput.mappedResource);
    }
    checkNvencStatus(nvCtx->encode->encodeApi.nvEncUnmapInputResource(nvCtx->encode->encoder, mapInput.mappedResource), "nvEncUnmapInputResource");
    cleanupDirectEncodeRegisteredInput(nvCtx, &directRegisteredInput);
    LOG("input resource unmapped status=%d", status);
    return status;
}

VAStatus nvEncodeGetConfigAttributes(NVDriver *drv, VAProfile profile, VAConfigAttrib *attrib_list, int num_attribs) {
    if (!isEncodeProfileSupportedByDriver(drv, profile)) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    for (int i = 0; i < num_attribs; i++) {
        switch (attrib_list[i].type) {
        case VAConfigAttribRTFormat:
            attrib_list[i].value = encodeProfileToRtFormatMask(drv, profile);
            break;
        case VAConfigAttribRateControl:
            attrib_list[i].value = VA_RC_CBR | VA_RC_VBR | VA_RC_CQP;
            break;
        case VAConfigAttribEncMaxRefFrames:
            // At least one L0 reference frame is required by many VAAPI clients (ffmpeg).
            attrib_list[i].value = 1;
            break;
        case VAConfigAttribPredictionDirection:
            attrib_list[i].value = VA_PREDICTION_DIRECTION_PREVIOUS;
            break;
        case VAConfigAttribEncMaxSlices:
            attrib_list[i].value = 1;
            break;
        case VAConfigAttribEncPackedHeaders:
            attrib_list[i].value = encodeProfileToPackedHeaderMask(profile);
            break;
        case VAConfigAttribEncHEVCFeatures:
            attrib_list[i].value = isHEVCEncodeProfile(profile)
                ? encodeHevcFeaturesAttribValue()
                : VA_ATTRIB_NOT_SUPPORTED;
            break;
        case VAConfigAttribEncHEVCBlockSizes:
            attrib_list[i].value = isHEVCEncodeProfile(profile)
                ? encodeHevcBlockSizesAttribValue()
                : VA_ATTRIB_NOT_SUPPORTED;
            break;
        case VAConfigAttribMaxPictureWidth:
            attrib_list[i].value = 8192;
            break;
        case VAConfigAttribMaxPictureHeight:
            attrib_list[i].value = 8192;
            break;
        default:
            attrib_list[i].value = VA_ATTRIB_NOT_SUPPORTED;
            break;
        }
    }

    return VA_STATUS_SUCCESS;
}

VAStatus nvEncodeCreateConfig(NVDriver *drv, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs, VAConfigID *config_id) {
    if (!drv->enableNvenc) {
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }

    if (!drv->supportsEncodeH264 && !drv->supportsEncodeHEVC && !drv->supportsEncodeAV1) {
        LOG("Encode entrypoint requested but NVENC is not available");
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }
    if (!isEncodeProfile(profile) || !isEncodeProfileSupportedByDriver(drv, profile)) {
        LOG("Unsupported encode profile: %d", profile);
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }

    Object obj = allocateObject(drv, OBJECT_TYPE_CONFIG, sizeof(NVConfig));
    NVConfig *cfg = (NVConfig*) obj->obj;
    cfg->profile = profile;
    cfg->entrypoint = entrypoint;
    cfg->cudaCodec = isH264EncodeProfile(profile) ? cudaVideoCodec_H264 :
                     (isHEVCEncodeProfile(profile) ? cudaVideoCodec_HEVC : cudaVideoCodec_AV1);
    cfg->chromaFormat = cudaVideoChromaFormat_420;
    cfg->surfaceFormat = cudaVideoSurfaceFormat_NV12;
    cfg->bitDepth = 8;
    cfg->rateControl = VA_RC_CBR;
    cfg->packedHeaders = VA_ENC_PACKED_HEADER_NONE;
    const uint32_t supportedRtFormatMask = encodeProfileToRtFormatMask(drv, profile);
    uint32_t requestedRtMask = supportedRtFormatMask;
    uint32_t selectedRtFormat = pickEncodeRtFormatFromMask(
        profile,
        supportedRtFormatMask
    );
    if (selectedRtFormat == 0 ||
        !configureEncodeConfigForRtFormat(cfg, profile, selectedRtFormat)) {
        deleteObject(drv, obj->id);
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }

    for (int i = 0; i < num_attribs; i++) {
        if (attrib_list[i].type == VAConfigAttribRateControl) {
            uint32_t requestedRC = attrib_list[i].value;
            if ((requestedRC & (VA_RC_CBR | VA_RC_VBR | VA_RC_CQP)) == 0) {
                deleteObject(drv, obj->id);
                return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
            }
            cfg->rateControl = requestedRC;
        } else if (attrib_list[i].type == VAConfigAttribEncPackedHeaders) {
            const uint32_t requested = attrib_list[i].value;
            if (requested & ~encodeProfileToPackedHeaderMask(profile)) {
                deleteObject(drv, obj->id);
                return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
            }
            cfg->packedHeaders = requested;
        } else if (attrib_list[i].type == VAConfigAttribRTFormat) {
            requestedRtMask = attrib_list[i].value & supportedRtFormatMask;
            selectedRtFormat = pickEncodeRtFormatFromMask(profile, requestedRtMask);
            if (selectedRtFormat == 0 ||
                !configureEncodeConfigForRtFormat(cfg, profile, selectedRtFormat)) {
                deleteObject(drv, obj->id);
                return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
            }
        }
    }

    LOG(
        "created encode config id=%d profile=%d supportedRtMask=0x%x requestedRtMask=0x%x selectedRt=0x%x surfaceFormat=%d chroma=%d bitDepth=%d rc=0x%x",
        obj->id,
        profile,
        supportedRtFormatMask,
        requestedRtMask,
        selectedRtFormat,
        cfg->surfaceFormat,
        cfg->chromaFormat,
        cfg->bitDepth,
        cfg->rateControl
    );

    *config_id = obj->id;
    return VA_STATUS_SUCCESS;
}

VAStatus nvEncodeCreateContext(NVDriver *drv, NVConfig *cfg, int picture_width, int picture_height, VASurfaceID *render_targets, int num_render_targets, VAContextID *context) {
    if (!drv->enableNvenc) {
        return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    }

    if (num_render_targets > 0) {
        NVSurface *surface = (NVSurface *) getObjectPtr(drv, OBJECT_TYPE_SURFACE, render_targets[0]);
        if (!surface) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        picture_width = surface->width;
        picture_height = surface->height;
    }

    Object contextObj = allocateObject(drv, OBJECT_TYPE_CONTEXT, sizeof(NVContext));
    NVContext *nvCtx = (NVContext*) contextObj->obj;
    nvCtx->encode = calloc(1, sizeof(*nvCtx->encode));
    if (nvCtx->encode == NULL) {
        deleteObject(drv, contextObj->id);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    nvCtx->drv = drv;
    nvCtx->contextId = contextObj->id;
    nvCtx->profile = cfg->profile;
    nvCtx->entrypoint = cfg->entrypoint;
    nvCtx->width = picture_width;
    nvCtx->height = picture_height;
    nvCtx->encode->encodeFrameRateNum = 30;
    nvCtx->encode->encodeFrameRateDen = 1;
    nvCtx->encode->encodeBitrate = 0;
    nvCtx->encode->encodeRateControl = cfg->rateControl ? cfg->rateControl : VA_RC_CBR;
    nvCtx->encode->encodePackedHeaderMask = cfg->packedHeaders;
    nvCtx->encode->encodeTargetPercentage = 100;
    nvCtx->encode->encodeInitialQp = 0;
    nvCtx->encode->encodeMinQp = 0;
    nvCtx->encode->encodeMaxQp = 0;
    nvCtx->encode->encodePicInitQp = 0;
    nvCtx->encode->encodeInitialQpFromMisc = false;
    nvCtx->encode->encodeCodedBuffer = VA_INVALID_ID;
    nvCtx->encode->encodeForceIDR = false;
    nvCtx->encode->encodeSessionInitialized = false;
    nvCtx->encode->encodeInputFormat = surfaceFormatToEncodeInputBufferFormat(
        cfg->surfaceFormat,
        cfg->chromaFormat,
        cfg->bitDepth
    );
    nvCtx->resolveThreadStarted = false;

    LOG(
        "created encode context id=%d ptr=%p profile=%d entrypoint=%d size=%ux%u rc=0x%x renderTargets=%d",
        contextObj->id,
        nvCtx,
        nvCtx->profile,
        nvCtx->entrypoint,
        nvCtx->width,
        nvCtx->height,
        nvCtx->encode->encodeRateControl,
        num_render_targets
    );

    *context = contextObj->id;
    return VA_STATUS_SUCCESS;
}

VAStatus nvEncodeBeginPicture(NVContext *nvCtx, NVSurface *surface, VASurfaceID render_target) {
    VAContextID context = nvCtx->contextId;

    nvCtx->renderTarget = surface;
    nvCtx->encode->encodeCodedBuffer = VA_INVALID_ID;
    nvCtx->encode->encodeForceIDR = false;
    nvCtx->encode->encodePackedHeaders.size = 0;
    nvCtx->encode->encodePackedHeaderType = 0;
    nvCtx->encode->encodePackedHeaderBitLength = 0;
    nvCtx->encode->encodePackedHeaderHasEmulationBytes = false;
    nvCtx->encode->encodePackedHeaderHasSequence = false;
    nvCtx->encode->encodePackedHeaderHasPicture = false;
    LOG(
        "encode context=%u surface=%u size=%ux%u format=%d backing=%p",
        context,
        render_target,
        surface->width,
        surface->height,
        surface->format,
        (void *) surface->backingImage
    );

    return VA_STATUS_SUCCESS;
}

VAStatus nvEncodeRenderPicture(NVContext *nvCtx, VABufferID *buffers, int num_buffers) {
    NVDriver *drv = nvCtx->drv;
    VAContextID context = nvCtx->contextId;

    LOG("encode context=%u bufferCount=%d", context, num_buffers);
    for (int i = 0; i < num_buffers; i++) {
        NVBuffer *buf = (NVBuffer*) getObjectPtr(drv, OBJECT_TYPE_BUFFER, buffers[i]);
        if (buf == NULL || buf->ptr == NULL) {
            LOG("buffer[%d] id=%u is invalid (buf=%p ptr=%p)", i, buffers[i], (void *) buf, buf == NULL ? NULL : buf->ptr);
            continue;
        }

        LOG(
            "buffer[%d] id=%u type=%d size=%zu elements=%u",
            i,
            buffers[i],
            buf->bufferType,
            buf->size,
            buf->elements
        );

        if (buf->bufferType == VAEncSequenceParameterBufferType) {
            nvCtx->encode->encodeConfigDirty = true;
            if (isH264EncodeProfile(nvCtx->profile) &&
                buf->size >= sizeof(VAEncSequenceParameterBufferH264)) {
                VAEncSequenceParameterBufferH264 *seq = (VAEncSequenceParameterBufferH264 *) buf->ptr;
                VAStatus cropStatus = applyH264EncodeCropping(nvCtx, seq);
                if (cropStatus != VA_STATUS_SUCCESS) {
                    return cropStatus;
                }
                nvCtx->encode->encodeIntraPeriod = seq->intra_period;
                nvCtx->encode->encodeIntraIDRPeriod = seq->intra_idr_period;
                nvCtx->encode->encodeIPPeriod = seq->ip_period;
                if (seq->bits_per_second > 0) {
                    nvCtx->encode->encodeBitrate = seq->bits_per_second;
                }
                if (seq->vui_fields.bits.timing_info_present_flag && seq->time_scale > 0) {
                    uint32_t den = seq->num_units_in_tick > 0 ? seq->num_units_in_tick * 2 : 1;
                    nvCtx->encode->encodeFrameRateNum = seq->time_scale;
                    nvCtx->encode->encodeFrameRateDen = den;
                }
            } else if (isHEVCEncodeProfile(nvCtx->profile) &&
                       buf->size >= sizeof(VAEncSequenceParameterBufferHEVC)) {
                VAEncSequenceParameterBufferHEVC *seq = (VAEncSequenceParameterBufferHEVC *) buf->ptr;
                nvCtx->encode->encodeIntraPeriod = seq->intra_period;
                nvCtx->encode->encodeIntraIDRPeriod = seq->intra_idr_period;
                nvCtx->encode->encodeIPPeriod = seq->ip_period;
                if (seq->bits_per_second > 0) {
                    nvCtx->encode->encodeBitrate = seq->bits_per_second;
                }
                if (seq->vui_parameters_present_flag &&
                    seq->vui_fields.bits.vui_timing_info_present_flag &&
                    seq->vui_time_scale > 0) {
                    uint32_t den = seq->vui_num_units_in_tick > 0 ? seq->vui_num_units_in_tick : 1;
                    nvCtx->encode->encodeFrameRateNum = seq->vui_time_scale;
                    nvCtx->encode->encodeFrameRateDen = den;
                }
            } else if (isAV1EncodeProfile(nvCtx->profile) &&
                       buf->size >= sizeof(VAEncSequenceParameterBufferAV1)) {
                VAEncSequenceParameterBufferAV1 *seq = (VAEncSequenceParameterBufferAV1 *) buf->ptr;
                nvCtx->encode->encodeIntraPeriod = seq->intra_period;
                nvCtx->encode->encodeIntraIDRPeriod = seq->intra_period;
                nvCtx->encode->encodeIPPeriod = seq->ip_period;
                if (seq->bits_per_second > 0) {
                    nvCtx->encode->encodeBitrate = seq->bits_per_second;
                }
            } else {
                LOG("sequence params ignored for profile=%d (size=%zu)", nvCtx->profile, buf->size);
            }
            LOG(
                "updated sequence params: profile=%d intra=%u intraIDR=%u ip=%u bitrate=%u fps=%u/%u",
                nvCtx->profile,
                nvCtx->encode->encodeIntraPeriod,
                nvCtx->encode->encodeIntraIDRPeriod,
                nvCtx->encode->encodeIPPeriod,
                nvCtx->encode->encodeBitrate,
                nvCtx->encode->encodeFrameRateNum,
                nvCtx->encode->encodeFrameRateDen
            );
        } else if (buf->bufferType == VAEncPictureParameterBufferType) {
            if (isH264EncodeProfile(nvCtx->profile) &&
                buf->size >= sizeof(VAEncPictureParameterBufferH264)) {
                VAEncPictureParameterBufferH264 *pic = (VAEncPictureParameterBufferH264 *) buf->ptr;
                nvCtx->encode->encodeCodedBuffer = pic->coded_buf;
                nvCtx->encode->encodeForceIDR = pic->pic_fields.bits.idr_pic_flag != 0;
                if (nvCtx->encode->encodeRateControl & VA_RC_CQP) {
                    nvCtx->encode->encodePicInitQp = pic->pic_init_qp;
                    maybeSetEncodeInitialQpFromHint(
                        nvCtx,
                        (int32_t) pic->pic_init_qp,
                        "h264 pic_init_qp"
                    );
                }
                LOG(
                    "updated picture params: profile=%d codedBuffer=%u forceIDR=%d frameNum=%u picInitQp=%u",
                    nvCtx->profile,
                    nvCtx->encode->encodeCodedBuffer,
                    nvCtx->encode->encodeForceIDR,
                    pic->frame_num,
                    pic->pic_init_qp
                );
            } else if (isHEVCEncodeProfile(nvCtx->profile) &&
                       buf->size >= sizeof(VAEncPictureParameterBufferHEVC)) {
                VAEncPictureParameterBufferHEVC *pic = (VAEncPictureParameterBufferHEVC *) buf->ptr;
                nvCtx->encode->encodeCodedBuffer = pic->coded_buf;
                nvCtx->encode->encodeForceIDR = pic->pic_fields.bits.idr_pic_flag != 0;
                if (nvCtx->encode->encodeRateControl & VA_RC_CQP) {
                    nvCtx->encode->encodePicInitQp = pic->pic_init_qp;
                    maybeSetEncodeInitialQpFromHint(
                        nvCtx,
                        (int32_t) pic->pic_init_qp,
                        "hevc pic_init_qp"
                    );
                }
                LOG(
                    "updated picture params: profile=%d codedBuffer=%u forceIDR=%d codingType=%u picInitQp=%u",
                    nvCtx->profile,
                    nvCtx->encode->encodeCodedBuffer,
                    nvCtx->encode->encodeForceIDR,
                    pic->pic_fields.bits.coding_type,
                    pic->pic_init_qp
                );
            } else if (isAV1EncodeProfile(nvCtx->profile) &&
                       buf->size >= sizeof(VAEncPictureParameterBufferAV1)) {
                VAEncPictureParameterBufferAV1 *pic = (VAEncPictureParameterBufferAV1 *) buf->ptr;
                nvCtx->encode->encodeCodedBuffer = pic->coded_buf;
                nvCtx->encode->encodeForceIDR = pic->picture_flags.bits.frame_type == 0;
                if (nvCtx->encode->encodeRateControl & VA_RC_CQP) {
                    maybeSetEncodeInitialQpFromHint(
                        nvCtx,
                        (int32_t) pic->base_qindex,
                        "av1 base_qindex"
                    );
                }
                LOG(
                    "updated picture params: profile=%d codedBuffer=%u forceIDR=%d frameType=%u baseQindex=%u",
                    nvCtx->profile,
                    nvCtx->encode->encodeCodedBuffer,
                    nvCtx->encode->encodeForceIDR,
                    pic->picture_flags.bits.frame_type,
                    pic->base_qindex
                );
            } else {
                LOG("picture params ignored for profile=%d (size=%zu)", nvCtx->profile, buf->size);
            }
        } else if (buf->bufferType == VAEncSliceParameterBufferType) {
            if ((nvCtx->encode->encodeRateControl & VA_RC_CQP) &&
                isH264EncodeProfile(nvCtx->profile) &&
                buf->size >= sizeof(VAEncSliceParameterBufferH264)) {
                VAEncSliceParameterBufferH264 *slice = (VAEncSliceParameterBufferH264 *) buf->ptr;
                const int32_t baseQp =
                    nvCtx->encode->encodePicInitQp > 0 ? (int32_t) nvCtx->encode->encodePicInitQp
                                               : (int32_t) nvCtx->encode->encodeInitialQp;
                maybeSetEncodeInitialQpFromHint(
                    nvCtx,
                    baseQp + (int32_t) slice->slice_qp_delta,
                    "h264 slice_qp_delta"
                );
                if (!nvCtx->encode->encodeSessionInitialized) {
                    LOG(
                        "updated h264 slice params: firstMacroblock=%u numMacroblocks=%u sliceQpDelta=%d",
                        slice->macroblock_address,
                        slice->num_macroblocks,
                        slice->slice_qp_delta
                    );
                }
            } else if ((nvCtx->encode->encodeRateControl & VA_RC_CQP) &&
                       isHEVCEncodeProfile(nvCtx->profile) &&
                       buf->size >= sizeof(VAEncSliceParameterBufferHEVC)) {
                VAEncSliceParameterBufferHEVC *slice = (VAEncSliceParameterBufferHEVC *) buf->ptr;
                const int32_t baseQp =
                    nvCtx->encode->encodePicInitQp > 0 ? (int32_t) nvCtx->encode->encodePicInitQp
                                               : (int32_t) nvCtx->encode->encodeInitialQp;
                maybeSetEncodeInitialQpFromHint(
                    nvCtx,
                    baseQp + (int32_t) slice->slice_qp_delta,
                    "hevc slice_qp_delta"
                );
                if (!nvCtx->encode->encodeSessionInitialized) {
                    LOG(
                        "updated hevc slice params: sliceSegmentAddress=%u numCtus=%u sliceQpDelta=%d",
                        slice->slice_segment_address,
                        slice->num_ctu_in_slice,
                        slice->slice_qp_delta
                    );
                }
            }
        } else if (buf->bufferType == VAEncPackedHeaderParameterBufferType &&
                   buf->size >= sizeof(VAEncPackedHeaderParameterBuffer)) {
            VAEncPackedHeaderParameterBuffer *packed =
                (VAEncPackedHeaderParameterBuffer *) buf->ptr;
            uint32_t mask = 0;
            switch (packed->type) {
            case VAEncPackedHeaderSequence: mask = VA_ENC_PACKED_HEADER_SEQUENCE; break;
            case VAEncPackedHeaderPicture: mask = VA_ENC_PACKED_HEADER_PICTURE; break;
            case VAEncPackedHeaderRawData: mask = VA_ENC_PACKED_HEADER_RAW_DATA; break;
            default: break;
            }
            if (mask == 0 || (nvCtx->encode->encodePackedHeaderMask & mask) == 0) {
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            }
            if (!nvDisableClientPackedHeaders() &&
                (isH264EncodeProfile(nvCtx->profile) ||
                 isHEVCEncodeProfile(nvCtx->profile))) {
                nvCtx->encode->encodePackedHeaderType = packed->type;
                nvCtx->encode->encodePackedHeaderBitLength = packed->bit_length;
                nvCtx->encode->encodePackedHeaderHasEmulationBytes =
                    packed->has_emulation_bytes != 0;
            }
            LOG(
                "packed header param: type=%u bits=%u has_emulation=%u policy=%s",
                packed->type,
                packed->bit_length,
                packed->has_emulation_bytes,
                nvClientPackedHeadersPolicy()
            );
        } else if (buf->bufferType == VAEncPackedHeaderDataBufferType) {
            size_t appendedBytes = 0;
            const bool supportsPackedHeader =
                !nvDisableClientPackedHeaders() &&
                (isH264EncodeProfile(nvCtx->profile) ||
                 isHEVCEncodeProfile(nvCtx->profile));
            const bool isDeprecatedMiscHeader =
                (nvCtx->encode->encodePackedHeaderType & VA_ENC_PACKED_HEADER_MISC_MASK_VALUE) ==
                VA_ENC_PACKED_HEADER_MISC_MASK_VALUE;
            const bool shouldAppendPackedHeader =
                supportsPackedHeader &&
                (nvCtx->encode->encodePackedHeaderType == VAEncPackedHeaderSequence ||
                 nvCtx->encode->encodePackedHeaderType == VAEncPackedHeaderPicture ||
                 nvCtx->encode->encodePackedHeaderType == VAEncPackedHeaderRawData ||
                 isDeprecatedMiscHeader);
            if (shouldAppendPackedHeader) {
                size_t packedBytes = buf->size;
                if (nvCtx->encode->encodePackedHeaderBitLength != 0) {
                    const size_t announcedBytes =
                        (nvCtx->encode->encodePackedHeaderBitLength + 7u) / 8u;
                    if (announcedBytes < packedBytes) {
                        packedBytes = announcedBytes;
                    }
                }
                if (packedBytes > 0) {
                    const uint64_t beforeSize = nvCtx->encode->encodePackedHeaders.size;
                    notePackedHeaderContents(
                        nvCtx,
                        nvCtx->encode->encodePackedHeaderType,
                        (const uint8_t *) buf->ptr,
                        packedBytes
                    );
                    if (isHEVCEncodeProfile(nvCtx->profile)) {
                        appendHevcPackedHeaderBuffer(
                            &nvCtx->encode->encodePackedHeaders,
                            (const uint8_t *) buf->ptr,
                            packedBytes,
                            nvCtx->encode->encodePackedHeaderHasEmulationBytes
                        );
                    } else {
                        appendH264PackedHeaderBuffer(
                            &nvCtx->encode->encodePackedHeaders,
                            (const uint8_t *) buf->ptr,
                            packedBytes,
                            nvCtx->encode->encodePackedHeaderHasEmulationBytes
                        );
                    }
                    appendedBytes = nvCtx->encode->encodePackedHeaders.size - beforeSize;
                }
            } else if (nvCtx->encode->encodePackedHeaderType == VAEncPackedHeaderSlice) {
                LOG("packed slice header ignored because NVENC generates slice headers");
            } else if (nvDisableClientPackedHeaders()) {
                LOG(
                    "packed header ignored because client packed headers are disabled policy=%s",
                    nvClientPackedHeadersPolicy()
                );
            }
            LOG(
                "packed header data: bytes=%zu appended=%zu type=%u has_emulation=%u total=%llu hasSequence=%u hasPicture=%u policy=%s",
                buf->size,
                appendedBytes,
                nvCtx->encode->encodePackedHeaderType,
                nvCtx->encode->encodePackedHeaderHasEmulationBytes ? 1 : 0,
                (unsigned long long) nvCtx->encode->encodePackedHeaders.size,
                nvCtx->encode->encodePackedHeaderHasSequence ? 1 : 0,
                nvCtx->encode->encodePackedHeaderHasPicture ? 1 : 0,
                nvClientPackedHeadersPolicy()
            );
            nvCtx->encode->encodePackedHeaderType = 0;
            nvCtx->encode->encodePackedHeaderBitLength = 0;
            nvCtx->encode->encodePackedHeaderHasEmulationBytes = false;
        } else if (buf->bufferType == VAEncMiscParameterBufferType &&
                   buf->size >= sizeof(VAEncMiscParameterBuffer)) {
            VAEncMiscParameterBuffer *misc = (VAEncMiscParameterBuffer *) buf->ptr;
            if (misc->type == VAEncMiscParameterTypeRateControl &&
                buf->size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterRateControl)) {
                VAEncMiscParameterRateControl *rc = (VAEncMiscParameterRateControl *) misc->data;
                nvCtx->encode->encodeConfigDirty = true;
                if (rc->bits_per_second > 0) {
                    nvCtx->encode->encodeBitrate = rc->bits_per_second;
                }
                if (rc->target_percentage > 0) {
                    nvCtx->encode->encodeTargetPercentage =
                        rc->target_percentage > 100 ? 100 : rc->target_percentage;
                } else {
                    nvCtx->encode->encodeTargetPercentage = 100;
                }
                if (rc->initial_qp > 0) {
                    nvCtx->encode->encodeInitialQp = rc->initial_qp;
                    nvCtx->encode->encodeInitialQpFromMisc = true;
                }
                if (rc->min_qp > 0) {
                    nvCtx->encode->encodeMinQp = rc->min_qp;
                }
                if (rc->max_qp > 0) {
                    nvCtx->encode->encodeMaxQp = rc->max_qp;
                }
                LOG(
                    "updated misc rate control: bitsPerSecond=%u targetPercentage=%u initialQp=%u minQp=%u maxQp=%u",
                    rc->bits_per_second,
                    rc->target_percentage,
                    rc->initial_qp,
                    rc->min_qp,
                    rc->max_qp
                );
            } else if (misc->type == VAEncMiscParameterTypeFrameRate &&
                       buf->size >= sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate)) {
                VAEncMiscParameterFrameRate *fr = (VAEncMiscParameterFrameRate *) misc->data;
                nvCtx->encode->encodeConfigDirty = true;
                uint32_t den = (fr->framerate >> 16) & 0xffff;
                uint32_t num = fr->framerate & 0xffff;
                if (den == 0) {
                    den = 1;
                }
                if (num > 0) {
                    nvCtx->encode->encodeFrameRateNum = num;
                    nvCtx->encode->encodeFrameRateDen = den;
                }
                LOG(
                    "updated misc frame rate: frRaw=0x%x fps=%u/%u",
                    fr->framerate,
                    nvCtx->encode->encodeFrameRateNum,
                    nvCtx->encode->encodeFrameRateDen
                );
            } else {
                LOG("misc buffer type=%u not parsed (size=%zu)", misc->type, buf->size);
            }
        } else {
            LOG("buffer type=%d ignored (size=%zu)", buf->bufferType, buf->size);
        }
    }

    LOG(
        "done: codedBuffer=%u forceIDR=%d bitrate=%u target=%u fps=%u/%u initialQp=%u minQp=%u maxQp=%u",
        nvCtx->encode->encodeCodedBuffer,
        nvCtx->encode->encodeForceIDR,
        nvCtx->encode->encodeBitrate,
        nvCtx->encode->encodeTargetPercentage,
        nvCtx->encode->encodeFrameRateNum,
        nvCtx->encode->encodeFrameRateDen,
        nvCtx->encode->encodeInitialQp,
        nvCtx->encode->encodeMinQp,
        nvCtx->encode->encodeMaxQp
    );

    return VA_STATUS_SUCCESS;
}

VAStatus nvEncodeQueryConfigAttributes(NVDriver *drv, NVConfig *cfg, VAConfigAttrib *attrib_list, int *num_attribs) {
    int i = 0;

    attrib_list[i].value = encodeProfileToRtFormatMask(drv, cfg->profile);
    attrib_list[i].type = VAConfigAttribRTFormat;
    i++;
    attrib_list[i].value = cfg->rateControl ? cfg->rateControl : (VA_RC_CBR | VA_RC_VBR | VA_RC_CQP);
    attrib_list[i].type = VAConfigAttribRateControl;
    i++;
    attrib_list[i].value = cfg->packedHeaders;
    attrib_list[i].type = VAConfigAttribEncPackedHeaders;
    i++;
    if (isHEVCEncodeProfile(cfg->profile)) {
        attrib_list[i].value = encodeHevcFeaturesAttribValue();
        attrib_list[i].type = VAConfigAttribEncHEVCFeatures;
        i++;
        attrib_list[i].value = encodeHevcBlockSizesAttribValue();
        attrib_list[i].type = VAConfigAttribEncHEVCBlockSizes;
        i++;
    }
    attrib_list[i].value = 1;
    attrib_list[i].type = VAConfigAttribEncMaxRefFrames;
    i++;
    attrib_list[i].value = VA_PREDICTION_DIRECTION_PREVIOUS;
    attrib_list[i].type = VAConfigAttribPredictionDirection;
    i++;
    attrib_list[i].value = 1;
    attrib_list[i].type = VAConfigAttribEncMaxSlices;
    i++;
    *num_attribs = i;
    return VA_STATUS_SUCCESS;
}

void nvEncodeResetTransientState(void) {
    pthread_mutex_lock(&encode_probe_cache_mutex);
    encodeProbeCache.valid = false;
    encodeProbeCache.gpuId = 0;
    encodeProbeCache.supportsEncodeH264 = false;
    encodeProbeCache.supportsEncodeH26410Bit = false;
    encodeProbeCache.supportsEncodeH264444 = false;
    encodeProbeCache.supportsEncodeHEVC = false;
    encodeProbeCache.supportsEncodeAV1 = false;
    encodeProbeCache.supportsEncodeAV110Bit = false;
    encodeProbeCache.supportsEncodeHEVC10Bit = false;
    encodeProbeCache.supportsEncodeHEVC422 = false;
    encodeProbeCache.supportsEncodeHEVC444 = false;
    pthread_mutex_unlock(&encode_probe_cache_mutex);
    __atomic_store_n(&encodeInputAllocCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&encodeInputFreeCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&encodeInputLiveBytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&encodeInputPeakBytes, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencSessionOpenCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencSessionDestroyCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencSessionPeakLive, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencBitstreamCreateCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencBitstreamDestroyCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencBitstreamPeakLive, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencRegisteredCreateCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencRegisteredDestroyCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencRegisteredPeakLive, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencMappedCreateCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencMappedDestroyCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&nvencMappedPeakLive, 0, __ATOMIC_RELAXED);

    pthread_mutex_lock(&nvencVisibleMemMutex);
    nvencVisibleGlobalDeltaUsed = 0;
    nvencVisibleGlobalPeakDeltaUsed = 0;
    pthread_mutex_unlock(&nvencVisibleMemMutex);
}

void nvEncodeUnload(void) {
    pthread_mutex_lock(&nvenc_loader_mutex);
    nvenc_free_functions(&nv);
    pthread_mutex_unlock(&nvenc_loader_mutex);
}

bool nvEncodeResourcesIdle(void) {
    return counterLoad(&encodeInputLiveBytes) == 0 && trackedNvencObjectsIdle();
}

bool nvEncodeDestroyContext(NVContext *nvCtx) {
    if (!destroyEncodeSession(nvCtx)) {
        return false;
    }
    free(nvCtx->encode);
    nvCtx->encode = NULL;
    return true;
}
