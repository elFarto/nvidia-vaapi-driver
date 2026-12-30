/*
 * rmtrace.c - LD_PRELOAD tracer for the NVIDIA kernel-module escape ioctls.
 *
 * Logs every ioctl on /dev/nvidia* (magic 'F'), decoding RM_ALLOC and
 * RM_CONTROL with their parameter blocks (before and, if changed, after the
 * call), plus open/close/dup/mmap/munmap on those fds. Intended to capture
 * the RM objects requested by CUVID or VDPAU, including the channel group,
 * channel, VA space, memory, usermode doorbell, NVDEC object, ...
 *
 *   meson setup build
 *   meson compile -C build
 *   ./build/trace-nvdec -o traces.tar.gz clip.webm
 *
 * Environment:
 *   RMTRACE_OUT      output file (default: stderr)
 *   RMTRACE_MAXDUMP  max bytes of any parameter block to dump (default 4096)
 *   RMTRACE_DEFAULT_PARAMS  bytes to dump for RM_ALLOC/RM_CONTROL params when the
 *                    call passes paramsSize=0 with a non-nullptr pointer (default 256)
 *   RMTRACE_ALL=1    trace 'F'-magic ioctls on ANY fd (used for testing)
 *
 * See rm_layout.h for the version-dependent RM envelopes.
 * RMTRACE_NVDEC enables per-picture GPFIFO and descriptor snapshots.
 */
#define _GNU_SOURCE
#include "submission.h"
#include "rm_layout.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/ioctl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MAXFD 4096

static int32_t (*real_open)(const char *, int32_t, ...);
static int32_t (*real_open64)(const char *, int32_t, ...);
static int32_t (*real_openat)(int32_t, const char *, int32_t, ...);
static int32_t (*real_openat64)(int32_t, const char *, int32_t, ...);
static int32_t (*real_close)(int32_t);
static int32_t (*real_dup)(int32_t);
static int32_t (*real_ioctl)(int32_t, unsigned long, ...);
static void *(*real_mmap)(void *, size_t, int32_t, int32_t, int32_t, off_t);
static void *(*real_mmap64)(void *, size_t, int32_t, int32_t, int32_t, off_t);
static int32_t (*real_munmap)(void *, size_t);

static pthread_once_t once = PTHREAD_ONCE_INIT;
static int32_t out_fd = 2;
static size_t maxdump = 4096;
static size_t default_params = 256;   /* bytes to dump when paramsSize == 0 but a pointer is given */
static uint32_t driver_branch;
static int32_t trace_all, trace_nvdec;
static struct timespec t0;
static char *fdpath[MAXFD];
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;

struct vmap { void *addr; size_t len; int32_t fd; };
static struct vmap maps[512];

static void init(void)
{
    real_open    = dlsym(RTLD_NEXT, "open");
    real_open64  = dlsym(RTLD_NEXT, "open64");
    real_openat  = dlsym(RTLD_NEXT, "openat");
    real_openat64= dlsym(RTLD_NEXT, "openat64");
    real_close   = dlsym(RTLD_NEXT, "close");
    real_dup     = dlsym(RTLD_NEXT, "dup");
    real_ioctl   = dlsym(RTLD_NEXT, "ioctl");
    real_mmap    = dlsym(RTLD_NEXT, "mmap");
    real_mmap64  = dlsym(RTLD_NEXT, "mmap64");
    real_munmap  = dlsym(RTLD_NEXT, "munmap");
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (getenv("RMTRACE_MAXDUMP"))
        maxdump = strtoul(getenv("RMTRACE_MAXDUMP"), nullptr, 0);
    FILE *version = fopen("/sys/module/nvidia/version", "r");
    if (version) {
        if (fscanf(version, "%u", &driver_branch) != 1)
            driver_branch = 0;
        fclose(version);
    }
    trace_nvdec = getenv("RMTRACE_NVDEC") != nullptr;
    trace_all = getenv("RMTRACE_ALL") != nullptr;
    if (getenv("RMTRACE_DEFAULT_PARAMS"))
        default_params = strtoul(getenv("RMTRACE_DEFAULT_PARAMS"), nullptr, 0);
    const char *o = getenv("RMTRACE_OUT");
    if (o && real_open) {
        int32_t fd = real_open(o, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (fd >= 0)
            out_fd = fd;
    }
}

/* ---- record buffering: one write() per record keeps lines atomic -------- */

static FILE *rec_begin(char **buf, size_t *len)
{
    struct timespec t;
    FILE *f = open_memstream(buf, len);
    clock_gettime(CLOCK_MONOTONIC, &t);
    double dt = (t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9;
    fprintf(f, "[%d:%ld +%.6f] ", getpid(), (long)syscall(SYS_gettid), dt);
    return f;
}

static void rec_end(FILE *f, char **buf, size_t *len)
{
    fclose(f);
    if (*buf && *len) {
        ssize_t r = write(out_fd, *buf, *len);
        (void)r;
    }
    free(*buf);
}

static void dump(FILE *f, const char *label, const uint8_t *p, size_t n)
{
    size_t shown = n > maxdump ? maxdump : n;
    fprintf(f, "    %s (%zu bytes%s)\n", label, n, shown < n ? ", truncated" : "");
    int32_t star = 0;
    for (size_t i = 0; i < shown; i += 16) {
        size_t m = shown - i < 16 ? shown - i : 16;
        if (i > 0 && m == 16 && memcmp(p + i, p + i - 16, 16) == 0) {
            if (!star) { fprintf(f, "      *\n"); star = 1; }
            continue;
        }
        star = 0;
        fprintf(f, "      %04zx:", i);
        for (size_t j = 0; j < m; j++)
            fprintf(f, " %02x", p[i + j]);
        fputc('\n', f);
    }
}

static uint32_t u32(const void *b, size_t off) { uint32_t v; memcpy(&v, (const uint8_t *)b + off, 4); return v; }
static uint64_t u64(const void *b, size_t off) { uint64_t v; memcpy(&v, (const uint8_t *)b + off, 8); return v; }

/* ---- names -------------------------------------------------------------- */

static const char *class_name(uint32_t c)
{
    switch (c) {
    case 0x0000: return "NV01_ROOT";
    case 0x0080: return "NV01_DEVICE_0";
    case 0x2080: return "NV20_SUBDEVICE_0";
    case 0x0070: return "NV01_MEMORY_VIRTUAL";
    case 0x0040: return "NV01_MEMORY_LOCAL_USER";
    case 0x003e: return "NV01_MEMORY_SYSTEM";
    case 0x0079: return "NV01_EVENT_OS_EVENT";
    case 0x90f1: return "FERMI_VASPACE_A";
    case 0xa06f: return "KEPLER_CHANNEL_GPFIFO_A";
    case 0xa06c: return "KEPLER_CHANNEL_GROUP_A";
    case 0xc361: case 0xc661: case 0xc761: return "USERMODE_x";
    case 0xc06f: case 0xc46f: case 0xc56f: case 0xc86f: case 0xc96f: case 0xca6f: return "CHANNEL_GPFIFO_x";
    default: return video_class_name(c);
    }
}

static const char *cmd_name(uint32_t c)
{
    switch (c) {
    case 0x00800280: return "GPU_GET_NUM_SUBDEVICES";
    case 0x00800292: return "GPU_GET_CLASSLIST_V2";
    case 0x906f0101: return "CHANNEL_OBJECT_INFO";
    case 0xa06f0103: return "GPFIFO_SCHEDULE";
    case 0xa06f0104: return "CHANNEL_BIND";
    case 0xc36f0108: return "(work submit token?)";
    case 0xc36f010a: return "(work submit token notif index?)";
    default: return "";
    }
}

static const char *esc_name(uint32_t nr)
{
    switch (nr) {
    case 200: return "CARD_INFO";            case 201: return "REGISTER_FD";
    case 206: return "ALLOC_OS_EVENT";       case 207: return "FREE_OS_EVENT";
    case 209: return "STATUS_CODE";          case 210: return "CHECK_VERSION_STR";
    case 211: return "IOCTL_XFER_CMD";       case 212: return "ATTACH_GPUS_TO_FD";
    case 213: return "QUERY_DEVICE_INTR";    case 214: return "SYS_PARAMS";
    case 215: return "NUMA_INFO";            case 217: return "EXPORT_TO_DMABUF_FD";
    case 218: return "WAIT_OPEN_COMPLETE";
    case 0x27: return "RM_ALLOC_MEMORY";    case 0x29: return "RM_FREE";
    case 0x2a: return "RM_CONTROL";         case 0x2b: return "RM_ALLOC";
    case 0x34: return "RM_DUP_OBJECT";      case 0x4e: return "RM_MAP_MEMORY";
    case 0x4f: return "RM_UNMAP_MEMORY";    case 0x52: return "RM_GET_EVENT_DATA";
    case 0x57: return "RM_MAP_MEMORY_DMA";  case 0x58: return "RM_UNMAP_MEMORY_DMA";
    case 0x5e: return "RM_UPDATE_DEVICE_MAPPING_INFO";
    default: return "?";
    }
}

static const char *fd_name(int32_t fd)
{
    return (fd >= 0 && fd < MAXFD && fdpath[fd]) ? fdpath[fd] : "?";
}

static int32_t is_nv_fd(int32_t fd)
{
    return trace_all || (fd >= 0 && fd < MAXFD && fdpath[fd]);
}

static void track_fd(int32_t fd, const char *path)
{
    if (fd < 0 || fd >= MAXFD || !path)
        return;
    if (strncmp(path, "/dev/nvidia", 11) != 0)
        return;
    pthread_mutex_lock(&mu);
    free(fdpath[fd]);
    fdpath[fd] = strdup(path);
    pthread_mutex_unlock(&mu);
}

/* ---- ioctl decoding ----------------------------------------------------- */

/* Fault-tolerant copy from our own address space (partial reads are fine). */
static size_t safe_read(void *dst, uint64_t src, size_t n)
{
    struct iovec l = { dst, n }, r = { (void *)(uintptr_t)src, n };
    ssize_t g = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
    return g < 0 ? 0 : (size_t)g;
}

static int32_t trace_ioctl(int32_t fd, unsigned long req, void *arg)
{
    uint32_t nr = _IOC_NR(req);
    size_t size = _IOC_SIZE(req);
    uint8_t *pre = nullptr, *ppre = nullptr, *ppost = nullptr;
    size_t pgot = 0;
    uint32_t uspsz = 0;
    uint64_t pptr = 0;
    int32_t unsized = 0, rc, err;
    uint32_t inner_nr = nr;
    size_t inner_size = size;
    uint8_t *payload = arg;

    /* XFER_CMD wraps a large payload: describe the inner one */
    if (nr == 211 && arg) {
        inner_nr = u32(arg, 0);
        inner_size = u32(arg, 4);
        payload = (uint8_t *)(uintptr_t)u64(arg, 8);
    }

    if (payload && inner_size) {
        pre = malloc(inner_size);
        if (pre)
            memcpy(pre, payload, inner_size);
    }
    struct alloc_layout alloc = alloc_layout(inner_size, driver_branch);
    uint32_t map_va = dma_map_va(inner_size), unmap_status = dma_unmap_status(inner_size);
    if (pre && inner_nr == 0x2b && alloc.status) {
        pptr = u64(pre, 16);
        uspsz = alloc.params_size ? u32(pre, alloc.params_size) : 0;
    } else if (pre && inner_nr == 0x2a && inner_size >= 32) {
        pptr = u64(pre, 16); uspsz = u32(pre, 24);
    }
    size_t want = uspsz;
    if (pptr && !want) {              /* RM infers the size from the class: dump a default window */
        want = default_params;
        unsized = 1;
    }
    if (pptr && want && want <= (1u << 20)) {
        ppre = malloc(want);
        if (ppre) {
            pgot = safe_read(ppre, pptr, want);
            if (!pgot) { free(ppre); ppre = nullptr; }
        }
    }

    errno = 0;
    rc = real_ioctl(fd, req, arg);
    err = errno;
    if (ppre) {
        ppost = malloc(pgot);
        if (ppost && safe_read(ppost, pptr, pgot) != pgot) { free(ppost); ppost = nullptr; }
    }

    if (trace_nvdec && !rc && payload) {
        const uint8_t *params = inner_nr == 0x2a ? ppost : ppre;
        submission_ioctl(driver_branch, inner_nr, payload, inner_size, params, params ? pgot : 0);
    }

    char *buf = nullptr; size_t blen = 0;
    FILE *f = rec_begin(&buf, &blen);
    fprintf(f, "ioctl fd=%d(%s) %s%s nr=0x%x size=%zu -> rc=%d%s%s\n",
            fd, fd_name(fd), esc_name(inner_nr), nr == 211 ? " [via XFER]" : "",
            inner_nr, inner_size, rc, rc < 0 ? " errno=" : "", rc < 0 ? strerror(err) : "");

    if (pre && inner_nr == 0x2b && alloc.status) {
        uint32_t cls = u32(pre, 12);
        fprintf(f, "    ALLOC hRoot=0x%x hParent=0x%x hNew(in)=0x%x hNew(out)=0x%x class=0x%04x %s "
                   "pAllocParms=0x%llx paramsSize=%u flags=0x%x rights=0x%llx status=0x%x\n",
                u32(pre, 0), u32(pre, 4), u32(pre, 8), u32(payload, 8), cls, class_name(cls),
                (unsigned long long)pptr, uspsz, alloc.flags ? u32(pre, alloc.flags) : 0,
                alloc.rights ? (unsigned long long)u64(pre, alloc.rights) : 0, u32(payload, alloc.status));
        if (ppre) {
            char lbl[96];
            snprintf(lbl, sizeof lbl, unsized ? "params in (paramsSize=0; showing %zu readable bytes)"
                                              : "params in", pgot);
            dump(f, lbl, ppre, pgot);
            if (ppost && memcmp(ppre, ppost, pgot) != 0)
                dump(f, "params out", ppost, pgot);
        }
    } else if (pre && inner_nr == 0x2a && inner_size >= 32) {
        uint32_t cmd = u32(pre, 8);
        fprintf(f, "    CONTROL hClient=0x%x hObject=0x%x cmd=0x%08x %s flags=0x%x "
                   "params=0x%llx paramsSize=%u status=0x%x\n",
                u32(pre, 0), u32(pre, 4), cmd, cmd_name(cmd), u32(pre, 12),
                (unsigned long long)pptr, uspsz, u32(payload, 28));
        if (ppre) {
            dump(f, unsized ? "params in (paramsSize=0)" : "params in", ppre, pgot);
            if (ppost && memcmp(ppre, ppost, pgot) != 0)
                dump(f, "params out", ppost, pgot);
        }
    } else if (pre && inner_nr == 0x4e && inner_size >= 52) {
        fprintf(f, "    MAP_MEMORY hClient=0x%x hDevice=0x%x hMemory=0x%x offset=0x%llx length=0x%llx "
                   "flags=0x%x fd=%d -> linear=0x%llx status=0x%x\n",
                u32(pre, 0), u32(pre, 4), u32(pre, 8), (unsigned long long)u64(pre, 16),
                (unsigned long long)u64(pre, 24), u32(pre, 44), (int32_t)u32(pre, 48),
                (unsigned long long)u64(payload, 32), u32(payload, 40));
    } else if (pre && ((inner_nr == 0x57 && map_va) || (inner_nr == 0x58 && unmap_status))) {
        if (inner_nr == 0x57)
            fprintf(f, "    MAP_MEMORY_DMA hClient=0x%x hDevice=0x%x hDma=0x%x hMemory=0x%x offset=0x%llx "
                       "length=0x%llx flags=0x%x -> va=0x%llx status=0x%x\n",
                    u32(pre, 0), u32(pre, 4), u32(pre, 8), u32(pre, 12), (unsigned long long)u64(pre, 16),
                    (unsigned long long)u64(pre, 24), u32(pre, 32), (unsigned long long)u64(payload, map_va),
                    u32(payload, map_va + 8));
        else
            fprintf(f, "    UNMAP_MEMORY_DMA hClient=0x%x hMemory=0x%x va=0x%llx status=0x%x\n",
                    u32(pre, 0), u32(pre, 12), (unsigned long long)u64(pre, 24), u32(payload, unmap_status));
        dump(f, "payload in", pre, inner_size);
        if (payload && memcmp(pre, payload, inner_size) != 0)
            dump(f, "payload out", payload, inner_size);
    } else if (pre && inner_nr == 0x29 && inner_size >= 16) {
        fprintf(f, "    FREE hRoot=0x%x hParent=0x%x hObject=0x%x status=0x%x\n",
                u32(pre, 0), u32(pre, 4), u32(pre, 8), u32(payload, 12));
    } else if (pre && inner_nr != 200 && inner_nr != 0x2b && inner_nr != 0x2a) {
        dump(f, "payload in", pre, inner_size);
        if (payload && memcmp(pre, payload, inner_size) != 0)
            dump(f, "payload out", payload, inner_size);
    }
    rec_end(f, &buf, &blen);
    free(pre);
    free(ppre);
    free(ppost);
    errno = err;
    return rc;
}

/* ---- interposed libc entry points --------------------------------------- */

int32_t ioctl(int32_t fd, unsigned long req, ...)
{
    va_list ap;
    void *arg;
    pthread_once(&once, init);
    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if ((_IOC_TYPE(req) == 'F' || _IOC_TYPE(req) == 'm') && is_nv_fd(fd) && arg) {
        if (_IOC_TYPE(req) == 'm') {
            int32_t rc = real_ioctl(fd, req, arg), e = errno;
            char *b = nullptr; size_t l = 0;
            FILE *f = rec_begin(&b, &l);
            fprintf(f, "ioctl fd=%d(%s) NVKMS req=0x%lx -> rc=%d\n", fd, fd_name(fd), req, rc);
            rec_end(f, &b, &l);
            errno = e;
            return rc;
        }
        return trace_ioctl(fd, req, arg);
    }
    return real_ioctl(fd, req, arg);
}

/* ---- open / close / dup ------------------------------------------------- */

static void log_open(const char *what, const char *path, int32_t flags, int32_t fd)
{
    if (!path || strncmp(path, "/dev/nvidia", 11) != 0)
        return;
    char *b = nullptr; size_t l = 0;
    FILE *f = rec_begin(&b, &l);
    fprintf(f, "%s(\"%s\", flags=0x%x) -> fd=%d\n", what, path, flags, fd);
    rec_end(f, &b, &l);
}

#define OPEN_BODY(real, name)                                        \
    mode_t mode = 0;                                                  \
    pthread_once(&once, init);                                        \
    if (flags & (O_CREAT | __O_TMPFILE)) {                            \
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); \
    }                                                                 \
    int32_t fd = real(path, flags, mode);                                 \
    int32_t e = errno;                                                    \
    if (fd >= 0) track_fd(fd, path);                                  \
    log_open(name, path, flags, fd);                                  \
    errno = e;                                                        \
    return fd;

int32_t open(const char *path, int32_t flags, ...)   { OPEN_BODY(real_open, "open") }
int32_t open64(const char *path, int32_t flags, ...) { OPEN_BODY(real_open64, "open64") }

int32_t openat(int32_t dirfd, const char *path, int32_t flags, ...)
{
    mode_t mode = 0;
    pthread_once(&once, init);
    if (flags & (O_CREAT | __O_TMPFILE)) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    int32_t fd = real_openat(dirfd, path, flags, mode), e = errno;
    if (fd >= 0) track_fd(fd, path);
    log_open("openat", path, flags, fd);
    errno = e;
    return fd;
}

int32_t openat64(int32_t dirfd, const char *path, int32_t flags, ...)
{
    mode_t mode = 0;
    pthread_once(&once, init);
    if (flags & (O_CREAT | __O_TMPFILE)) {
        va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap);
    }
    int32_t fd = real_openat64(dirfd, path, flags, mode), e = errno;
    if (fd >= 0) track_fd(fd, path);
    log_open("openat64", path, flags, fd);
    errno = e;
    return fd;
}

int32_t close(int32_t fd)
{
    pthread_once(&once, init);
    if (fd >= 0 && fd < MAXFD && fdpath[fd]) {
        char *b = nullptr; size_t l = 0;
        FILE *f = rec_begin(&b, &l);
        fprintf(f, "close(%d) [%s]\n", fd, fdpath[fd]);
        rec_end(f, &b, &l);
        pthread_mutex_lock(&mu);
        free(fdpath[fd]);
        fdpath[fd] = nullptr;
        pthread_mutex_unlock(&mu);
    }
    if (trace_nvdec)
        submission_close(fd);
    return real_close(fd);
}

int32_t dup(int32_t oldfd)
{
    pthread_once(&once, init);
    int32_t nfd = real_dup(oldfd), e = errno;
    if (nfd >= 0 && oldfd >= 0 && oldfd < MAXFD && fdpath[oldfd]) {
        track_fd(nfd, fdpath[oldfd]);
        char *b = nullptr; size_t l = 0;
        FILE *f = rec_begin(&b, &l);
        fprintf(f, "dup(%d) -> %d [%s]\n", oldfd, nfd, fdpath[oldfd]);
        rec_end(f, &b, &l);
    }
    errno = e;
    return nfd;
}

/* ---- mmap / munmap ------------------------------------------------------ */

static void remember_map(void *addr, size_t len, int32_t fd)
{
    pthread_mutex_lock(&mu);
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); i++)
        if (!maps[i].addr) { maps[i].addr = addr; maps[i].len = len; maps[i].fd = fd; break; }
    pthread_mutex_unlock(&mu);
}

static void log_mmap(const char *what, void *addr, size_t len, int32_t prot, int32_t flags,
                     int32_t fd, off_t off, void *res)
{
    char *b = nullptr; size_t l = 0;
    FILE *f = rec_begin(&b, &l);
    fprintf(f, "%s(addr=%p, len=0x%zx, prot=0x%x, flags=0x%x, fd=%d[%s], off=0x%llx) -> %p\n",
            what, addr, len, prot, flags, fd, fd_name(fd), (unsigned long long)off, res);
    rec_end(f, &b, &l);
}

void *mmap(void *addr, size_t len, int32_t prot, int32_t flags, int32_t fd, off_t off)
{
    pthread_once(&once, init);
    void *r = real_mmap(addr, len, prot, flags, fd, off);
    int32_t e = errno;
    if (fd >= 0 && fd < MAXFD && fdpath[fd]) {
        log_mmap("mmap", addr, len, prot, flags, fd, off, r);
        if (r != MAP_FAILED) {
            remember_map(r, len, fd);
            if (trace_nvdec)
                submission_mmap(fd, r, len);
        }
    }
    errno = e;
    return r;
}

void *mmap64(void *addr, size_t len, int32_t prot, int32_t flags, int32_t fd, off_t off)
{
    pthread_once(&once, init);
    void *r = real_mmap64(addr, len, prot, flags, fd, off);
    int32_t e = errno;
    if (fd >= 0 && fd < MAXFD && fdpath[fd]) {
        log_mmap("mmap64", addr, len, prot, flags, fd, off, r);
        if (r != MAP_FAILED) {
            remember_map(r, len, fd);
            if (trace_nvdec)
                submission_mmap(fd, r, len);
        }
    }
    errno = e;
    return r;
}

int32_t munmap(void *addr, size_t len)
{
    int32_t tracked = 0;
    pthread_once(&once, init);
    pthread_mutex_lock(&mu);
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); i++)
        if (maps[i].addr == addr) { tracked = 1; maps[i].addr = nullptr; break; }
    pthread_mutex_unlock(&mu);
    int32_t rc = real_munmap(addr, len), e = errno;
    if (!rc && trace_nvdec)
        submission_unmap(addr, len);
    if (tracked) {
        char *b = nullptr; size_t l = 0;
        FILE *f = rec_begin(&b, &l);
        fprintf(f, "munmap(%p, 0x%zx) -> %d\n", addr, len, rc);
        rec_end(f, &b, &l);
    }
    errno = e;
    return rc;
}
