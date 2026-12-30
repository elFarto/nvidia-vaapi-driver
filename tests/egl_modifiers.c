/*
 * List DMA-BUF formats and modifiers exposed by EGL for one DRM device.
 *
 * Usage: egl-modifiers /dev/dri/renderD128
 *        egl-modifiers /dev/dri/card0
 *
 * The path may be either the render node or the card/primary node; both are
 * matched to the corresponding EGLDeviceEXT through their DRM device identity.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <drm_fourcc.h>
#include <xf86drm.h>

static bool has_extension(const char *extensions, const char *name)
{
    if (!extensions)
        return false;
    size_t len = strlen(name);
    for (const char *p = extensions; (p = strstr(p, name)); p += len) {
        if ((p == extensions || p[-1] == ' ') && (p[len] == '\0' || p[len] == ' '))
            return true;
    }
    return false;
}

static const char *egl_error_string(EGLint error)
{
    switch (error) {
    case EGL_SUCCESS: return "EGL_SUCCESS";
    case EGL_NOT_INITIALIZED: return "EGL_NOT_INITIALIZED";
    case EGL_BAD_ACCESS: return "EGL_BAD_ACCESS";
    case EGL_BAD_ALLOC: return "EGL_BAD_ALLOC";
    case EGL_BAD_ATTRIBUTE: return "EGL_BAD_ATTRIBUTE";
    case EGL_BAD_CONFIG: return "EGL_BAD_CONFIG";
    case EGL_BAD_CONTEXT: return "EGL_BAD_CONTEXT";
    case EGL_BAD_CURRENT_SURFACE: return "EGL_BAD_CURRENT_SURFACE";
    case EGL_BAD_DISPLAY: return "EGL_BAD_DISPLAY";
    case EGL_BAD_MATCH: return "EGL_BAD_MATCH";
    case EGL_BAD_NATIVE_PIXMAP: return "EGL_BAD_NATIVE_PIXMAP";
    case EGL_BAD_NATIVE_WINDOW: return "EGL_BAD_NATIVE_WINDOW";
    case EGL_BAD_PARAMETER: return "EGL_BAD_PARAMETER";
    case EGL_BAD_SURFACE: return "EGL_BAD_SURFACE";
    case EGL_CONTEXT_LOST: return "EGL_CONTEXT_LOST";
    default: return "EGL_UNKNOWN_ERROR";
    }
}

static int32_t path_rdev(const char *path, dev_t *rdev)
{
    struct stat st;
    if (!path || stat(path, &st) < 0)
        return -1;
    *rdev = st.st_rdev;
    return 0;
}

static bool same_drm_device(dev_t a, dev_t b)
{
    if (a == b)
        return true;

    drmDevicePtr devices[64];
    int32_t count = drmGetDevices2(0, devices, 64);
    if (count < 0)
        return false;

    int32_t index_a = -1, index_b = -1;
    for (int32_t i = 0; i < count; ++i) {
        for (int32_t node = 0; node < DRM_NODE_MAX; ++node) {
            if (!(devices[i]->available_nodes & (1u << node)) || !devices[i]->nodes[node])
                continue;
            dev_t rdev;
            if (path_rdev(devices[i]->nodes[node], &rdev) < 0)
                continue;
            if (rdev == a)
                index_a = i;
            if (rdev == b)
                index_b = i;
        }
    }
    bool same = index_a >= 0 && index_a == index_b;
    drmFreeDevices(devices, count);
    return same;
}

static bool device_matches(EGLDeviceEXT device, dev_t target_rdev,
                           PFNEGLQUERYDEVICESTRINGEXTPROC query_string,
                           const char *paths[2])
{
    static const EGLint path_attrs[3] = {
        EGL_DRM_DEVICE_FILE_EXT,
        EGL_DRM_RENDER_NODE_FILE_EXT,
        EGL_NONE,
    };
    for (uint32_t i = 0; path_attrs[i] != EGL_NONE; ++i) {
        const char *path = query_string(device, path_attrs[i]);
        paths[i] = path;
        dev_t rdev;
        if (path && path_rdev(path, &rdev) == 0 && same_drm_device(rdev, target_rdev))
            return true;
    }
    return false;
}

int32_t main(int32_t argc, char **argv)
{
    if (argc != 2 || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
        fprintf(stderr, "Usage: %s <drm-device>\n"
                        "  e.g. %s /dev/dri/renderD128\n"
                        "       %s /dev/dri/card0\n",
                argv[0], argv[0], argv[0]);
        return argc == 2 ? 0 : 1;
    }

    const char *target_path = argv[1];
    dev_t target_rdev;
    if (path_rdev(target_path, &target_rdev) < 0) {
        fprintf(stderr, "%s: cannot stat '%s': %s\n", argv[0], target_path, strerror(errno));
        return 1;
    }

    PFNEGLQUERYDEVICESEXTPROC query_devices =
        (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLQUERYDEVICESTRINGEXTPROC query_string =
        (PFNEGLQUERYDEVICESTRINGEXTPROC)eglGetProcAddress("eglQueryDeviceStringEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_platform_display_ext =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    PFNEGLQUERYDMABUFFORMATSEXTPROC query_formats =
        (PFNEGLQUERYDMABUFFORMATSEXTPROC)eglGetProcAddress("eglQueryDmaBufFormatsEXT");
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query_modifiers =
        (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");

    if (!query_devices || !query_string) {
        fprintf(stderr, "%s: EGL device enumeration is not available\n", argv[0]);
        return 1;
    }
    if (!query_formats || !query_modifiers) {
        fprintf(stderr, "%s: EGL_EXT_image_dma_buf_import_modifiers is not available\n", argv[0]);
        return 1;
    }

    EGLint max_devices = 8, num_devices = 0;
    EGLDeviceEXT *devices = nullptr;
    for (;;) {
        EGLDeviceEXT *list = realloc(devices, (size_t)max_devices * sizeof(*list));
        if (!list) {
            free(devices);
            fprintf(stderr, "%s: out of memory\n", argv[0]);
            return 1;
        }
        devices = list;
        num_devices = 0;
        if (!query_devices(max_devices, devices, &num_devices)) {
            printf("%s: eglQueryDevicesEXT failed: %s (0x%x)\n",
                   argv[0], egl_error_string(eglGetError()), eglGetError());
            free(devices);
            return 1;
        }
        if (num_devices < max_devices)
            break;
        if (max_devices >= 4096) {
            fprintf(stderr, "%s: too many EGL devices\n", argv[0]);
            free(devices);
            return 1;
        }
        max_devices *= 2;
    }

    EGLDeviceEXT selected = nullptr;
    const char *selected_paths[2] = { nullptr, nullptr };
    for (EGLint i = 0; i < num_devices; ++i) {
        const char *paths[2] = { nullptr, nullptr };
        if (device_matches(devices[i], target_rdev, query_string, paths)) {
            selected = devices[i];
            selected_paths[0] = paths[0];
            selected_paths[1] = paths[1];
            break;
        }
    }

    if (!selected) {
        fprintf(stderr, "%s: no EGL device matches '%s'\n", argv[0], target_path);
        fprintf(stderr, "Available EGL devices:\n");
        for (EGLint i = 0; i < num_devices; ++i) {
            const char *dev_path = query_string(devices[i], EGL_DRM_DEVICE_FILE_EXT);
            const char *render_path = query_string(devices[i], EGL_DRM_RENDER_NODE_FILE_EXT);
            fprintf(stderr, "  [%d] device=%s render=%s\n", i,
                    dev_path ? dev_path : "(none)", render_path ? render_path : "(none)");
        }
        free(devices);
        return 1;
    }

    EGLDisplay display = EGL_NO_DISPLAY;
    if (get_platform_display_ext)
        display = get_platform_display_ext(EGL_PLATFORM_DEVICE_EXT, selected, nullptr);
#if defined(EGL_VERSION_1_5)
    if (display == EGL_NO_DISPLAY)
        display = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, selected, nullptr);
#endif
    if (display == EGL_NO_DISPLAY) {
        printf("Failed to get EGL display for '%s': %s (0x%x)\n",
               target_path, egl_error_string(eglGetError()), eglGetError());
        free(devices);
        return 1;
    }

    EGLint major = 0, minor = 0;
    if (!eglInitialize(display, &major, &minor)) {
        printf("eglInitialize failed: %s (0x%x)\n",
               egl_error_string(eglGetError()), eglGetError());
        free(devices);
        return 1;
    }

    const char *extensions = eglQueryString(display, EGL_EXTENSIONS);
    const char *vendor = eglQueryString(display, EGL_VENDOR);
    printf("Requested device: %s\n", target_path);
    printf("EGL device:       %s\n", selected_paths[0] ? selected_paths[0] : "(no DRM device path)");
    printf("EGL render node:  %s\n", selected_paths[1] ? selected_paths[1] : "(no DRM render node path)");
    printf("EGL vendor:       %s\n", vendor ? vendor : "(unknown)");
    printf("EGL version:      %d.%d\n", major, minor);
    printf("EGL_EXT_image_dma_buf_import:           %s\n",
           has_extension(extensions, "EGL_EXT_image_dma_buf_import") ? "yes" : "no");
    printf("EGL_EXT_image_dma_buf_import_modifiers: %s\n",
           has_extension(extensions, "EGL_EXT_image_dma_buf_import_modifiers") ? "yes" : "no");
    printf("\n");

    EGLint num_formats = 0;
    if (!query_formats(display, 0, nullptr, &num_formats)) {
        printf("eglQueryDmaBufFormatsEXT failed: %s (0x%x)\n",
               egl_error_string(eglGetError()), eglGetError());
        eglTerminate(display);
        free(devices);
        return 1;
    }
    if (num_formats < 0) {
        printf("eglQueryDmaBufFormatsEXT returned invalid count %d\n", num_formats);
        eglTerminate(display);
        free(devices);
        return 1;
    }

    EGLint *formats = calloc((size_t)(num_formats ? num_formats : 1), sizeof(*formats));
    if (!formats) {
        fprintf(stderr, "%s: out of memory\n", argv[0]);
        eglTerminate(display);
        free(devices);
        return 1;
    }
    if (num_formats > 0) {
        EGLint returned = 0;
        if (!query_formats(display, num_formats, formats, &returned)) {
            printf("eglQueryDmaBufFormatsEXT failed: %s (0x%x)\n",
                   egl_error_string(eglGetError()), eglGetError());
            free(formats);
            eglTerminate(display);
            free(devices);
            return 1;
        }
        if (returned > num_formats)
            returned = num_formats;
        num_formats = returned;
    }

    printf("DMA-BUF formats: %d\n", num_formats);
    for (EGLint i = 0; i < num_formats; ++i) {
        uint32_t fourcc = (uint32_t)formats[i];
        char *format_name = drmGetFormatName(fourcc);
        printf("\n  %s (0x%08x)\n", format_name ? format_name : "unknown", fourcc);
        free(format_name);

        EGLint num_modifiers = 0;
        if (!query_modifiers(display, formats[i], 0, nullptr, nullptr, &num_modifiers) ||
            num_modifiers < 0) {
            printf("    eglQueryDmaBufModifiersEXT failed: %s (0x%x)\n",
                   egl_error_string(eglGetError()), eglGetError());
            continue;
        }

        if (!num_modifiers) {
            printf("    (no modifiers reported)\n");
            continue;
        }

        EGLuint64KHR *modifiers = calloc((size_t)num_modifiers, sizeof(*modifiers));
        EGLBoolean *external_only = calloc((size_t)num_modifiers, sizeof(*external_only));
        if (!modifiers || !external_only) {
            fprintf(stderr, "%s: out of memory\n", argv[0]);
            free(modifiers);
            free(external_only);
            free(formats);
            eglTerminate(display);
            free(devices);
            return 1;
        }

        EGLint returned = 0;
        if (!query_modifiers(display, formats[i], num_modifiers, modifiers,
                             external_only, &returned)) {
            printf("    eglQueryDmaBufModifiersEXT failed: %s (0x%x)\n",
                   egl_error_string(eglGetError()), eglGetError());
            free(modifiers);
            free(external_only);
            continue;
        }
        if (returned > num_modifiers)
            returned = num_modifiers;
        num_modifiers = returned;

        for (EGLint j = 0; j < num_modifiers; ++j) {
            uint64_t modifier = (uint64_t)modifiers[j];
            char *modifier_name = drmGetFormatModifierName(modifier);
            char *modifier_vendor = drmGetFormatModifierVendor(modifier);
            printf("    0x%016" PRIx64 "  %-28s vendor=%-24s external_only=%s\n",
                   modifier,
                   modifier_name ? modifier_name : "(unknown)",
                   modifier_vendor ? modifier_vendor : "(unknown)",
                   external_only[j] ? "yes" : "no");
            free(modifier_name);
            free(modifier_vendor);
        }
        free(modifiers);
        free(external_only);
    }

    free(formats);
    eglTerminate(display);
    free(devices);
    return 0;
}
