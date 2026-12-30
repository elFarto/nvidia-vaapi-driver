#define _GNU_SOURCE
#include "submission.h"
#include "rm_layout.h"
#include <class/cla06f.h>
#include <stdint.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/syscall.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>
#include "rm_channel_580.h"
#include <class/cl0080.h>
#include <class/cla06c.h>
#include <class/clc06f.h>
#include <class/clca6f.h>
#include "nvdec_classes.h"
#include <classes/video/clc9b0.h>
#include <classes/video/nvdec_drv.h>

enum { MAX_MAPS = 1024, MAX_CHANNELS = 32, MAX_ENTRIES = 4096, MAX_WORDS = 8192,
       MAX_SETUP = 0x4700, MAX_CAPTURES = 256 };

struct cpu_map {
    uint32_t client, memory;
    int32_t pending_fd;
    uintptr_t ptr, base;
    uint64_t offset, length, delta;
};
struct gpu_map {
    uint32_t client, memory;
    uint64_t va, offset, length;
};
struct picture_methods {
    uint64_t setup, next, stream, cdf;
    uint32_t codec;
};
struct fifo {
    uint32_t client, channel, decoder, cls, entries, userd, put, instance;
    uint64_t ring, userd_offset;
    uint64_t seen[MAX_ENTRIES];
    struct picture_methods subchannel[8];
};
static struct cpu_map cpu[MAX_MAPS];
static struct gpu_map gpu[MAX_MAPS];
static struct fifo fifos[MAX_CHANNELS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t captures, renders;
static atomic_bool split_video;


static uint32_t word(const uint8_t *buf, size_t offset)
{
    uint32_t v;
    memcpy(&v, buf + offset, sizeof v);
    return v;
}

static uint64_t quad(const uint8_t *buf, size_t offset)
{
    uint64_t v;
    memcpy(&v, buf + offset, sizeof v);
    return v;
}

static void remember_cpu(uint32_t client, uint32_t memory, int32_t fd,
                         uint64_t offset, uint64_t length, uint64_t delta)
{
    for (uint32_t i = 0; i < MAX_MAPS; ++i)
        if (!cpu[i].length) {
            cpu[i] = (struct cpu_map){ .client = client, .memory = memory, .pending_fd = fd,
                                      .offset = offset, .length = length, .delta = delta };
            return;
        }
}

/* RM handles are local to a client. Follow the actual FIFO parent,
 * which can be a device or a channel group belonging to that device. */
struct device_owner {
    uint32_t client, handle, instance;
};
static struct device_owner owners[MAX_MAPS];

static uint32_t device_instance(uint32_t client, uint32_t handle)
{
    for (uint32_t i = 0; i < MAX_MAPS; ++i)
        if (owners[i].client == client && owners[i].handle == handle)
            return owners[i].instance;
    return UINT32_MAX;
}

static void remember_owner(uint32_t client, uint32_t handle, uint32_t instance)
{
    for (uint32_t i = 0; i < MAX_MAPS; ++i)
        if (!owners[i].client) {
            owners[i] = (struct device_owner){ client, handle, instance };
            break;
        }
}

static void forget_object(uint32_t client, uint32_t handle)
{
    bool root = client == handle;
    for (uint32_t i = 0; i < MAX_MAPS; ++i) {
        if (owners[i].client == client && (root || owners[i].handle == handle))
            owners[i].client = 0;
        if (cpu[i].client == client && (root || cpu[i].memory == handle))
            cpu[i].length = 0;
        if (gpu[i].client == client && (root || gpu[i].memory == handle))
            gpu[i].length = 0;
    }
    for (uint32_t i = 0; i < MAX_CHANNELS; ++i)
        if (fifos[i].client == client) {
            if (root || fifos[i].channel == handle)
                fifos[i].entries = 0;
            if (fifos[i].decoder == handle)
                fifos[i].decoder = 0;
        }
}

_Static_assert(offsetof(NvA06FControl, GPPut) == offsetof(Nvca6fControl, GPPut),
               "Kepler and newer channels share GPPut");

const char *video_class_name(uint32_t cls)
{
    switch (cls) {
    case GK104_MSVLD: return "MSVLD";
    case GK104_MSPDEC: return "MSPDEC";
    case GF100_MSPPP: return "MSPPP";
    default: return decoder_class(cls) ? "NVDEC" : "";
    }
}

static void attach_engine(uint32_t client, uint32_t channel, uint32_t handle, uint32_t cls)
{
    if (!*video_class_name(cls))
        return;
    for (uint32_t i = 0; i < MAX_CHANNELS; ++i)
        if (fifos[i].entries && fifos[i].client == client && fifos[i].channel == channel) {
            fifos[i].decoder = handle;
            fifos[i].cls = cls;
            if (!decoder_class(cls))
                split_video = true;
            break;
        }
}

void submission_ioctl(uint32_t branch, uint32_t nr, const uint8_t *out, size_t size,
                      const uint8_t *params, size_t params_size)
{
    if (size < 16)
        return;
    uint32_t client = word(out, 0);
    struct alloc_layout alloc = alloc_layout(size, branch);
    uint32_t map_va = dma_map_va(size), unmap_status = dma_unmap_status(size);
    pthread_mutex_lock(&lock);
    if (nr == 0x2b && alloc.status && !word(out, alloc.status)) {
        uint32_t cls = word(out, 12), handle = word(out, 8);
        if (cls == NV01_DEVICE_0 &&
            params_size >= offsetof(NV0080_ALLOC_PARAMETERS, deviceId) + 4) {
            remember_owner(client, handle, word(params, offsetof(NV0080_ALLOC_PARAMETERS, deviceId)));
        } else if (cls == KEPLER_CHANNEL_GROUP_A) {
            remember_owner(client, handle, device_instance(client, word(out, 4)));
        } else if ((cls & 0xff) == 0x6f &&
                   params_size >= offsetof(NV_CHANNEL_ALLOC_PARAMS, gpFifoEntries) + 4) {
            uint32_t entries = word(params, offsetof(NV_CHANNEL_ALLOC_PARAMS, gpFifoEntries));
            for (uint32_t i = 0; entries && entries <= MAX_ENTRIES && i < MAX_CHANNELS; ++i)
                if (!fifos[i].entries) {
                    fifos[i] = (struct fifo){ .client = client, .channel = handle, .entries = entries,
                        .instance = device_instance(client, word(out, 4)),
                        .ring = quad(params, offsetof(NV_CHANNEL_ALLOC_PARAMS, gpFifoOffset)) };
                    uint32_t declared = alloc.params_size ? word(out, alloc.params_size) : 0;
                    /* Older channels share the pre-R610 USERD prefix. */
                    bool old = (branch && branch < 580) || rm_channel_uses_580(branch, declared);
                    size_t memory = old ? offsetof(struct rm_channel_580, hUserdMemory) :
                                          offsetof(NV_CHANNEL_ALLOC_PARAMS, hUserdMemory);
                    size_t offset = old ? offsetof(struct rm_channel_580, userdOffset) :
                                          offsetof(NV_CHANNEL_ALLOC_PARAMS, userdOffset);
                    if (cls == KEPLER_CHANNEL_GPFIFO_A)
                        fifos[i].userd = handle;
                    else if (params_size >= offset + 8) {
                        fifos[i].userd = word(params, memory);
                        fifos[i].userd_offset = quad(params, offset);
                    }
                    if (cls == PASCAL_CHANNEL_GPFIFO_A && !fifos[i].userd)
                        fifos[i].userd = handle;
                    for (uint32_t j = 0; j < 8; ++j)
                        fifos[i].subchannel[j].codec = UINT32_MAX;
                    break;
                }
        } else {
            attach_engine(client, word(out, 4), handle, cls);
        }
    } else if (nr == 0x2a && size >= 32 && !word(out, 28) &&
               word(out, 8) == 0x906f0101 && params_size >= 16) {
        /* R470 queries the bound object's handle, class, hardware class
         * and engine on each channel. This also identifies indirect binds. */
        attach_engine(client, word(out, 4), word(params, 0), word(params, 8));
    } else if (nr == 0x27 && size >= 52 && !word(out, 40) && quad(out, 32) != UINT64_MAX) {
        remember_cpu(client, word(out, 8), (int32_t)word(out, 48), 0, quad(out, 32) + 1, 0);
    } else if (nr == 0x4e && size >= 52 && !word(out, 40)) {
        long page = sysconf(_SC_PAGESIZE);
        if (page > 0)
            remember_cpu(client, word(out, 8), (int32_t)word(out, 48), quad(out, 16),
                         quad(out, 24), quad(out, 32) % (unsigned long)page);
    } else if (nr == 0x57 && map_va && !word(out, map_va + 8)) {
        for (uint32_t i = 0; i < MAX_MAPS; ++i)
            if (!gpu[i].length) {
                gpu[i] = (struct gpu_map){ client, word(out, 12), quad(out, map_va),
                                          quad(out, 16), quad(out, 24) };
                break;
            }
    } else if (nr == 0x58 && unmap_status && !word(out, unmap_status)) {
        for (uint32_t i = 0; i < MAX_MAPS; ++i)
            if (gpu[i].client == client && gpu[i].va == quad(out, 24))
                gpu[i].length = 0;
    } else if (nr == 0x29 && !word(out, 12)) {
        forget_object(client, word(out, 8));
    }
    pthread_mutex_unlock(&lock);
}

void submission_mmap(int32_t fd, void *addr, size_t length)
{
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < MAX_MAPS; ++i) {
        struct cpu_map *m = &cpu[i];
        if (m->length && !m->ptr && m->pending_fd == fd && m->delta < length) {
            m->base = (uintptr_t)addr;
            m->ptr = m->base + m->delta;
            if (m->length > length - m->delta)
                m->length = length - m->delta;
        }
    }
    pthread_mutex_unlock(&lock);
}

void submission_close(int32_t fd)
{
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < MAX_MAPS; ++i)
        if (!cpu[i].ptr && cpu[i].pending_fd == fd)
            cpu[i].length = 0;
    pthread_mutex_unlock(&lock);
}

void submission_unmap(const void *addr, size_t length)
{
    uintptr_t first = (uintptr_t)addr;
    pthread_mutex_lock(&lock);
    for (uint32_t i = 0; i < MAX_MAPS; ++i)
        if (cpu[i].ptr && ((cpu[i].base >= first && cpu[i].base - first < length) ||
            (first >= cpu[i].ptr && first - cpu[i].ptr < cpu[i].length)))
            cpu[i].length = 0;
    pthread_mutex_unlock(&lock);
}

/* Some NVIDIA mappings are readable by the client but cannot be pinned
 * by process_vm_readv. A pipe write copies from userspace without pinning
 * and still reports EFAULT if the mapping disappeared. Only use this for
 * bounded reads of tracked RM mappings, never arbitrary ioctl pointers. */
static size_t read_mapping(void *out, uintptr_t ptr, size_t len, const char **method)
{
    struct iovec local = { out, len }, remote = { (void *)ptr, len };
    ssize_t got = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    size_t done = got > 0 ? (size_t)got : 0;
    *method = "process_vm_readv";
    if (done == len || (got < 0 && errno != EFAULT && errno != EPERM))
        return done;

    int32_t fd[2];
    *method = "pipe";
    if (pipe2(fd, O_CLOEXEC | O_NONBLOCK))
        return done;
    while (done < len) {
        size_t n = len - done < PIPE_BUF ? len - done : PIPE_BUF;
        ssize_t sent = syscall(SYS_write, fd[1], (const void *)(ptr + done), n);
        if (sent <= 0)
            break;
        ssize_t copied = syscall(SYS_read, fd[0], (uint8_t *)out + done, sent);
        if (copied <= 0)
            break;
        done += copied;
        if (copied != sent)
            break;
    }
    /* The interposed close() would take the submission lock again. */
    syscall(SYS_close, fd[0]);
    syscall(SYS_close, fd[1]);
    return done;
}

static size_t read_va(uint32_t client, uint64_t va, void *out, size_t len, const char **method)
{
    *method = "no-gpu-map";
    for (uint32_t i = 0; i < MAX_MAPS; ++i) {
        const struct gpu_map *g = &gpu[i];
        if (g->client != client || va < g->va || va - g->va >= g->length)
            continue;
        *method = "no-cpu-map";
        uint64_t offset = g->offset + (va - g->va);
        for (uint32_t j = 0; j < MAX_MAPS; ++j) {
            const struct cpu_map *c = &cpu[j];
            if (c->client != client || c->memory != g->memory || !c->ptr ||
                offset < c->offset || offset - c->offset >= c->length)
                continue;
            uint64_t delta = offset - c->offset;
            size_t count = len;
            if (count > c->length - delta)
                count = c->length - delta;
            if (count > g->length - (va - g->va))
                count = g->length - (va - g->va);
            size_t got = read_mapping(out, c->ptr + delta, count, method);
            if (got)
                return got;
        }
    }
    return 0;
}

static bool read_put(const struct fifo *fifo, uint32_t *put)
{
    if (!fifo->userd || fifo->userd_offset > UINT64_MAX - offsetof(Nvca6fControl, GPPut))
        return false;
    uint64_t offset = fifo->userd_offset + offsetof(Nvca6fControl, GPPut);
    for (uint32_t i = 0; i < MAX_MAPS; ++i) {
        const struct cpu_map *map = &cpu[i];
        if (map->client != fifo->client || map->memory != fifo->userd ||
            !map->ptr || offset < map->offset || map->length < sizeof *put ||
            offset - map->offset > map->length - sizeof *put)
            continue;
        const char *method;
        if (read_mapping(put, map->ptr + (offset - map->offset), sizeof *put, &method) == sizeof *put &&
            *put < fifo->entries)
            return true;
    }
    return false;
}

static void dump_buffer(FILE *f, uint32_t client, const char *name, uint64_t va, size_t want, const char *sizing)
{
    uint8_t bytes[MAX_SETUP];
    const char *method;
    size_t got = read_va(client, va, bytes, want, &method);
    fprintf(f, "  %s va=%#" PRIx64 " bytes=%zu requested=%zu read=%s sizing=%s%s\n",
            name, va, got, want, method, sizing, got ? "" : " unavailable");
    for (size_t i = 0; i < got; ++i) {
        if (i % 16 == 0)
            fprintf(f, "    %04zx:", i);
        fprintf(f, " %02x", bytes[i]);
        if (i % 16 == 15 || i + 1 == got)
            fputc('\n', f);
    }
}

/* GK104 R470 selects a different MSVLD method block for each codec.
 * Its first word points at picture parameters in 256-byte units. */
static bool msvld_picture_method(uint32_t method)
{
    switch (method) {
    case 0x400: /* H.264 */
    case 0x500: /* VC-1 */
    case 0x600: /* MPEG-2 */
    case 0xe00: /* MPEG-4 Part 2 */
        return true;
    default:
        return false;
    }
}

static void decode_methods(FILE *f, struct fifo *fifo, const uint32_t *words, uint32_t count)
{
    struct picture_methods *sub = fifo->subchannel;
    for (uint32_t i = 0; i < count;) {
        uint32_t header = words[i++];
        uint32_t opcode = header >> 29, method = (header & 0x1fff) * 4;
        uint32_t n = (header >> 16) & 0x1fff, s = (header >> 13) & 7;
        if (!header)
            continue;
        uint32_t immediate = n;
        if (opcode == 4)
            n = 0;
        else if ((opcode != 1 && opcode != 3 && opcode != 5) || n > count - i)
            break;
        for (uint32_t j = 0; j < (opcode == 4 ? 1 : n); ++j) {
            uint32_t m = method + (opcode == 1 ? j * 4 : opcode == 5 && j ? 4 : 0);
            uint32_t value = opcode == 4 ? immediate : words[i + j];
            /* Nouveau nvc0_video_{bsp,vp,ppp}.c. MSPPP programs surfaces
             * directly. Its 0x710 is not a picture parameter pointer. */
            if (fifo->cls == GF100_MSPPP)
                continue;
            if (fifo->cls == GK104_MSVLD || fifo->cls == GK104_MSPDEC) {
                bool bsp = fifo->cls == GK104_MSVLD;
                if (bsp ? msvld_picture_method(m) : m == 0x710)
                    sub[s].setup = (uint64_t)value << 8;
                if (m == 0x300 && sub[s].setup) {
                    dump_buffer(f, fifo->client, "picture setup", sub[s].setup, 1024,
                                bsp ? "MSVLD-window" : "MSPDEC-window");
                    sub[s].setup = 0;
                }
                continue;
            }
            if (m == NVC9B0_SET_CONTROL_PARAMS)
                sub[s].codec = value & 15;
            if (m == NVC9B0_SET_DRV_PIC_SETUP_OFFSET && (opcode != 3 || j == 0))
                sub[s].setup = ((uint64_t)value << 8) |
                    (opcode == 3 && n == 2 ? (uint64_t)words[i + 1] << 40 : 0);
            if (m == NVC9B0_SET_SLICE_OFFSETS_BUF_OFFSET && (opcode != 3 || j == 0))
                sub[s].next = (uint64_t)value << 8;
            if (m == NVC9B0_SET_IN_BUF_BASE_OFFSET && (opcode != 3 || j == 0))
                sub[s].stream = (uint64_t)value << 8;
            if ((m == NVC9B0_AV1_SET_PROB_TAB_READ_BUF_OFFSET ||
                 m == NVC9B0_VP9_SET_PROB_TAB_BUF_OFFSET) && (opcode != 3 || j == 0))
                sub[s].cdf = (uint64_t)value << 8;
            if (m == NVC9B0_VP9_SET_TILE_SIZE_BUF_OFFSET && (opcode != 3 || j == 0))
                sub[s].next = (uint64_t)value << 8;
            if (m == NVC9B0_EXECUTE && sub[s].setup) {
                bool av1 = sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_AV1;
                bool vp9 = sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_VP9;
                size_t size = av1 ? MAX_SETUP : 4096;
                const char *sizing = "mapping-window";
                uint64_t next = av1 ? sub[s].stream : sub[s].next;
                if (sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_MPEG2 ||
                    sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_MPEG1) {
                    size = sizeof(nvdec_mpeg2_pic_s);
                    sizing = "mpeg2-struct";
                } else if (sub[s].codec == NVC9B0_SET_CONTROL_PARAMS_CODEC_TYPE_VP8) {
                    size = sizeof(nvdec_vp8_pic_s);
                    sizing = "vp8-struct";
                } else if (next > sub[s].setup && next - sub[s].setup <= size) {
                    size = next - sub[s].setup;
                    sizing = "next-buffer";
                }
                dump_buffer(f, fifo->client, "picture setup", sub[s].setup, size, sizing);
                if (av1 && renders == 1 && sub[s].cdf)
                    dump_buffer(f, fifo->client, "AV1 initial CDF", sub[s].cdf, 0x3000, "cdf-window");
                if (vp9 && sub[s].cdf)
                    dump_buffer(f, fifo->client, "VP9 probabilities", sub[s].cdf,
                                sizeof(nvdec_vp9EntropyProbs_t), "vp9-probability-struct");
                if (vp9 && sub[s].next)
                    dump_buffer(f, fifo->client, "VP9 tile records", sub[s].next, 256, "tile-window");
                if (vp9 && sub[s].stream)
                    dump_buffer(f, fifo->client, "VP9 stream prefix", sub[s].stream, 64, "prefix");
                sub[s].setup = 0;
                sub[s].next = 0;
                sub[s].stream = 0;
                sub[s].cdf = 0;
            }
        }
        i += n;
    }
}

static void snapshot(uint32_t status, bool after_map)
{
    const char *path = getenv("RMTRACE_NVDEC");
    if (!path)
        return;
    /* Open with stdio's internal libc calls, which bypass the preload hooks. */
    FILE *f = fopen(path, "a");
    if (!f)
        return;
    pthread_mutex_lock(&lock);
    if (!after_map)
        ++renders;
    uint32_t capture_limit = split_video ? 3 * MAX_CAPTURES : MAX_CAPTURES;
    bool channel_found = false;
    for (uint32_t i = 0; i < MAX_CHANNELS && captures < capture_limit; ++i) {
        struct fifo *q = &fifos[i];
        if (!q->entries || !q->decoder || (after_map && decoder_class(q->cls)))
            continue;
        channel_found = true;
        uint64_t ring[MAX_ENTRIES];
        size_t bytes = q->entries * sizeof *ring;
        const char *ring_method;
        size_t got = read_va(q->client, q->ring, ring, bytes, &ring_method);
        if (got != bytes) {
            fprintf(f, "render=%u channel=%#x GPFIFO va=%#" PRIx64 " unavailable engine=%s read=%s bytes=%zu/%zu\n",
                    renders, q->channel, q->ring, video_class_name(q->cls), ring_method, got, bytes);
            continue;
        }
        uint32_t put;
        bool have_put = read_put(q, &put);
        uint32_t start = have_put ? q->put : 0;
        uint32_t count_entries = have_put ? (put + q->entries - start) % q->entries : q->entries;
        bool logged_failure = false;
        for (uint32_t k = 0; k < count_entries && captures < capture_limit; ++k) {
            uint32_t j = (start + k) % q->entries;
            uint64_t entry = ring[j], va = entry & UINT64_C(0xfffffffffc);
            uint32_t count = (entry >> 42) & 0x1fffff;
            if (!va || !count || count > MAX_WORDS)
                continue;
            /* Without readable USERD, changes in the ring entry itself are
             * evidence of publication. Its old VA may now hold unrelated words. */
            if (!have_put && q->seen[j] == entry)
                continue;
            uint32_t words[MAX_WORDS];
            const char *method;
            got = read_va(q->client, va, words, count * 4, &method);
            if (got != count * 4) {
                if (!logged_failure)
                    fprintf(f, "render=%u channel=%#x pushbuffer va=%#" PRIx64
                               " unavailable engine=%s read=%s bytes=%zu/%u\n",
                            renders, q->channel, va, video_class_name(q->cls), method, got, count * 4);
                logged_failure = true;
                continue;
            }
            q->seen[j] = entry;
            fprintf(f, "submission=%u render=%u status=%u client=%#x channel=%#x "
                       "decoder=%#x ring_slot=%u va=%#" PRIx64 " dwords=%u ring-read=%s pb-read=%s source=%s rm-instance=%u engine=%s class=%#x%s\n",
                    ++captures, renders, status, q->client, q->channel, q->decoder, j, va, count,
                    ring_method, method, have_put ? "userd-put" : "ring-change", q->instance, video_class_name(q->cls), q->cls,
                    after_map ? " callback=map" : "");
            for (uint32_t k = 0; k < count; ++k)
                fprintf(f, "%s%08x%s", k % 8 == 0 ? "  " : " ", words[k],
                        k % 8 == 7 || k + 1 == count ? "\n" : "");
            decode_methods(f, q, words, count);
        }
        if (have_put)
            q->put = put;
    }
    if (!after_map && !channel_found && captures < capture_limit)
        fprintf(f, "render=%u status=%u no tracked NVDEC channel\n", renders, status);
    if (captures == capture_limit) {
        fputs("submission capture limit reached\n", f);
        ++captures;
    }
    fclose(f);
    pthread_mutex_unlock(&lock);
}

void submission_snapshot(uint32_t status)
{
    snapshot(status, false);
}

void submission_after_map(uint32_t status)
{
    if (split_video)
        snapshot(status, true);
}
