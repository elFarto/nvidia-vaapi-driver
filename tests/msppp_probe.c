/*
 * MSPPP hardware probe for GK104 on R470.
 *
 * Goal: prove the MSPPP engine (class 0x90b3) can consume a tile16x16
 * NV12 surface (the MSPDEC output format) and write a block-linear
 * surface, and discover the exact output layout.
 *
 * The method sequence mirrors nouveau nvc0_video_ppp.c:
 *   0x700 = (stride_out<<24)|(stride_out<<16)|codec
 *   0x704 = (stride_in<<24)|(stride_in<<16)|(dec_h<<8)|dec_w
 *   0x708..0x714 = four input addresses (256-byte units)
 *   0x718..0x724 = four output addresses (two resources x base/field1)
 *   0x734 = comm_seq, ppp_caps
 *   0x300 = execute
 * Strides are in macroblock (256-byte-per-MB-row) units.
 */
#include "rm/channel.h"
#include "rm/device.h"
#include "rm/memory.h"
#include "rm/profile.h"
#include "rm/transport.h"
#include "rm/video_classes.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <class/cl0000.h>
#include <class/cl0002.h>
#include <class/cl0040.h>
#include <class/cl0070.h>
#include <class/cl2080.h>
#include <class/clc06f.h>
#include <class/clca6f.h>
#include <classes/video/clc9b0.h>
#include <ctrl/ctrl906f.h>
#include <ctrl/ctrla06f/ctrla06fgpfifo.h>

#define ENGINE_PPP 0x20u /* NV2080_ENGINE_TYPE_PPP */

enum { FENCE_BYTES = 0x1000 };
enum { ERROR_NOTIFIER_BYTES = 0xb0 };

static uint32_t g_subch = 4;
#define SUBCH g_subch

#define PB_INC(subch, method, count) \
    ((1u << 29) | ((uint32_t)(count) << 16) | ((uint32_t)(subch) << 13) | \
     ((uint32_t)(method) >> 2))

#define SYS_NONCONTIGUOUS_CACHED() \
    (DRF_DEF(OS02, _FLAGS, _PHYSICALITY, _NONCONTIGUOUS) | \
     DRF_DEF(OS02, _FLAGS, _COHERENCY, _CACHED))

struct buffer {
    rm_memory *memory;
    rm_cpu_mapping cpu;
    rm_gpu_mapping gpu;
};

struct probe {
    rm_device *rm;
    nv_channel *channel;
    struct buffer fence;
    uint64_t fence_va;
};

static int32_t fail(const char *what, int32_t rc)
{
    fprintf(stderr, "FAIL %s: %s (0x%x)\n", what, rm_error_string(rc), rc);
    return rc;
}

static void dump_notifier(const struct probe *p, const char *label)
{
    if (!p->rm->error)
        return;
    const volatile uint32_t *err = p->rm->error->cpu.ptr;
    bool clean = true;
    for (uint32_t i = 0; i < 16; ++i)
        clean &= !err[i];
    if (clean) {
        printf("notifier[%s]: clean\n", label);
        return;
    }
    printf("notifier[%s]:", label);
    for (uint32_t i = 0; i < 16; ++i)
        printf(" %08x", err[i]);
    putchar('\n');
}

static int32_t wait_value(const volatile uint32_t *ptr, uint32_t expected, uint32_t seconds)
{
    const struct timespec interval = { .tv_nsec = 1000000 };
    for (uint32_t i = 0; i < seconds * 1000; ++i) {
        if (*ptr == expected)
            return 0;
        nanosleep(&interval, nullptr);
    }
    return -ETIMEDOUT;
}

static int32_t probe_submit(struct probe *p, const uint32_t *words, size_t count)
{
    return channel_submit(p->channel, words, count);
}

static int32_t buffer_alloc(struct buffer *b, rm_device *rm, enum rm_memory_kind kind,
                        uint64_t size, int32_t fd_mode, const NV_MEMORY_ALLOCATION_PARAMS *local,
                        rm_cpu_mapping *cpu_override, uint64_t *va)
{
    *b = (struct buffer){0};
    int32_t rc;
    if (kind == RM_MEMORY_KIND_LOCAL) {
        rm_memory *memory = calloc(1, sizeof *memory);
        if (!memory)
            return -ENOMEM;
        *memory = (rm_memory){
            .dev = rm,
            .kind = kind,
            .size = size,
            .refs = 1,
        };
        rc = rm_object_alloc(rm, nullptr, NV01_MEMORY_LOCAL_USER, (void *)local, 0, &memory->object);
        if (rc) {
            free(memory);
            return rc;
        }
        b->memory = memory;
    } else {
        uint32_t flags = RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_MAP_REQUIRED;
        if (fd_mode == 1)
            flags |= RM_MEMORY_CACHED;
        else
            flags |= RM_MEMORY_WRITE_COMBINE;
        rc = rm_memory_alloc(rm, kind, size, 0, flags, &b->memory);
        if (rc)
            return rc;
    }
    rm_cpu_mapping mapping = {0};
    rc = rm_memory_cpu_map(b->memory, 0, size, &mapping);
    if (rc)
        return rc;
    b->cpu = mapping;
    if (cpu_override)
        *cpu_override = mapping;
    rc = rm_memory_gpu_map(rm, (rm_region){ .memory = b->memory, .offset = 0, .size = size },
                           RM_GPU_MAP_4KB | RM_GPU_MAP_COHERENT, &b->gpu);
    if (rc)
        return rc;
    if (va)
        *va = b->gpu.va;
    return 0;
}

static void buffer_free(struct buffer *b)
{
    if (!b->memory)
        return;
    if (b->gpu.va)
        rm_memory_gpu_unmap(b->memory->dev, &b->gpu);
    if (b->cpu.base)
        rm_memory_cpu_unmap(b->memory, &b->cpu);
    rm_memory_unref(b->memory);
    *b = (struct buffer){0};
}

struct geometry {
    uint32_t width, height;
    uint32_t mb_w, mb_h, y2, cbcr, cbcr2; /* 256-byte units */
    size_t in_bytes, y_bytes, cbcr_bytes;
};

static void geom_init(struct geometry *g, uint32_t width, uint32_t height)
{
    g->width = width;
    g->height = height;
    g->mb_w = (width + 15) / 16;
    g->mb_h = (height + 15) / 16;
    g->y2 = ((height + 31) / 32) * g->mb_w;      /* nouveau_vp3: mb_half(h)*mb(w) */
    g->cbcr = 2 * g->y2;
    g->cbcr2 = g->cbcr + g->mb_w * (((height + 63) & ~63u) >> 6);
    g->in_bytes = (size_t)(2 * (g->cbcr2 - g->cbcr) + g->cbcr) << 8;
    g->y_bytes = (size_t)g->y2 << 8;             /* one Y field */
    g->cbcr_bytes = (size_t)(g->cbcr2 - g->cbcr) << 8;
}

/* Unique value for each tile's pixel, with even and odd fields opposite. */
static void fill_input(uint8_t *buf, const struct geometry *g, bool uniq)
{
    size_t y_field = g->y2 << 8;          /* bytes per Y field */
    size_t c_field = (size_t)(g->cbcr2 - g->cbcr) << 8;
    uint32_t mb_w = g->mb_w, mb_rows = (g->height + 31) / 32;
    memset(buf, 0xcc, g->in_bytes);
    for (uint32_t field = 0; field < 2; ++field) {
        uint8_t *y = buf + field * y_field;
        for (uint32_t row = 0; row < mb_rows; ++row)
            for (uint32_t col = 0; col < mb_w; ++col) {
                uint8_t *tmp = y + (row * mb_w + col) * 256;
                for (uint32_t cell = 0; cell < 256; cell++) {
                    tmp[cell] = field == 0 ? cell : 255 - cell;
                }
            }
    }
    uint8_t *uv_even = buf + g->cbcr * 256;
    uint8_t *uv_odd = uv_even + c_field;
    if (uniq) {
        /* Same per-tile scheme as the Y fields, so every chroma tile is
         * uniquely identifiable in the output (c tiles = c_field / 256). */
        uint32_t n = 0;
        for (uint32_t row = 0; row < c_field / 256 / mb_w; ++row)
            for (uint32_t col = 0; col < mb_w; ++col, ++n)
                memset(uv_even + n * 256, (uint8_t)((n % 255) + 1), 256);
        n = 0;
        for (uint32_t row = 0; row < c_field / 256 / mb_w; ++row)
            for (uint32_t col = 0; col < mb_w; ++col, ++n)
                memset(uv_odd + n * 256,
                       (uint8_t)(((n + 128) % 255) + 1), 256);
    } else {
        memset(uv_even, 0xe0, c_field);
        memset(uv_odd, 0xd0, c_field);
    }
}

struct options {
    bool sysmem_in;
    uint32_t execute;
    bool semaphore;
    bool watchdog;
    uint32_t codec;      /* low 12 bits of method 0x700 */
    uint32_t caps;       /* ppp_caps at 0x734 */
    const char *dump;
    uint32_t width, height;
    uint32_t out_format; /* OS32 _FORMAT: 0=pitch, 1=swizzled, 2=block-linear */
    bool sysmem_out;     /* allocate destinations in system memory */
    uint32_t stride_out; /* overrides the 0x700 stride_out field; 0 = mb_w */
    uint32_t decw;       /* overrides the 0x704 dec_w byte; 0 = mb_w */
    uint32_t low700;     /* overrides the 0x700 low 12 bits (codec); 0 = codec */
    bool uniq;           /* give odd-field Y tiles unique values too;
                            chroma tiles get the same per-tile scheme */
    const char *nv12out; /* write one NV12-ordered file: Y (both fields)
                            followed by CbCr (both fields) */
    uint32_t minor;
    bool minor_set;
    uint32_t app;
    struct { uint32_t method, value; } init_extra[16];
    uint32_t init_extra_count;
    struct { uint32_t method, value; } extra[16];
    uint32_t extra_count;
};

static int32_t run(struct probe *p, const struct options *opt)
{
    struct geometry g;
    geom_init(&g, opt->width, opt->height);
    printf("geometry %ux%u: mb %ux%u, y2=0x%x cbcr=0x%x cbcr2=0x%x (units), input=0x%zx y_field=0x%zx cbcr_field=0x%zx\n",
           g.width, g.height, g.mb_w, g.mb_h, g.y2, g.cbcr, g.cbcr2, g.in_bytes, g.y_bytes, g.cbcr_bytes);

    rm_device *rm = p->rm;
    struct buffer in = {0}, y = {0}, c = {0};
    uint64_t in_va = 0, y_va = 0, c_va = 0;
    int32_t rc = 0;

    /* ---- input surface ---- */
    if (opt->sysmem_in) {
        rc = buffer_alloc(&in, rm, RM_MEMORY_KIND_SYSTEM, g.in_bytes, 1, nullptr, nullptr, &in_va);
        if (rc)
            return fail("sysmem input alloc", rc);
    } else {
        NV_MEMORY_ALLOCATION_PARAMS params = {
            .owner = 0x70757368u,
            .type = NVOS32_TYPE_IMAGE,
            .flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE | NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED |
                     NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED,
            .attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB),
            .size = g.in_bytes,
            .alignment = 0x100,
        };
        rc = buffer_alloc(&in, rm, RM_MEMORY_KIND_LOCAL, g.in_bytes, 0, &params, nullptr, &in_va);
        if (rc)
            return fail("vram input alloc", rc);
    }
    fill_input(in.cpu.ptr, &g, opt->uniq);
    printf("input va=0x%lx (%s)\n", (unsigned long)in_va, opt->sysmem_in ? "sysmem" : "vram");

    /* ---- output surfaces ---- */
    uint32_t fmt = opt->out_format == 1 ? DRF_DEF(OS32, _ATTR, _FORMAT, _SWIZZLED) :
                   opt->out_format == 2 ? DRF_DEF(OS32, _ATTR, _FORMAT, _BLOCK_LINEAR) :
                   DRF_DEF(OS32, _ATTR, _FORMAT, _PITCH);
    struct buffer *outputs[2] = { &y, &c };
    uint64_t *vas[2] = { &y_va, &c_va };
    size_t sizes[2] = { g.y_bytes * 2, g.cbcr_bytes * 2 };
    for (int32_t i = 0; i < 2; ++i) {
        struct buffer *out = outputs[i];
        if (opt->sysmem_out) {
            rc = buffer_alloc(out, rm, RM_MEMORY_KIND_SYSTEM, sizes[i], 1, nullptr, nullptr, vas[i]);
            if (rc)
                return fail(i ? "sysmem cbcr alloc" : "sysmem y alloc", rc);
        } else {
            NV_MEMORY_ALLOCATION_PARAMS params = {
                .owner = 0xf00,
                .type = NVOS32_TYPE_IMAGE,
                .flags = NVOS32_ALLOC_FLAGS_ALIGNMENT_FORCE | NVOS32_ALLOC_FLAGS_MEMORY_HANDLE_PROVIDED |
                         NVOS32_ALLOC_FLAGS_MAP_NOT_REQUIRED,
                .attr = DRF_DEF(OS32, _ATTR, _PAGE_SIZE, _4KB) | fmt |
                        DRF_DEF(OS32, _ATTR, _COHERENCY, _WRITE_COMBINE),
                .size = sizes[i],
                .alignment = 0x100,
            };
            rc = buffer_alloc(out, rm, RM_MEMORY_KIND_LOCAL, sizes[i], 0, &params, nullptr, vas[i]);
            if (rc)
                return fail(i ? "cbcr alloc" : "y alloc", rc);
        }
        memset(out->cpu.ptr, 0xcc, sizes[i]);
    }
    printf("Y  va=0x%lx size=0x%zx fmt=%u %s\nC  va=0x%lx size=0x%zx fmt=%u %s\n",
           (unsigned long)y_va, g.y_bytes * 2, opt->out_format,
           opt->sysmem_out ? "sysmem" : "vram",
           (unsigned long)c_va, g.cbcr_bytes * 2, opt->out_format,
           opt->sysmem_out ? "sysmem" : "vram");

    /* ---- the MSPPP submission ---- */
    uint32_t seq = 1;
    uint64_t sem_va = p->fence_va + 0x100;
    size_t n = 0;
    uint32_t stride_out = opt->stride_out ? opt->stride_out : g.mb_w;
    uint32_t dec_w = opt->decw ? opt->decw : g.mb_w;
    uint32_t low700 = opt->low700 ? opt->low700 : opt->codec;
    uint32_t pb[64];
    pb[n++] = PB_INC(SUBCH, 0x700, 1);
    pb[n++] = (stride_out << 24) | (stride_out << 16) | low700;
    pb[n++] = PB_INC(SUBCH, 0x704, 1);
    pb[n++] = (g.mb_w << 24) | (g.mb_w << 16) | (((g.height + 15) / 16) << 8) | dec_w;
    pb[n++] = PB_INC(SUBCH, 0x708, 4);
    pb[n++] = (uint32_t)(in_va >> 8);
    pb[n++] = (uint32_t)((in_va + ((uint64_t)g.y2 << 8)) >> 8);
    pb[n++] = (uint32_t)((in_va + ((uint64_t)g.cbcr << 8)) >> 8);
    pb[n++] = (uint32_t)((in_va + ((uint64_t)g.cbcr2 << 8)) >> 8);
    pb[n++] = PB_INC(SUBCH, 0x718, 4);
    pb[n++] = (uint32_t)(y_va >> 8);
    pb[n++] = (uint32_t)((y_va + g.y_bytes) >> 8);
    pb[n++] = (uint32_t)(c_va >> 8);
    pb[n++] = (uint32_t)((c_va + g.cbcr_bytes) >> 8);
    pb[n++] = PB_INC(SUBCH, 0x734, 2);
    pb[n++] = seq;
    pb[n++] = opt->caps;
    if (opt->semaphore) {
        pb[n++] = PB_INC(SUBCH, NVC9B0_SEMAPHORE_A, 3);
        pb[n++] = (uint32_t)(sem_va >> 32);
        pb[n++] = (uint32_t)sem_va;
        pb[n++] = seq;
    }
    for (uint32_t i = 0; i < opt->extra_count; ++i) {
        pb[n++] = PB_INC(SUBCH, opt->extra[i].method, 1);
        pb[n++] = opt->extra[i].value;
    }
    pb[n++] = PB_INC(SUBCH, NVC9B0_EXECUTE, 1);
    pb[n++] = opt->execute;

    printf("submitting %zu words: codec=0x%x caps=0x%x execute=%u sem=%d\n",
           n, opt->codec & 0xfff, opt->caps, opt->execute, opt->semaphore);
    rc = probe_submit(p, pb, n);
    if (rc)
        return fail("submit", rc);

    const volatile uint32_t *fence = p->fence.cpu.ptr;
    if (opt->semaphore) {
        rc = wait_value((const volatile uint32_t *)((const char *)fence + 0x100), seq, 1);
        if (rc) {
            printf("TIMEOUT waiting for semaphore\n");
            dump_notifier(p, "msppp-timeout");
            uint32_t health[] = {
                PB_INC(0, NVC06F_SEMAPHOREA, 4), (uint32_t)(p->fence_va >> 32), (uint32_t)p->fence_va, 2,
                DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _RELEASE) |
                DRF_DEF(C06F, _SEMAPHORED, _RELEASE_SIZE, _4BYTE) |
                DRF_DEF(C06F, _SEMAPHORED, _RELEASE_WFI, _DIS),
            };
            probe_submit(p, health, sizeof health / sizeof *health);
            int32_t hrc = wait_value(fence, 2, 1);
            printf("channel health after timeout: %s\n", hrc ? "DEAD-or-STUCK" : "alive");
        } else {
            printf("semaphore released after execute=%u\n", opt->execute);
        }
    } else {
        usleep(200000);
    }

    if (opt->nv12out) {
        /* One NV12-ordered buffer: luma resource (even field then odd
         * field) followed by the CbCr resource (even then odd field),
         * each plane exactly as the engine wrote it. */
        FILE *f = fopen(opt->nv12out, "wb");
        if (!f)
            return fail("nv12out open", errno);
        fwrite(y.cpu.ptr, 1, g.y_bytes * 2, f);
        fwrite(c.cpu.ptr, 1, g.cbcr_bytes * 2, f);
        fclose(f);
        printf("wrote %s: Y %zu bytes (even+odd field) + CbCr %zu bytes (even+odd field)\n", opt->nv12out, g.y_bytes * 2, g.cbcr_bytes * 2);
    }

    if (opt->dump) {
        char path[256];

        snprintf(path, sizeof path, "%s.in.y", opt->dump);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(in.cpu.ptr, 1, (g.y2 << 8) * 2, f); fclose(f); }

        snprintf(path, sizeof path, "%s.y", opt->dump);
        f = fopen(path, "wb");
        if (f) { fwrite(y.cpu.ptr, 1, g.y_bytes * 2, f); fclose(f); }
        snprintf(path, sizeof path, "%s.cbcr", opt->dump);
        f = fopen(path, "wb");
        if (f) { fwrite(c.cpu.ptr, 1, g.cbcr_bytes * 2, f); fclose(f); }
        printf("dumped outputs to %s.y / %s.cbcr\n", opt->dump, opt->dump);
    }

    buffer_free(&y);
    buffer_free(&c);
    buffer_free(&in);
    return 0;
}

static int32_t parse_options(struct options *opt, int32_t argc, char **argv)
{
    for (int32_t i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (!strcmp(a, "--sysmem-in"))
            opt->sysmem_in = true;
        else if (!strcmp(a, "--vram-in"))
            opt->sysmem_in = false;
        else if (!strcmp(a, "--execute") && i + 1 < argc)
            opt->execute = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--nosemaphore"))
            opt->semaphore = false;
        else if (!strcmp(a, "--nowatchdog"))
            opt->watchdog = false;
        else if (!strcmp(a, "--subch") && i + 1 < argc)
            g_subch = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--codec") && i + 1 < argc) {
            const char *v = argv[++i];
            opt->codec = !strcmp(v, "vc1") ? 0x1412 : !strcmp(v, "mpeg2") ? 0x1411 : 0x1413;
        } else if (!strcmp(a, "--caps") && i + 1 < argc)
            opt->caps = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--out-format") && i + 1 < argc)
            opt->out_format = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--sysmem-out"))
            opt->sysmem_out = true;
        else if (!strcmp(a, "--stride-out") && i + 1 < argc)
            opt->stride_out = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--decw") && i + 1 < argc)
            opt->decw = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--low700") && i + 1 < argc)
            opt->low700 = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--uniq"))
            opt->uniq = true;
        else if (!strcmp(a, "--nv12out") && i + 1 < argc)
            opt->nv12out = argv[++i];
        else if (!strcmp(a, "--dump") && i + 1 < argc)
            opt->dump = argv[++i];
        else if (!strcmp(a, "--minor") && i + 1 < argc) {
            opt->minor = strtoul(argv[++i], nullptr, 0);
            opt->minor_set = true;
        } else if (!strcmp(a, "--app") && i + 1 < argc)
            opt->app = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--init-method") && i + 2 < argc) {
            if (opt->init_extra_count >= sizeof opt->init_extra / sizeof *opt->init_extra) {
                fprintf(stderr, "too many --init-method entries\n");
                return -E2BIG;
            }
            opt->init_extra[opt->init_extra_count++] = (typeof(*opt->init_extra)){
                .method = strtoul(argv[++i], nullptr, 0),
                .value = strtoul(argv[++i], nullptr, 0),
            };
        } else if (!strcmp(a, "--method") && i + 2 < argc) {
            if (opt->extra_count >= sizeof opt->extra / sizeof *opt->extra) {
                fprintf(stderr, "too many --method entries\n");
                return -E2BIG;
            }
            opt->extra[opt->extra_count++] = (typeof(*opt->extra)){
                .method = strtoul(argv[++i], nullptr, 0),
                .value = strtoul(argv[++i], nullptr, 0),
            };
        } else if (!strcmp(a, "--width") && i + 1 < argc)
            opt->width = strtoul(argv[++i], nullptr, 0);
        else if (!strcmp(a, "--height") && i + 1 < argc)
            opt->height = strtoul(argv[++i], nullptr, 0);
        else {
            fprintf(stderr, "unknown option %s\n", a);
            return -EINVAL;
        }
    }
    return 0;
}

int32_t main(int32_t argc, char **argv)
{
    struct options opt = {
        .execute = 1, .semaphore = true, .watchdog = true, .codec = 0x1413, .caps = 0x10,
        .width = 640, .height = 360, .out_format = 2, .app = 3,
    };
    int32_t rc = parse_options(&opt, argc, argv);
    if (rc)
        return rc == -EINVAL ? 2 : 1;

    rm_inventory inventory = {0};
    rc = rm_query_cards(&inventory);
    if (rc)
        return fail("discover", rc);
    if (inventory.driver.major != 470) {
        fprintf(stderr, "this probe targets the R470 A06F/MSPPP path only\n");
        return 2;
    }
    const rm_card_info *card = nullptr;
    for (size_t i = 0; i < inventory.count; ++i) {
        if (!opt.minor_set || inventory.cards[i].minor_number == opt.minor) {
            card = &inventory.cards[i];
            break;
        }
    }
    if (!card) {
        fprintf(stderr, "no matching GPU card\n");
        return ENODEV;
    }
    printf("driver=%s gpu_id=0x%x minor=%u%s%s\n", inventory.driver.string,
           card->gpu_id, card->minor_number, card->name[0] ? " name=" : "", card->name);
    rm_device *dev = nullptr;
    rc = rm_open(&dev, &inventory, card);
    if (rc)
        return fail("rm_open", rc);

    if (dev->profile.presentation_class != GF100_MSPPP || dev->profile.presentation_engine != ENGINE_PPP) {
        fprintf(stderr, "MSPPP class 0x90b3 unavailable on PPP\n");
        rm_close(dev);
        return 1;
    }

    struct probe p = { .rm = dev };
    nv_channel_desc desc = { .engine_type = ENGINE_PPP };
    rc = channel_create(&p.channel, dev, &desc);
    if (rc) {
        rm_close(dev);
        return fail("create A06F channel", rc);
    }
    rc = buffer_alloc(&p.fence, dev, RM_MEMORY_KIND_SYSTEM, FENCE_BYTES, 1, nullptr, nullptr, &p.fence_va);
    if (rc) {
        channel_destroy(p.channel);
        rm_close(dev);
        return fail("alloc fence", rc);
    }
    memset(p.fence.cpu.ptr, 0, FENCE_BYTES);

    /* host semaphore so we know the channel itself is alive */
    uint32_t host[] = {
        PB_INC(0, NVC06F_SEMAPHOREA, 4), (uint32_t)(p.fence_va >> 32), (uint32_t)p.fence_va, 1,
        DRF_DEF(C06F, _SEMAPHORED, _OPERATION, _RELEASE) |
        DRF_DEF(C06F, _SEMAPHORED, _RELEASE_SIZE, _4BYTE) |
        DRF_DEF(C06F, _SEMAPHORED, _RELEASE_WFI, _DIS),
    };
    rc = probe_submit(&p, host, sizeof host / sizeof *host);
    if (rc)
        return fail("submit host semaphore", rc);
    const volatile uint32_t *fence = p.fence.cpu.ptr;
    rc = wait_value(fence, 1, 3);
    if (rc) {
        printf("host semaphore timeout; error notifier:");
        const uint32_t *err = dev->error ? dev->error->cpu.ptr : nullptr;
        for (uint32_t i = 0; i < 8; ++i)
            printf(" %08x", err ? err[i] : 0);
        putchar('\n');
        return 1;
    }
    printf("A06F channel on engine 0x20 alive\n");
    dump_notifier(&p, "after-host-sem");

    /* ---- MSPPP object ---- */
    rm_object msppp = {0};
    rc = rm_object_alloc(dev, &p.channel->object, GF100_MSPPP, nullptr, 0, &msppp);
    if (rc)
        return fail("alloc MSPPP 0x90b3 (nullptr params)", rc);
    printf("MSPPP allocated as child of channel (handle 0x%x)\n", msppp.handle);

    NV906F_CTRL_GET_CLASS_ENGINEID_PARAMS engine_id = { .hObject = msppp.handle };
    rc = rm_object_control(&p.channel->object, NV906F_CTRL_GET_CLASS_ENGINEID,
                           &engine_id, sizeof engine_id);
    if (rc)
        return fail("get MSPPP class engine id", rc);
    printf("MSPPP classEngineID = 0x%x\n", engine_id.classEngineID);

    /* bind the engine to the channel */
    uint32_t bind_pb[64];
    size_t bind_n = 0;
    bind_pb[bind_n++] = PB_INC(SUBCH, NVCA6F_SET_OBJECT, 1);
    bind_pb[bind_n++] = engine_id.classEngineID;
    bind_pb[bind_n++] = PB_INC(SUBCH, NVC9B0_SET_APPLICATION_ID, 1);
    bind_pb[bind_n++] = opt.app;
    if (opt.watchdog) {
        bind_pb[bind_n++] = PB_INC(SUBCH, NVC9B0_SET_WATCHDOG_TIMER, 1);
        bind_pb[bind_n++] = 0x0effffff;
    }
    for (uint32_t i = 0; i < opt.init_extra_count; ++i) {
        bind_pb[bind_n++] = PB_INC(SUBCH, opt.init_extra[i].method, 1);
        bind_pb[bind_n++] = opt.init_extra[i].value;
    }
    rc = probe_submit(&p, bind_pb, bind_n);
    if (rc)
        return fail("submit bind", rc);
    usleep(50000);
    dump_notifier(&p, opt.watchdog ? "after-bind+watchdog" : "after-bind");

    rc = run(&p, &opt);

    rm_object_free(&msppp);
    buffer_free(&p.fence);
    channel_destroy(p.channel);
    rm_close(dev);
    return rc;
}
