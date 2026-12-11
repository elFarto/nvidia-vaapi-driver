#include "vaapi-test.h"
#include <dlfcn.h>
#include <stdbool.h>
#include <va/va_drmcommon.h>

static bool hasEncoder(VADisplay display) {
    VAProfile *profiles = calloc((size_t)vaMaxNumProfiles(display), sizeof(*profiles));
    VAEntrypoint *entries = calloc((size_t)vaMaxNumEntrypoints(display), sizeof(*entries));
    REQUIRE(profiles != NULL && entries != NULL);
    int count = 0;
    VA_CHECK(vaQueryConfigProfiles(display, profiles, &count));
    bool encoder = false;
    int vpp = 0;
    for (int i = 0; i < count; i++) {
        for (int j = 0; j < i; j++) {
            REQUIRE(profiles[i] != profiles[j]);
        }
        int entryCount = 0;
        VA_CHECK(vaQueryConfigEntrypoints(display, profiles[i], entries, &entryCount));
        for (int j = 0; j < entryCount; j++) {
            encoder |= entries[j] == VAEntrypointEncSlice;
            if (profiles[i] == VAProfileNone && entries[j] == VAEntrypointVideoProc) {
                vpp++;
            }
        }
    }
    REQUIRE(vpp == 1);
    free(entries);
    free(profiles);
    return encoder;
}

static void checkDecodeAndVpp(VADisplay display) {
    VAConfigID config;
    VAContextID context;
    VA_CHECK(vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config));
    VA_CHECK(vaCreateContext(display, config, 192, 192, VA_PROGRESSIVE, NULL, 0, &context));
    VA_CHECK(vaDestroyContext(display, context));
    VA_CHECK(vaDestroyConfig(display, config));

    VA_CHECK(vaCreateConfig(display, VAProfileH264High, VAEntrypointVLD, NULL, 0, &config));
    VA_CHECK(vaDestroyConfig(display, config));

    VASurfaceID surface;
    VA_CHECK(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, 192, 192, &surface, 1, NULL, 0));
    VADRMPRIMESurfaceDescriptor desc = {0};
    VA_CHECK(vaExportSurfaceHandle(display, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &desc));
    REQUIRE(desc.num_objects == (getenv("NVD_SINGLE_BUFFER") != NULL ? 1u : 2u));
    REQUIRE(desc.num_layers == 2);
    for (uint32_t i = 0; i < desc.num_objects; i++) {
        REQUIRE(close(desc.objects[i].fd) == 0);
    }
    VA_CHECK(vaDestroySurfaces(display, &surface, 1));
}

static void checkMixedInstances(void) {
    int disabledFd, enabledFd, cachedFd;
    REQUIRE(unsetenv("NVD_ENABLE_NVENC") == 0);
    VADisplay disabled = openDisplay(&disabledFd);
    REQUIRE(!hasEncoder(disabled));

    REQUIRE(setenv("NVD_ENABLE_NVENC", "1", 1) == 0);
    VADisplay enabled = openDisplay(&enabledFd);
    REQUIRE(hasEncoder(enabled));
    REQUIRE(!hasEncoder(disabled));

    REQUIRE(unsetenv("NVD_ENABLE_NVENC") == 0);
    VADisplay cached = openDisplay(&cachedFd);
    REQUIRE(!hasEncoder(cached));
    REQUIRE(hasEncoder(enabled));
    VAConfigID config = VA_INVALID_ID;
    REQUIRE(vaCreateConfig(cached, VAProfileH264High, VAEntrypointEncSlice,
                           NULL, 0, &config) == VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
    checkDecodeAndVpp(cached);
    VA_CHECK(vaTerminate(cached));
    REQUIRE(close(cachedFd) == 0);
    VA_CHECK(vaTerminate(enabled));
    REQUIRE(close(enabledFd) == 0);
    checkDecodeAndVpp(disabled);
    VA_CHECK(vaTerminate(disabled));
    REQUIRE(close(disabledFd) == 0);
}

int main(int argc, char **argv) {
    REQUIRE(argc == 2);
    if (strcmp(argv[1], "mixed") == 0) {
        checkMixedInstances();
        puts("mixed encode opt-in instances and capability cache checks passed");
        return 0;
    }
    const bool enabled = strcmp(argv[1], "1") == 0;
    if (strcmp(argv[1], "unset") == 0) {
        REQUIRE(unsetenv("NVD_ENABLE_NVENC") == 0);
    } else {
        REQUIRE(setenv("NVD_ENABLE_NVENC", argv[1], 1) == 0);
    }
    for (int iteration = 0; iteration < 3; iteration++) {
        int fd;
        VADisplay display = openDisplay(&fd);
        REQUIRE(hasEncoder(display) == enabled);
        if (!enabled) {
            VAConfigID config = VA_INVALID_ID;
            REQUIRE(vaCreateConfig(display, VAProfileH264High, VAEntrypointEncSlice,
                                   NULL, 0, &config) == VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
            // A cached capability result or a live environment change must not
            // enable an instance that was initialized with encoding disabled.
            REQUIRE(setenv("NVD_ENABLE_NVENC", "1", 1) == 0);
            REQUIRE(!hasEncoder(display));
            void *encoderLibrary = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_NOLOAD);
            REQUIRE(encoderLibrary == NULL);
            REQUIRE(setenv("NVD_ENABLE_NVENC", argv[1], 1) == 0);
            if (strcmp(argv[1], "unset") == 0) {
                REQUIRE(unsetenv("NVD_ENABLE_NVENC") == 0);
            }
        }
        checkDecodeAndVpp(display);
        VA_CHECK(vaTerminate(display));
        REQUIRE(close(fd) == 0);
    }
    puts("encode opt-in, profile enumeration, VPP and native export checks passed");
    return 0;
}
