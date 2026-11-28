#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <drm_fourcc.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

#define SKIP_EXIT_CODE 77
#define POOL_SIZE 25

typedef enum {
    TEARDOWN_CLOSE_BEFORE_DESTROY_BORROWED,
    TEARDOWN_CLOSE_BEFORE_DESTROY_CONTEXT,
    TEARDOWN_CLOSE_AFTER_DESTROY_CONTEXT_THEN_REALISE,
} TeardownOrder;

static int countSelfDmaBufFds(void) {
    DIR *dir = opendir("/proc/self/fd");
    if (dir == NULL) {
        return -1;
    }

    int count = 0;
    struct dirent *ent;
    char path[300];
    char target[128];
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        int len = snprintf(path, sizeof(path), "/proc/self/fd/%s", ent->d_name);
        if (len < 0 || (size_t) len >= sizeof(path)) {
            continue;
        }
        ssize_t n = readlink(path, target, sizeof(target) - 1);
        if (n > 0) {
            target[n] = '\0';
            if (strstr(target, "dmabuf") != NULL) {
                count++;
            }
        }
    }

    closedir(dir);
    return count;
}

static void closeExportDescriptor(VADRMPRIMESurfaceDescriptor *desc) {
    for (uint32_t o = 0; o < desc->num_objects; o++) {
        if (desc->objects[o].fd >= 0) {
            close(desc->objects[o].fd);
            desc->objects[o].fd = -1;
        }
    }
}

static bool hasProfile(const VAProfile *profiles, int numProfiles, VAProfile wanted) {
    for (int i = 0; i < numProfiles; i++) {
        if (profiles[i] == wanted) {
            return true;
        }
    }
    return false;
}

static int pickDecodeConfigs(VADisplay dpy, unsigned int rtFormat,
                             const VAProfile *candidates, size_t numCandidates,
                             VAConfigID outConfigs[2]) {
    int maxProfiles = vaMaxNumProfiles(dpy);
    if (maxProfiles <= 0) {
        return 0;
    }

    VAProfile *supported = calloc((size_t) maxProfiles, sizeof(VAProfile));
    if (supported == NULL) {
        return 0;
    }

    int numProfiles = 0;
    if (vaQueryConfigProfiles(dpy, supported, &numProfiles) != VA_STATUS_SUCCESS) {
        free(supported);
        return 0;
    }

    VAConfigAttrib attrib = {
        .type = VAConfigAttribRTFormat,
        .value = rtFormat,
    };
    int found = 0;
    for (size_t i = 0; i < numCandidates && found < 2; i++) {
        if (!hasProfile(supported, numProfiles, candidates[i])) {
            continue;
        }
        VAConfigAttrib query = { .type = VAConfigAttribRTFormat, .value = 0 };
        if (vaGetConfigAttributes(dpy, candidates[i], VAEntrypointVLD, &query, 1) != VA_STATUS_SUCCESS ||
            (query.value & rtFormat) == 0) {
            continue;
        }
        if (vaCreateConfig(dpy, candidates[i], VAEntrypointVLD, &attrib, 1, &outConfigs[found]) == VA_STATUS_SUCCESS) {
            found++;
        }
    }

    free(supported);
    return found;
}

static VAStatus importExportedSurface(VADisplay dpy, unsigned int rtFormat, uint32_t fourcc,
                                      unsigned int width, unsigned int height,
                                      const VADRMPRIMESurfaceDescriptor *desc, bool usePrime2,
                                      VASurfaceID *outSurface) {
    VASurfaceAttrib attrs[3];
    unsigned int numAttribs = 0;
    VASurfaceAttribExternalBuffers ext;
    uintptr_t bufFds[4];
    VADRMPRIMESurfaceDescriptor descCopy = *desc;

    if (!usePrime2) {
        memset(&ext, 0, sizeof(ext));
        ext.pixel_format = fourcc;
        ext.width = width;
        ext.height = height;
        ext.num_planes = desc->num_layers;
        ext.num_buffers = desc->num_objects;
        for (uint32_t o = 0; o < desc->num_objects; o++) {
            bufFds[o] = (uintptr_t) desc->objects[o].fd;
            ext.data_size += desc->objects[o].size;
        }
        for (uint32_t l = 0; l < desc->num_layers; l++) {
            ext.pitches[l] = desc->layers[l].pitch[0];
            ext.offsets[l] = desc->layers[l].offset[0];
        }
        ext.buffers = bufFds;

        attrs[numAttribs].type = VASurfaceAttribMemoryType;
        attrs[numAttribs].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[numAttribs].value.type = VAGenericValueTypeInteger;
        attrs[numAttribs].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
        numAttribs++;

        attrs[numAttribs].type = VASurfaceAttribExternalBufferDescriptor;
        attrs[numAttribs].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[numAttribs].value.type = VAGenericValueTypePointer;
        attrs[numAttribs].value.value.p = &ext;
        numAttribs++;

        attrs[numAttribs].type = VASurfaceAttribPixelFormat;
        attrs[numAttribs].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[numAttribs].value.type = VAGenericValueTypeInteger;
        attrs[numAttribs].value.value.i = (int) fourcc;
        numAttribs++;
    } else {
        attrs[numAttribs].type = VASurfaceAttribMemoryType;
        attrs[numAttribs].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[numAttribs].value.type = VAGenericValueTypeInteger;
        attrs[numAttribs].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
        numAttribs++;

        attrs[numAttribs].type = VASurfaceAttribExternalBufferDescriptor;
        attrs[numAttribs].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[numAttribs].value.type = VAGenericValueTypePointer;
        attrs[numAttribs].value.value.p = &descCopy;
        numAttribs++;
    }

    return vaCreateSurfaces(dpy, rtFormat, width, height, outSurface, 1, attrs, numAttribs);
}

static bool testSameResolutionReimport(VADisplay dpy, unsigned int rtFormat, uint32_t fourcc,
                                       const VAProfile *profileCandidates, size_t numProfileCandidates,
                                       unsigned int width, unsigned int height,
                                       bool usePrime2, TeardownOrder teardownOrder,
                                       int displayFdBase, int maxExpectedCachedFds,
                                       const char *label) {
    VAConfigID configs[2] = { VA_INVALID_ID, VA_INVALID_ID };
    int numConfigs = pickDecodeConfigs(dpy, rtFormat, profileCandidates, numProfileCandidates, configs);
    if (numConfigs == 0) {
        printf("  %-66s SKIP (unsupported profile/format)\n", label);
        return true;
    }
    VAConfigID cfgA = configs[0];
    VAConfigID cfgB = numConfigs > 1 ? configs[1] : configs[0];

    VAContextID ctx = VA_INVALID_ID;
    VAStatus st = vaCreateContext(dpy, cfgA, (int) width, (int) height, VA_PROGRESSIVE, NULL, 0, &ctx);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[FAIL] %s: vaCreateContext(initial): %s\n", label, vaErrorStr(st));
        for (int i = 0; i < numConfigs; i++) {
            vaDestroyConfig(dpy, configs[i]);
        }
        return false;
    }

    VASurfaceID origSurfs[POOL_SIZE];
    VADRMPRIMESurfaceDescriptor descs[POOL_SIZE];
    memset(descs, 0, sizeof(descs));
    for (int i = 0; i < POOL_SIZE; i++) {
        for (int o = 0; o < 4; o++) {
            descs[i].objects[o].fd = -1;
        }
    }

    st = vaCreateSurfaces(dpy, rtFormat, width, height, origSurfs, POOL_SIZE, NULL, 0);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[FAIL] %s: vaCreateSurfaces(orig): %s\n", label, vaErrorStr(st));
        vaDestroyContext(dpy, ctx);
        for (int i = 0; i < numConfigs; i++) {
            vaDestroyConfig(dpy, configs[i]);
        }
        return false;
    }

    bool ok = true;
    int exportedCount = 0;
    for (int i = 0; i < POOL_SIZE; i++) {
        st = vaExportSurfaceHandle(dpy, origSurfs[i],
                                   VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_SEPARATE_LAYERS | VA_EXPORT_SURFACE_READ_WRITE,
                                   &descs[i]);
        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "[FAIL] %s: vaExportSurfaceHandle[%d]: %s\n", label, i, vaErrorStr(st));
            ok = false;
            break;
        }
        exportedCount++;
    }

    if (vaDestroySurfaces(dpy, origSurfs, POOL_SIZE) != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[FAIL] %s: vaDestroySurfaces(orig) failed\n", label);
        ok = false;
    }
    if (vaDestroyContext(dpy, ctx) != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[FAIL] %s: vaDestroyContext(initial) failed\n", label);
        ok = false;
    }
    ctx = VA_INVALID_ID;

    // Re-create contexts at the same resolution inside the same VA instance
    // and re-import every exported buffer across multiple cycles.
    const int cycles = 3;
    for (int c = 0; c < cycles && ok; c++) {
        VAConfigID cfg = (c % 2 == 0) ? cfgB : cfgA;
        st = vaCreateContext(dpy, cfg, (int) width, (int) height, VA_PROGRESSIVE, NULL, 0, &ctx);
        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "[FAIL] %s: cycle %d vaCreateContext: %s\n", label, c, vaErrorStr(st));
            ok = false;
            break;
        }

        VASurfaceID impSurfs[POOL_SIZE];
        int importedCount = 0;
        for (int i = 0; i < exportedCount; i++) {
            st = importExportedSurface(dpy, rtFormat, fourcc, width, height,
                                       &descs[i], usePrime2, &impSurfs[i]);
            if (st != VA_STATUS_SUCCESS) {
                fprintf(stderr, "[FAIL] %s: cycle %d surface %d/%d import failed: %s\n",
                        label, c, i, exportedCount, vaErrorStr(st));
                ok = false;
                break;
            }
            importedCount++;
        }

        const bool lastCycle = (c == cycles - 1);
        if (lastCycle && ok && teardownOrder == TEARDOWN_CLOSE_BEFORE_DESTROY_BORROWED) {
            for (int i = 0; i < exportedCount; i++) {
                closeExportDescriptor(&descs[i]);
            }
        }

        if (importedCount > 0 && vaDestroySurfaces(dpy, impSurfs, importedCount) != VA_STATUS_SUCCESS) {
            fprintf(stderr, "[FAIL] %s: cycle %d vaDestroySurfaces(imp) failed\n", label, c);
            ok = false;
        }

        if (lastCycle && ok && teardownOrder == TEARDOWN_CLOSE_BEFORE_DESTROY_CONTEXT) {
            for (int i = 0; i < exportedCount; i++) {
                closeExportDescriptor(&descs[i]);
            }
        }

        if (vaDestroyContext(dpy, ctx) != VA_STATUS_SUCCESS) {
            fprintf(stderr, "[FAIL] %s: cycle %d vaDestroyContext failed\n", label, c);
            ok = false;
        }
        ctx = VA_INVALID_ID;
    }

    for (int i = 0; i < exportedCount; i++) {
        closeExportDescriptor(&descs[i]);
    }

    // Exercise direct_realiseSurface() pruning before allocating a new stream's
    // surface when client FDs were closed only after context teardown.
    VASurfaceID nextSurf = VA_INVALID_ID;
    int extraLiveFds = 0;
    if (ok && teardownOrder == TEARDOWN_CLOSE_AFTER_DESTROY_CONTEXT_THEN_REALISE) {
        st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 640, 360, &nextSurf, 1, NULL, 0);
        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "[FAIL] %s: vaCreateSurfaces(next): %s\n", label, vaErrorStr(st));
            ok = false;
        } else {
            VADRMPRIMESurfaceDescriptor nextDesc;
            memset(&nextDesc, 0, sizeof(nextDesc));
            for (int o = 0; o < 4; o++) {
                nextDesc.objects[o].fd = -1;
            }
            st = vaExportSurfaceHandle(dpy, nextSurf, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_SEPARATE_LAYERS | VA_EXPORT_SURFACE_READ_WRITE,
                                       &nextDesc);
            if (st != VA_STATUS_SUCCESS) {
                fprintf(stderr, "[FAIL] %s: vaExportSurfaceHandle(next): %s\n", label, vaErrorStr(st));
                ok = false;
            } else {
                // Keep nextSurf alive (attached, not detached) while checking
                // that the prior stream's dead detached images were already pruned
                // during direct_realiseSurface().
                extraLiveFds = (int) nextDesc.num_objects;
                closeExportDescriptor(&nextDesc);
            }
        }
    }

    if (ok && displayFdBase >= 0 && maxExpectedCachedFds >= 0) {
        int fdDelta = countSelfDmaBufFds() - displayFdBase;
        int limit = maxExpectedCachedFds + extraLiveFds;
        if (fdDelta > limit) {
            fprintf(stderr, "[FAIL] %s: expected <= %d total dma-buf FDs after teardown, got %d\n",
                    label, limit, fdDelta);
            ok = false;
        } else {
            printf("  %-66s PASS (dmabuf FDs: %d)\n", label, fdDelta);
        }
    } else if (ok) {
        printf("  %-66s PASS\n", label);
    }

    if (nextSurf != VA_INVALID_ID) {
        vaDestroySurfaces(dpy, &nextSurf, 1);
    }

    for (int i = 0; i < numConfigs; i++) {
        vaDestroyConfig(dpy, configs[i]);
    }
    return ok;
}

static bool testP012ExportAsP016RoundTrip(VADisplay dpy) {
    const char *label = "P012 exported as P016 re-import round-trip";
    VASurfaceID orig = VA_INVALID_ID;
    VASurfaceID imp = VA_INVALID_ID;
    VADRMPRIMESurfaceDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    for (int o = 0; o < 4; o++) {
        desc.objects[o].fd = -1;
    }

    VAStatus st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420_12, 640, 360, &orig, 1, NULL, 0);
    if (st == VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT) {
        printf("  %-66s SKIP (12-bit unsupported)\n", label);
        return true;
    }
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[FAIL] %s: vaCreateSurfaces(P012): %s\n", label, vaErrorStr(st));
        return false;
    }

    st = vaExportSurfaceHandle(dpy, orig, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                               VA_EXPORT_SURFACE_SEPARATE_LAYERS | VA_EXPORT_SURFACE_READ_WRITE,
                               &desc);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[FAIL] %s: vaExportSurfaceHandle: %s\n", label, vaErrorStr(st));
        vaDestroySurfaces(dpy, &orig, 1);
        return false;
    }

    vaDestroySurfaces(dpy, &orig, 1);

    st = importExportedSurface(dpy, VA_RT_FORMAT_YUV420_12, desc.fourcc, 640, 360,
                               &desc, true, &imp);
    closeExportDescriptor(&desc);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[FAIL] %s: re-import (fourcc=0x%08x) failed: %s\n",
                label, desc.fourcc, vaErrorStr(st));
        return false;
    }

    vaDestroySurfaces(dpy, &imp, 1);
    printf("  %-66s PASS\n", label);
    return true;
}

int main(void) {
    const char *renderNode = getenv("RENDER_NODE");
    if (renderNode == NULL || renderNode[0] == '\0') {
        renderNode = "/dev/dri/renderD128";
    }

    int drmFd = open(renderNode, O_RDWR | O_CLOEXEC);
    if (drmFd < 0) {
        fprintf(stderr, "Skipping: unable to open %s (%s)\n", renderNode, strerror(errno));
        return SKIP_EXIT_CODE;
    }

    VADisplay dpy = vaGetDisplayDRM(drmFd);
    if (dpy == NULL) {
        fprintf(stderr, "Skipping: vaGetDisplayDRM failed\n");
        close(drmFd);
        return SKIP_EXIT_CODE;
    }

    int major = 0, minor = 0;
    VAStatus st = vaInitialize(dpy, &major, &minor);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "Skipping: vaInitialize failed (%s)\n", vaErrorStr(st));
        close(drmFd);
        return SKIP_EXIT_CODE;
    }

    const char *vendor = vaQueryVendorString(dpy);
    if (vendor == NULL || strstr(vendor, "direct backend") == NULL) {
        fprintf(stderr, "Skipping: not running direct backend (vendor=%s)\n", vendor ? vendor : "null");
        vaTerminate(dpy);
        close(drmFd);
        return SKIP_EXIT_CODE;
    }

    int maxCachedImages = 16;
    const char *maxEnv = getenv("NVD_MAX_DETACHED_BACKING_IMAGES");
    if (maxEnv != NULL && maxEnv[0] != '\0') {
        char *end = NULL;
        unsigned long parsed = strtoul(maxEnv, &end, 10);
        if (end != maxEnv && *end == '\0') {
            maxCachedImages = (int) parsed;
        }
    }
    const int maxExpectedCachedFds = maxCachedImages * 2; // at most 2 planes for NV12/P010

    static const VAProfile nv12Profiles[] = {
        VAProfileH264Main,
        VAProfileH264High,
        VAProfileHEVCMain,
        VAProfileVP9Profile0,
        VAProfileAV1Profile0,
    };
    static const VAProfile p010Profiles[] = {
        VAProfileHEVCMain10,
        VAProfileVP9Profile2,
        VAProfileAV1Profile0,
    };

    const int displayFdBase = countSelfDmaBufFds();
    printf("\n=== nvidia-vaapi-driver detached backing-image re-import tests ===\n\n");

    bool ok = true;
    ok &= testSameResolutionReimport(dpy, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
                                     nv12Profiles, sizeof(nv12Profiles) / sizeof(nv12Profiles[0]),
                                     3840, 2160, false, TEARDOWN_CLOSE_BEFORE_DESTROY_BORROWED,
                                     displayFdBase, maxExpectedCachedFds,
                                     "4K NV12 x25 DRM_PRIME (close -> destroy borrowed)");
    ok &= testSameResolutionReimport(dpy, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
                                     nv12Profiles, sizeof(nv12Profiles) / sizeof(nv12Profiles[0]),
                                     3840, 2160, true, TEARDOWN_CLOSE_BEFORE_DESTROY_CONTEXT,
                                     displayFdBase, maxExpectedCachedFds,
                                     "4K NV12 x25 DRM_PRIME_2 (destroy borrowed -> close -> ctx)");
    ok &= testSameResolutionReimport(dpy, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
                                     nv12Profiles, sizeof(nv12Profiles) / sizeof(nv12Profiles[0]),
                                     3840, 2160, false, TEARDOWN_CLOSE_AFTER_DESTROY_CONTEXT_THEN_REALISE,
                                     displayFdBase, maxExpectedCachedFds,
                                     "4K NV12 x25 DRM_PRIME (ctx -> close -> realise next)");
    ok &= testSameResolutionReimport(dpy, VA_RT_FORMAT_YUV420_10, VA_FOURCC_P010,
                                     p010Profiles, sizeof(p010Profiles) / sizeof(p010Profiles[0]),
                                     3840, 2160, false, TEARDOWN_CLOSE_BEFORE_DESTROY_BORROWED,
                                     displayFdBase, maxExpectedCachedFds,
                                     "4K P010 x25 DRM_PRIME (close -> destroy borrowed)");
    ok &= testP012ExportAsP016RoundTrip(dpy);

    vaTerminate(dpy);
    close(drmFd);

    printf("\n");
    return ok ? 0 : 1;
}
