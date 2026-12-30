/* Exercise R470 ioctl layouts and three independent USERD-backed video
 * channels without a GPU. Addresses in the fake DMA mapping exceed 4 GiB. */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/trace/submission.h"
#include "../src/trace/rm_layout.h"

/* Model a driver mapping that userspace can read but GUP cannot pin. */
ssize_t process_vm_readv(pid_t pid, const struct iovec *local, unsigned long nlocal,
                         const struct iovec *remote, unsigned long nremote, unsigned long flags)
{
    (void)pid; (void)local; (void)nlocal;
    (void)remote; (void)nremote; (void)flags;
    errno = EFAULT;
    return -1;
}

#define EVENT(nr, out, params, length) \
    submission_ioctl(470, nr, (const uint8_t *)(out), sizeof(out), (const uint8_t *)(params), length)

static void map_cpu(uint32_t memory, void *ptr, uint32_t length, uint32_t delta)
{
    uint32_t map[14] = {1, 2, memory, [6] = length, [8] = delta, [12] = 23};
    EVENT(0x4e, map, nullptr, 0);
    submission_mmap(23, ptr, length + delta);
}

int32_t main(void)
{
    assert(alloc_layout(32, 470).params_size == 0);
    assert(alloc_layout(32, 580).status == 28);
    assert(alloc_layout(40, 525).status == 36);
    assert(alloc_layout(48, 620).status == 40);
    char path[] = "trace-kepler-XXXXXX";
    int32_t fd = mkstemp(path);
    assert(fd >= 0);
    assert(setenv("RMTRACE_NVDEC", path, 1) == 0);

    uint32_t device[8] = {1, 1, 2, 0x80, [7] = 0xdeadbeef};
    uint32_t instance = 7;
    EVENT(0x2b, device, &instance, sizeof instance);
    /* R470 uses RM_ALLOC_MEMORY with a separate mmap fd, and puts
     * 2048-entry GPFIFOs at offset 0x20000 in 0x44000-byte allocations. */
    static uint32_t memory[0x44000 / 4];
    uint32_t userd[3][1024] = {0};
    uint32_t alloc_memory[14] = {1, 2, 3, 0x3e, 0x2010, [8] = sizeof memory - 1, [12] = 23};
    EVENT(0x27, alloc_memory, nullptr, 0);
    submission_mmap(23, memory, sizeof memory);
    submission_close(23);
    uint32_t dma[14] = {1, 2, 4, 3, [6] = sizeof memory, [11] = 1};
    EVENT(0x57, dma, nullptr, 0);

    const uint32_t classes[] = {GK104_MSVLD, GK104_MSPDEC, GF100_MSPPP};
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t channel = 10 + i, delta = 0x400 + 0x200 * i;
        uint32_t alloc[10] = {1, 2, channel, 0xa06f, [9] = 0xdeadbeef};
        uint32_t offset = 0x20000 + i * 0x4000;
        uint32_t ring[5] = {0, 4, offset, 1, 2048};
        EVENT(0x2b, alloc, ring, sizeof ring);
        map_cpu(channel, userd[i], 0x200, delta);
        userd[i][(delta + 0x8c) / 4] = i != 2;
        if (i == 1) {
            uint32_t ctrl[8] = {1, channel, 0x906f0101, [6] = 16};
            uint32_t reply[4] = {20 + i, classes[i], classes[i], 0x1e};
            EVENT(0x2a, ctrl, reply, sizeof reply);
        } else {
            uint32_t engine[10] = {1, channel, 20 + i, classes[i], [9] = 0xdeadbeef};
            EVENT(0x2b, engine, nullptr, 0);
        }

        /* MSPDEC and MSPPP both write 0x710. Only MSPDEC uses it for setup. */
        uint32_t *pb = memory + 128 + i * 16;
        uint32_t n = i ? 5 : 1;
        pb[0] = (1u << 29) | (n << 16) | (i ? 0x700 : 0x400) / 4;
        pb[n] = 0x1000000 + (i + 1) * 16;
        pb[n + 1] = (4u << 29) | (1 << 16) | (0x300 / 4);
        memory[(i + 1) * 1024] = 0xabcd0000 + i;
        memory[offset / 4] = (pb - memory) * 4;
        memory[offset / 4 + 1] = 1 | ((n + 2) << 10);
    }
    /* R470 programs MSVLD on subchannel 4. Exercise the other three
     * codec blocks alongside the H.264 packet above. */
    static const uint32_t headers[] = {0x20018180, 0x20018380, 0x20018140};
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t *pb = memory + 256 + i * 16;
        pb[0] = headers[i];
        pb[1] = 0x1000040 + i * 16;
        pb[2] = 0x200180c0;
        pb[3] = 3;
        uint32_t slot = 0x20000 / 4 + (i + 1) * 2;
        memory[slot] = (pb - memory) * 4;
        memory[slot + 1] = 1 | (4 << 10);
    }
    userd[0][(0x400 + 0x8c) / 4] = 4;
    uint32_t unmap[10] = {1, 2, 4, 3, [7] = 1, [8] = 1};
    EVENT(0x58, unmap, nullptr, 0); /* Failed unmap leaves the ring visible. */
    submission_snapshot(0);
    userd[2][(0x800 + 0x8c) / 4] = 1;
    submission_after_map(0);
    submission_snapshot(0);
    unmap[8] = 0;
    EVENT(0x58, unmap, nullptr, 0);
    submission_snapshot(0);

    /* A stale or inaccessible mapping must not fault the client. */
    submission_unmap(memory, sizeof memory);
    EVENT(0x57, dma, nullptr, 0);
    submission_snapshot(0);
    void *blocked = mmap(nullptr, sizeof memory, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(blocked != MAP_FAILED);
    map_cpu(3, blocked, sizeof memory, 0);
    submission_snapshot(0);
    assert(munmap(blocked, sizeof memory) == 0);

    char log[32768];
    ssize_t n = read(fd, log, sizeof log - 1);
    close(fd);
    unlink(path);
    assert(n > 0);
    log[n] = 0;
    assert(strstr(log, "ring-read=pipe pb-read=pipe source=userd-put rm-instance=7 engine=MSVLD class=0x95b1"));
    assert(strstr(log, "engine=MSPDEC class=0x95b2"));
    assert(strstr(log, "engine=MSPPP class=0x90b3 callback=map"));
    assert(strstr(log, "sizing=MSVLD-window\n    0000: 00 00 cd ab"));
    assert(strstr(log, "sizing=MSPDEC-window\n    0000: 01 00 cd ab"));
    assert(!strstr(log, "picture setup va=0x100003000"));
    assert(strstr(log, "picture setup va=0x100004000 bytes=1024"));
    assert(strstr(log, "picture setup va=0x100005000 bytes=1024"));
    assert(strstr(log, "picture setup va=0x100006000 bytes=1024"));
    assert(!strstr(log, "submission=7"));
    assert(strstr(log, "unavailable engine=MSVLD read=no-cpu-map"));
    assert(strstr(log, "unavailable engine=MSVLD read=pipe bytes=0/16384"));
    assert(strstr(log, "render=3 channel=0xa GPFIFO va=0x100020000 unavailable engine=MSVLD read=no-gpu-map"));
}
