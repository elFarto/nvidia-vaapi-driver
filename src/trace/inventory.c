#include "build_info.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <class/cl0000.h>
#include <class/cl0080.h>
#include <class/cl2080.h>
#include <class/cl50a0.h>
#include <ctrl/ctrl0080/ctrl0080nvdec.h>
#include <ctrl/ctrl2080/ctrl2080ce.h>
#include <ctrl/ctrl2080/ctrl2080gpu.h>
#include <ctrl/ctrl2080/ctrl2080mc.h>
#include <ctrl/ctrl0000/ctrl0000gpu.h>
#include <ctrl/ctrl0080/ctrl0080gpu.h>
#include <ctrl/ctrl2080/ctrl2080fb.h>
#include <nv-ioctl-numbers.h>
#include <nv_escape.h>
#include <nv-ioctl.h>
#include <nvos.h>
#include <nvlimits.h>

static const char *rm_error(int32_t rc)
{
    if (rc < 0)
        return strerror(-rc);
    switch ((NvU32)rc) {
#define NV_STATUS_CODE(name, value, description) case value: return #name;
#include <nvstatuscodes.h>
#undef NV_STATUS_CODE
    default:
        return "unknown RM status";
    }
}

static int32_t rm_ioctl(int32_t fd, uint32_t nr, void *arg, size_t size)
{
    int32_t ret;
    do {
        ret = ioctl(fd, _IOC(_IOC_READ | _IOC_WRITE, NV_IOCTL_MAGIC, nr, size), arg);
    } while (ret < 0 && errno == EINTR);
    return ret < 0 ? -errno : 0;
}

static int32_t rm_alloc_object(int32_t ctl, uint32_t major, NvHandle client, NvHandle parent,
                           NvU32 cls, const void *params, NvU32 size, NvHandle *handle)
{
    NVOS64_PARAMETERS args = {
        .hRoot = client,
        .hObjectParent = parent,
        .hObjectNew = 0,
        .hClass = cls,
        .pAllocParms = (NvP64)params,
        .paramsSize = size,
    };
    /* Older RM versions carry the status in paramsSize or flags. */
    if (major < 535)
        args.paramsSize = 0;
    size_t envelope = major < 535 ? offsetof(NVOS64_PARAMETERS, status) : sizeof args;
    int32_t rc = rm_ioctl(ctl, NV_ESC_RM_ALLOC, &args, envelope);
    NvU32 status = major < 525 ? args.paramsSize : major < 535 ? args.flags : args.status;
    if (rc)
        return rc;
    if (status)
        return (int32_t)status;
    *handle = args.hObjectNew;
    return 0;
}

static int32_t rm_control(int32_t ctl, NvHandle client, NvHandle object, NvU32 cmd,
                      void *params, NvU32 size)
{
    NVOS54_PARAMETERS args = {
        .hClient = client,
        .hObject = object,
        .cmd = cmd,
        .params = (NvP64)params,
        .paramsSize = size,
    };
    int32_t rc = rm_ioctl(ctl, NV_ESC_RM_CONTROL, &args, sizeof args);
    return rc ? rc : (int32_t)args.status;
}

static int32_t rm_free(int32_t ctl, NvHandle client, NvHandle object)
{
    NVOS00_PARAMETERS args = {
        .hRoot = client,
        .hObjectParent = client,
        .hObjectOld = object,
    };
    int32_t rc = rm_ioctl(ctl, NV_ESC_RM_FREE, &args, sizeof args);
    return rc ? rc : (int32_t)args.status;
}

static void card_name(const nv_ioctl_card_info_t *card, char *name, size_t size)
{
    char path[160];
    snprintf(path, sizeof path, "/proc/driver/nvidia/gpus/%04x:%02x:%02x.%x/information",
             card->pci_info.domain, card->pci_info.bus, card->pci_info.slot,
             card->pci_info.function);
    FILE *file = fopen(path, "r");
    if (!file)
        return;
    char line[256];
    while (fgets(line, sizeof line, file)) {
        if (strncmp(line, "Model:", 6))
            continue;
        char *model = line + 6;
        while (*model == ' ' || *model == '\t')
            ++model;
        model[strcspn(model, "\r\n")] = 0;
        if (*model)
            snprintf(name, size, "%.*s", (int32_t)size - 1, model);
        break;
    }
    fclose(file);
}

struct engine_inventory {
    NvU32 type;
    int32_t classes_status;
    NvU32 class_count;
    NvU32 classes[NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE];
    int32_t caps_status;
    NvU8 caps[NV0080_CTRL_NVDEC_CAPS_TBL_SIZE];
    NvU8 copy_caps[NV2080_CTRL_CE_CAPS_TBL_SIZE];
};

struct card_inventory {
    int32_t arch_status;
    NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS arch;
    int32_t engines_status;
    NvU32 engine_count;
    struct engine_inventory engines[NV2080_GPU_MAX_ENGINES_LIST_SIZE];
    uint32_t instance;
    uint32_t class_count;
    NvU32 classes[NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE];
    int32_t classes_status;
    int32_t memory_status;
    NvU32 ram_location;
    NvU32 is_zero_fb;
    NvU32 coherence;
};

static void query_memory(int32_t ctl, NvHandle client, NvHandle subdevice,
                         struct card_inventory *info)
{
    info->memory_status = -ENOTSUP;
#if defined(NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB) && defined(NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO)
    NV2080_CTRL_FB_GET_INFO_V2_PARAMS params = {
        .fbInfoListSize = 3,
        .fbInfoList = {
            { .index = NV2080_CTRL_FB_INFO_INDEX_RAM_LOCATION, .data = 0 },
            { .index = NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB, .data = 0 },
            { .index = NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO, .data = 0 },
        },
    };
    int32_t rc = rm_control(ctl, client, subdevice, NV2080_CTRL_CMD_FB_GET_INFO_V2,
                        &params, sizeof params);
    if (rc) {
        info->memory_status = rc;
        return;
    }
    info->ram_location = params.fbInfoList[0].data;
    info->is_zero_fb = params.fbInfoList[1].data;
    info->coherence = params.fbInfoList[2].data;
    info->memory_status = 0;
#else
    (void)ctl;
    (void)client;
    (void)subdevice;
    (void)info;
#endif
}

static int32_t query_classes(int32_t ctl, NvHandle client, NvHandle device,
                         struct card_inventory *info)
{
#ifdef NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2
    NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS v2 = {0};
    int32_t v2_rc = rm_control(ctl, client, device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2,
                           &v2, sizeof v2);
    if (!v2_rc && v2.numClasses && v2.numClasses <= NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) {
        info->class_count = v2.numClasses;
        memcpy(info->classes, v2.classList, v2.numClasses * sizeof *v2.classList);
        return 0;
    }
#endif
    NvU32 classes[NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE] = {0};
    NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS legacy = {
        .numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE,
        .classList = (NvP64)classes,
    };
    int32_t legacy_rc = rm_control(ctl, client, device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST,
                               &legacy, sizeof legacy);
    if (legacy_rc || !legacy.numClasses || legacy.numClasses > NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) {
        return legacy_rc ? legacy_rc : -ENOTSUP;
    }
    info->class_count = legacy.numClasses;
    memcpy(info->classes, classes, legacy.numClasses * sizeof *classes);
    return 0;
}

static int32_t query_decode_caps(int32_t ctl, NvHandle client, NvHandle device,
                             struct engine_inventory *engine)
{
    NV0080_CTRL_NVDEC_GET_CAPS_PARAMS_V2 caps = {
        .instanceId = NV2080_ENGINE_TYPE_NVDEC_IDX(engine->type),
    };
    int32_t rc = rm_control(ctl, client, device, NV0080_CTRL_CMD_NVDEC_GET_CAPS_V2,
                        &caps, sizeof caps);
    if (!rc) {
        memcpy(engine->caps, caps.capsTbl, sizeof engine->caps);
        return 0;
    }
    NV0080_CTRL_NVDEC_GET_CAPS_PARAMS legacy = {
        .instanceId = caps.instanceId,
        .capsTblSize = sizeof engine->caps,
        .capsTbl = (NvP64)engine->caps,
    };
    return rm_control(ctl, client, device, NV0080_CTRL_CMD_NVDEC_GET_CAPS,
                      &legacy, sizeof legacy);
}

static int32_t query_copy_caps(int32_t ctl, NvHandle client, NvHandle subdevice,
                           struct engine_inventory *engine)
{
    NV2080_CTRL_CE_GET_CAPS_V2_PARAMS caps = { .ceEngineType = engine->type };
    int32_t rc = rm_control(ctl, client, subdevice, NV2080_CTRL_CMD_CE_GET_CAPS_V2,
                        &caps, sizeof caps);
    if (!rc) {
        memcpy(engine->copy_caps, caps.capsTbl, sizeof engine->copy_caps);
        return 0;
    }
    NV2080_CTRL_CE_GET_CAPS_PARAMS legacy = {
        .ceEngineType = engine->type,
        .capsTblSize = sizeof engine->copy_caps,
        .capsTbl = (NvP64)engine->copy_caps,
    };
    return rm_control(ctl, client, subdevice, NV2080_CTRL_CMD_CE_GET_CAPS,
                      &legacy, sizeof legacy);
}

static int32_t query_engines(int32_t ctl, NvHandle client, NvHandle device, NvHandle subdevice,
                         struct card_inventory *info)
{
    NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS list = {0};
    int32_t rc = rm_control(ctl, client, subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2,
                        &list, sizeof list);
    if (rc) {
        NV2080_CTRL_GPU_GET_ENGINES_PARAMS legacy = {
            .engineCount = NV2080_GPU_MAX_ENGINES_LIST_SIZE,
            .engineList = (NvP64)list.engineList,
        };
        rc = rm_control(ctl, client, subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES,
                        &legacy, sizeof legacy);
        if (rc)
            return rc;
        list.engineCount = legacy.engineCount;
    }
    if (list.engineCount > NV2080_GPU_MAX_ENGINES_LIST_SIZE)
        return -EOVERFLOW;
    info->engine_count = list.engineCount;
    for (NvU32 i = 0; i < list.engineCount; ++i) {
        struct engine_inventory *engine = &info->engines[i];
        engine->type = list.engineList[i];
        NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS classes = {
            .engineType = engine->type,
            .numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE,
            .classList = (NvP64)engine->classes,
        };
        rc = rm_control(ctl, client, subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST,
                        &classes, sizeof classes);
        engine->classes_status = rc;
        if (!rc && classes.numClasses > NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE)
            engine->classes_status = -EOVERFLOW;
        if (!engine->classes_status)
            engine->class_count = classes.numClasses;
        if (NV2080_ENGINE_TYPE_IS_NVDEC(engine->type))
            engine->caps_status = query_decode_caps(ctl, client, device, engine);
        else if (NV2080_ENGINE_TYPE_IS_COPY(engine->type))
            engine->caps_status = query_copy_caps(ctl, client, subdevice, engine);
    }
    return 0;
}

/* Inventory does not require a known decoder profile. */
static int32_t card_probe(const nv_ioctl_card_info_t *card, uint32_t major,
                      struct card_inventory *info)
{
    *info = (struct card_inventory){0};
    char path[64];
    snprintf(path, sizeof path, "/dev/nvidia%u", card->minor_number);
    int32_t gpu = open(path, O_RDWR | O_CLOEXEC);
    if (gpu < 0)
        return -errno;
    int32_t ctl = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) {
        int32_t rc = -errno;
        close(gpu);
        return rc;
    }
    nv_ioctl_register_fd_t reg = { .ctl_fd = ctl };
    int32_t rc = rm_ioctl(gpu, NV_ESC_REGISTER_FD, &reg, sizeof reg);
    NvHandle client = 0;
    if (!rc)
        rc = rm_alloc_object(ctl, major, 0, 0, NV01_ROOT, nullptr, 0, &client);
    if (!rc) {
        NV0000_CTRL_GPU_GET_ID_INFO_V2_PARAMS id = { .gpuId = card->gpu_id };
        rc = rm_control(ctl, client, client, NV0000_CTRL_CMD_GPU_GET_ID_INFO_V2,
                        &id, sizeof id);
        if (!rc) {
            info->instance = id.deviceInstance;
            NV0080_ALLOC_PARAMETERS device = { .deviceId = id.deviceInstance };
            NvHandle device_handle = 0;
            int32_t class_rc = rm_alloc_object(ctl, major, client, client, NV01_DEVICE_0,
                                           &device, sizeof device, &device_handle);
            if (!class_rc) {
                class_rc = query_classes(ctl, client, device_handle, info);
                NV2080_ALLOC_PARAMETERS subdevice = { .subDeviceId = id.subDeviceInstance };
                NvHandle subdevice_handle = 0;
                int32_t sub_rc = rm_alloc_object(ctl, major, client, device_handle,
                                             NV20_SUBDEVICE_0, &subdevice,
                                             sizeof subdevice, &subdevice_handle);
                if (!sub_rc) {
                    info->arch_status = rm_control(ctl, client, subdevice_handle,
                                                   NV2080_CTRL_CMD_MC_GET_ARCH_INFO,
                                                   &info->arch, sizeof info->arch);
                    info->engines_status = query_engines(ctl, client, device_handle,
                                                         subdevice_handle, info);
                    query_memory(ctl, client, subdevice_handle, info);
                } else {
                    info->arch_status = sub_rc;
                    info->engines_status = sub_rc;
                    info->memory_status = sub_rc;
                }
            } else {
                info->arch_status = class_rc;
                info->engines_status = class_rc;
                info->memory_status = class_rc;
            }
            info->classes_status = class_rc;
        }
        int32_t free_rc = rm_free(ctl, client, client);
        if (!rc)
            rc = free_rc;
    }
    close(ctl);
    close(gpu);
    return rc;
}

static void print_classes(int32_t status, const NvU32 *classes, NvU32 count)
{
    if (status) {
        printf("  classes unavailable (%s)\n", rm_error(status));
        return;
    }
    printf("  classes[%u]", count);
    for (NvU32 i = 0; i < count; ++i) {
        if (i && i % 20 == 0)
            printf("\n    ");
        printf(" %04x", classes[i]);
    }
    putchar('\n');
}

static void print_copy_flags(const NvU8 *caps)
{
    printf("      COPY flags:");
#define PRINT_CAP(flag) if (NV2080_CTRL_CE_GET_CAP(caps, NV2080_CTRL_CE_CAPS_CE_##flag)) printf(" " #flag)
    PRINT_CAP(GRCE);
    PRINT_CAP(SHARED);
    PRINT_CAP(SYSMEM_READ);
    PRINT_CAP(SYSMEM_WRITE);
    PRINT_CAP(NVLINK_P2P);
    PRINT_CAP(SYSMEM);
    PRINT_CAP(P2P);
    PRINT_CAP(BL_SIZE_GT_64K_SUPPORTED);
    PRINT_CAP(SUPPORTS_NONPIPELINED_BL);
    PRINT_CAP(SUPPORTS_PIPELINED_BL);
#ifdef NV2080_CTRL_CE_CAPS_CE_CC_SECURE
    PRINT_CAP(CC_SECURE);
#endif
#ifdef NV2080_CTRL_CE_CAPS_CE_DECOMP_SUPPORTED
    PRINT_CAP(DECOMP_SUPPORTED);
#endif
#ifdef NV2080_CTRL_CE_CAPS_CE_CC_WORK_SUBMIT
    PRINT_CAP(CC_WORK_SUBMIT);
#endif
#ifdef NV2080_CTRL_CE_CAPS_CE_SCRUB
    PRINT_CAP(SCRUB);
#endif
#undef PRINT_CAP
    putchar('\n');
}

static void print_inventory(const struct card_inventory *info)
{
    if (info->arch_status)
        printf("  architecture unavailable (%s)\n", rm_error(info->arch_status));
    else
        printf("  architecture=%#x implementation=%#x revision=%#x subrevision=%#x\n",
               info->arch.architecture, info->arch.implementation,
               info->arch.revision, info->arch.subRevision);
    print_classes(info->classes_status, info->classes, info->class_count);
    if (!info->classes_status) {
        bool advertised = false;
        for (NvU32 i = 0; i < info->class_count; ++i)
            advertised |= info->classes[i] == NV50_MEMORY_VIRTUAL;
        printf("  NV50_MEMORY_VIRTUAL (%04x) advertised=%s\n",
               NV50_MEMORY_VIRTUAL, advertised ? "yes" : "no");
    }
    if (info->engines_status) {
        printf("  engines unavailable (%s)\n", rm_error(info->engines_status));
        return;
    }
    printf("  engines[%u]\n", info->engine_count);
    for (NvU32 i = 0; i < info->engine_count; ++i) {
        const struct engine_inventory *engine = &info->engines[i];
        NvU32 type = engine->type;
        printf("    engine %#04x", type);
        if (NV2080_ENGINE_TYPE_IS_COPY(type))
            printf(" COPY%u", NV2080_ENGINE_TYPE_COPY_IDX(type));
        else if (NV2080_ENGINE_TYPE_IS_NVDEC(type))
            printf(" NVDEC%u%s", NV2080_ENGINE_TYPE_NVDEC_IDX(type),
                   type == NV2080_ENGINE_TYPE_BSP ? "/BSP" : "");
        else if (type == NV2080_ENGINE_TYPE_VP)
            printf(" VP");
        else if (type == NV2080_ENGINE_TYPE_PPP)
            printf(" PPP");
        print_classes(engine->classes_status, engine->classes, engine->class_count);
        bool copy = NV2080_ENGINE_TYPE_IS_COPY(type);
        if (!copy && !NV2080_ENGINE_TYPE_IS_NVDEC(type))
            continue;
        const char *name = copy ? "COPY" : "NVDEC";
        if (engine->caps_status) {
            printf("      %s caps unavailable (%s)\n", name, rm_error(engine->caps_status));
            continue;
        }
        const NvU8 *caps = copy ? engine->copy_caps : engine->caps;
        size_t size = copy ? sizeof engine->copy_caps : sizeof engine->caps;
        printf("      %s caps[%zu]", name, size);
        for (size_t j = 0; j < size; ++j)
            printf(" %02x", caps[j]);
        putchar('\n');
        if (copy)
            print_copy_flags(caps);
    }
}

static void print_memory(const struct card_inventory *info)
{
    if (info->memory_status) {
        printf("  memory unavailable (%s)\n", rm_error(info->memory_status));
        return;
    }
#if defined(NV2080_CTRL_FB_INFO_INDEX_IS_ZERO_FB) && defined(NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO)
    bool unified = info->is_zero_fb == 1 ||
                   info->ram_location == NV2080_CTRL_FB_INFO_RAM_LOCATION_SYS_SHARED;
    bool coherent = unified &&
                    info->coherence == NV2080_CTRL_FB_INFO_INDEX_COHERENCE_INFO_FULLY_COHERENT;
    printf("  memory: unified=%s fully_coherent=%s (IS_ZERO_FB=%u RAM_LOCATION=%#x COHERENCE=%#x)\n",
           unified ? "yes" : "no", coherent ? "yes" : "no",
           info->is_zero_fb, info->ram_location, info->coherence);
#else
    printf("  memory unavailable (%s)\n", rm_error(-ENOTSUP));
#endif
}

static void usage(const char *app)
{
    fprintf(stderr, "Usage: %s [--minor N]\n", app);
}

int32_t main(int32_t argc, char **argv)
{
    long minor = -1;
    for (int32_t i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--minor") && i + 1 < argc) {
            char *end;
            errno = 0;
            minor = strtol(argv[++i], &end, 0);
            if (errno || end == argv[i] || *end || minor < 0 || minor > UINT32_MAX) {
                usage(argv[0]);
                return 2;
            }
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    setvbuf(stdout, nullptr, _IOLBF, 0);
    struct utsname system;
    printf("nvdec-tracer");
    if (!uname(&system))
        printf(" | %s %s %s", system.sysname, system.release, system.machine);
    putchar('\n');
    printf("Build  project=%s open-gpu-doc=%s open-gpu-kernel-modules=%s\n",
           PROJECT_REVISION, GPU_DOC_REVISION, GPU_KERNEL_REVISION);

    int32_t ctl = open("/dev/nvidiactl", O_RDWR | O_CLOEXEC);
    if (ctl < 0) {
        printf("RM probe FAIL (%s)\n", strerror(errno));
        return 1;
    }
    nv_ioctl_rm_api_version_t version = { .cmd = NV_RM_API_VERSION_CMD_QUERY };
    int32_t rc = rm_ioctl(ctl, NV_ESC_CHECK_VERSION_STR, &version, sizeof version);
    if (rc) {
        printf("RM probe FAIL (%s)\n", rm_error(rc));
        close(ctl);
        return 1;
    }
    version.versionString[sizeof version.versionString - 1] = 0;
    if (!version.versionString[0]) {
        FILE *module_version = fopen("/sys/module/nvidia/version", "r");
        if (module_version) {
            if (fgets(version.versionString, sizeof version.versionString, module_version))
                version.versionString[strcspn(version.versionString, "\r\n")] = 0;
            fclose(module_version);
        }
    }
    uint32_t major = (uint32_t)strtoul(version.versionString, nullptr, 10);
    nv_ioctl_card_info_t cards[NV_MAX_DEVICES] = {0};
    rc = rm_ioctl(ctl, NV_ESC_CARD_INFO, cards, sizeof cards);
    close(ctl);
    if (rc) {
        printf("RM probe FAIL (%s)\n", rm_error(rc));
        return 1;
    }
    printf("driver=%s RM-version-reply=%u\n",
           major ? version.versionString : "unknown", version.reply);

    uint32_t found = 0, failures = 0;
    for (uint32_t i = 0; i < NV_MAX_DEVICES; ++i) {
        const nv_ioctl_card_info_t *card = &cards[i];
        if (!card->valid || (minor >= 0 && card->minor_number != (unsigned long)minor))
            continue;
        ++found;
        const nv_pci_info_t *pci = &card->pci_info;
        struct card_inventory info = {0};
        rc = major >= 470 ? card_probe(card, major, &info) : -ENOTSUP;
        if (rc) {
            printf("GPU %u %04x:%02x:%02x.%u [%04x:%04x] id=%08x inventory %s (%s)\n",
                   card->minor_number, pci->domain, pci->bus, pci->slot, pci->function,
                   pci->vendor_id, pci->device_id, card->gpu_id,
                   rc == -ENOTSUP ? "SKIP" : "FAIL", rm_error(rc));
            if (rc != -ENOTSUP)
                ++failures;
            continue;
        }
        char name[128] = "name unavailable";
        card_name(card, name, sizeof name);
        printf("GPU %u %04x:%02x:%02x.%u [%04x:%04x] id=%08x rm-instance=%u %s\n",
               card->minor_number, pci->domain, pci->bus, pci->slot, pci->function,
               pci->vendor_id, pci->device_id, card->gpu_id, info.instance, name);
        print_inventory(&info);
        print_memory(&info);
    }
    if (!found) {
        printf("No matching NVIDIA GPU\n");
        return 1;
    }
    return failures != 0;
}
