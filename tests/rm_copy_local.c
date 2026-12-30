#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <class/cl2080.h>
#include <class/clb0b5sw.h>
#include <classes/dma-copy/cla0b5.h>
#include <classes/dma-copy/clc1b5.h>
#include <classes/dma-copy/clcab5.h>

#include "gpu_select.h"
#include "rm/channel.h"
#include "rm/device.h"
#include "rm/memory.h"
#include "rm/profile.h"
#include "rm/semaphore.h"
#include "rm/transport.h"

enum {
    COPY_SUBCHANNEL = 4,
    TEST_WIDTH = 256,
    TEST_HEIGHT = 64,
    TEST_PITCH = 256,
    TEST_UV_ROWS = TEST_HEIGHT / 2,
    TEST_ROWS = TEST_HEIGHT + TEST_UV_ROWS,
    TEST_IMAGE_BYTES = TEST_PITCH * TEST_ROWS,
    TEST_ALLOC_BYTES = 0x10000,
};

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            rc = 1;                                                        \
            goto out;                                                      \
        }                                                                  \
    } while (0)

#define CHECK_RC(expr)                                                     \
    do {                                                                   \
        int32_t check_rc_ = (expr);                                            \
        if (check_rc_) {                                                   \
            fprintf(stderr, "FAIL %s:%d: %s -> %d (%s)\n", __FILE__,      \
                    __LINE__, #expr, check_rc_, rm_error_string(check_rc_)); \
            rc = 1;                                                        \
            goto out;                                                      \
        }                                                                  \
    } while (0)

static int32_t submit_copy(nv_channel *ch, uint32_t copy_class, uint64_t src,
                       uint64_t dst, uint64_t done, uint32_t value)
{
    (void)copy_class;
    uint32_t set_block[] = {
        DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) |
            DRF_DEF(C1B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT,
                    _GOB_HEIGHT_FERMI_8),
        TEST_PITCH, TEST_ROWS, 1, 0, 0,
    };
    uint32_t offsets[] = {
        src >> 32, (uint32_t)src, dst >> 32, (uint32_t)dst,
        TEST_PITCH, TEST_PITCH, TEST_PITCH, TEST_ROWS,
    };
    uint32_t semaphore[] = { done >> 32, (uint32_t)done, value };
    uint32_t launch =
        DRF_DEF(C1B5, _LAUNCH_DMA, _DATA_TRANSFER_TYPE, _NON_PIPELINED) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _FLUSH_ENABLE, _TRUE) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _SEMAPHORE_TYPE,
                _RELEASE_ONE_WORD_SEMAPHORE) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _SRC_MEMORY_LAYOUT, _BLOCKLINEAR) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _DST_MEMORY_LAYOUT, _PITCH) |
        DRF_DEF(C1B5, _LAUNCH_DMA, _MULTI_LINE_ENABLE, _TRUE);

    uint32_t words[32];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    int32_t rc = channel_write_packet(&writer, COPY_SUBCHANNEL,
                                  NVC1B5_SET_SRC_BLOCK_SIZE, set_block, 6);
    if (!rc) {
        rc = channel_write_packet(&writer, COPY_SUBCHANNEL,
                                  NVC1B5_OFFSET_IN_UPPER, offsets, 8);
    }
    if (!rc) {
        rc = channel_write_packet(&writer, COPY_SUBCHANNEL,
                                  NVC1B5_SET_SEMAPHORE_A, semaphore, 3);
    }
    if (!rc) {
        rc = channel_write_packet(&writer, COPY_SUBCHANNEL,
                                  NVC1B5_LAUNCH_DMA, &launch, 1);
    }
    if (rc) {
        return rc;
    }
    return channel_submit(ch, words, writer.count);
}

int32_t main(void)
{
    int32_t rc = 1;
    rm_inventory inventory = {0};
    nv_gpu_selection selection = {0};
    rm_device *dev = nullptr;
    nv_channel *channel = nullptr;
    rm_semaphore *done = nullptr;
    rm_memory *source = nullptr, *system_target = nullptr, *local_target = nullptr;
    rm_cpu_mapping source_cpu = {0};
    rm_cpu_mapping system_cpu = {0}, local_cpu = {0};
    rm_gpu_mapping source_gpu = {0}, system_gpu = {0}, local_gpu = {0};

    CHECK_RC(rm_query_cards(&inventory));
    CHECK(inventory.count > 0);
    CHECK_RC(nv_gpu_select(&inventory, nullptr, getenv("NVD_GPU"), &selection));
    CHECK_RC(rm_open(&dev, &inventory, selection.card));

    uint32_t copy_class = dev->profile.copy_class;
    uint32_t copy_engine = dev->profile.copy_engine;
    const char *copy_name = nullptr;
    if (copy_class == KEPLER_DMA_COPY_A) {
        copy_name = "A0B5";
    } else if (copy_class == PASCAL_DMA_COPY_B) {
        copy_name = "C1B5";
    } else if (copy_class == BLACKWELL_DMA_COPY_B) {
        copy_name = "CAB5";
    }
    if (!copy_name || !copy_engine) {
        printf("skipped: no supported DMA copy class on this GPU\n");
        rc = 77;
        goto out;
    }
    printf("card minor %u, copy class %s (%#x), engine %#x, driver %s\n",
           selection.card->minor_number, copy_name, copy_class, copy_engine,
           inventory.driver.string);

    CHECK_RC(rm_memory_alloc(dev, RM_MEMORY_KIND_LOCAL, TEST_ALLOC_BYTES,
                             65536,
                             RM_MEMORY_IMAGE | RM_MEMORY_BLOCK_LINEAR |
                                 RM_MEMORY_PERSISTENT | RM_MEMORY_CONTIGUOUS |
                                 RM_MEMORY_IGNORE_BANK | RM_MEMORY_MAP_REQUIRED,
                             &source));
    CHECK_RC(rm_memory_alloc(dev, RM_MEMORY_KIND_LOCAL, TEST_ALLOC_BYTES,
                             65536,
                             RM_MEMORY_IMAGE | RM_MEMORY_PERSISTENT |
                                 RM_MEMORY_CONTIGUOUS | RM_MEMORY_IGNORE_BANK |
                                 RM_MEMORY_MAP_REQUIRED,
                             &local_target));
    CHECK_RC(rm_memory_alloc(dev, RM_MEMORY_KIND_SYSTEM, TEST_ALLOC_BYTES,
                             0,
                             RM_MEMORY_NONCONTIGUOUS | RM_MEMORY_CACHED |
                                 RM_MEMORY_MAP_REQUIRED,
                             &system_target));
    CHECK_RC(rm_memory_cpu_map(source, 0, TEST_ALLOC_BYTES, &source_cpu));
    CHECK_RC(rm_memory_cpu_map(local_target, 0, TEST_ALLOC_BYTES,
                               &local_cpu));
    CHECK_RC(rm_memory_cpu_map(system_target, 0, TEST_ALLOC_BYTES,
                               &system_cpu));
    uint32_t source_flags = RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB;
    uint32_t local_flags = RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB;
    if (source->system_backed) {
        source_flags |= RM_GPU_MAP_COHERENT;
    }
    if (local_target->system_backed) {
        local_flags |= RM_GPU_MAP_COHERENT;
    }
    CHECK_RC(rm_memory_gpu_map(dev, (rm_region){
                                   .memory = source, .offset = 0,
                                   .size = TEST_ALLOC_BYTES,
                               }, source_flags, &source_gpu));
    CHECK_RC(rm_memory_gpu_map(dev, (rm_region){
                                   .memory = local_target, .offset = 0,
                                   .size = TEST_ALLOC_BYTES,
                               }, local_flags, &local_gpu));
    CHECK_RC(rm_memory_gpu_map(dev, (rm_region){
                                   .memory = system_target, .offset = 0,
                                   .size = TEST_ALLOC_BYTES,
                               }, RM_GPU_MAP_4KB | RM_GPU_MAP_DEFER_TLB |
                                  RM_GPU_MAP_COHERENT, &system_gpu));

    for (size_t i = 0; i < TEST_ALLOC_BYTES; ++i) {
        ((uint8_t *)source_cpu.ptr)[i] =
            (uint8_t)((i * 37u + 11u) & 0xffu);
    }
    memset(local_cpu.ptr, 0x5a, TEST_ALLOC_BYTES);
    memset(system_cpu.ptr, 0x5a, TEST_ALLOC_BYTES);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    CHECK_RC(channel_create(&channel, dev, &(nv_channel_desc){
                               .engine_type = copy_engine,
                           }));
    NVB0B5_ALLOCATION_PARAMETERS params = {
        .version = NVB0B5_ALLOCATION_PARAMETERS_VERSION_1,
        .engineType = copy_engine,
    };
    if (copy_class == KEPLER_DMA_COPY_A) {
        CHECK_RC(channel_set_engine(channel, COPY_SUBCHANNEL, copy_class,
                                    nullptr, 0, nullptr));
    } else {
        CHECK_RC(channel_set_engine(channel, COPY_SUBCHANNEL, copy_class,
                                    &params, sizeof params, nullptr));
    }
    CHECK_RC(rm_semaphore_create(&done, dev, 1));
    uint64_t done_va = 0;
    CHECK_RC(rm_semaphore_address(done, 0, &done_va));

    CHECK_RC(submit_copy(channel, copy_class, source_gpu.va, system_gpu.va,
                         done_va, 7));
    CHECK_RC(rm_semaphore_wait(done, 0, 7, 2000));
    CHECK_RC(submit_copy(channel, copy_class, source_gpu.va, local_gpu.va,
                         done_va, 8));
    CHECK_RC(rm_semaphore_wait(done, 0, 8, 2000));
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    bool wrote = false;
    for (size_t i = 0; i < TEST_IMAGE_BYTES; ++i) {
        if (((const uint8_t *)system_cpu.ptr)[i] != 0x5a) {
            wrote = true;
            break;
        }
    }
    CHECK(wrote);
    size_t mismatch = TEST_IMAGE_BYTES;
    for (size_t i = 0; i < TEST_IMAGE_BYTES; ++i) {
        if (((const uint8_t *)local_cpu.ptr)[i] !=
            ((const uint8_t *)system_cpu.ptr)[i]) {
            mismatch = i;
            break;
        }
    }
    if (mismatch != TEST_IMAGE_BYTES) {
        fprintf(stderr,
                "local-memory copy mismatch at byte %zu (row %zu, col %zu): "
                "local %#x system %#x\n",
                mismatch, mismatch / TEST_PITCH, mismatch % TEST_PITCH,
                ((const uint8_t *)local_cpu.ptr)[mismatch],
                ((const uint8_t *)system_cpu.ptr)[mismatch]);
        rc = 1;
        goto out;
    }
    printf("local pitch-linear copy matches system pitch-linear copy "
           "(%u bytes)\n", (uint32_t)TEST_IMAGE_BYTES);
    rc = 0;

out:
    if (channel) {
        channel_destroy(channel);
    }
    if (done) {
        rm_semaphore_destroy(done);
    }
    if (source_gpu.va) {
        rm_memory_gpu_unmap(dev, &source_gpu);
    }
    if (local_gpu.va) {
        rm_memory_gpu_unmap(dev, &local_gpu);
    }
    if (system_gpu.va) {
        rm_memory_gpu_unmap(dev, &system_gpu);
    }
    if (source_cpu.base) {
        rm_memory_cpu_unmap(source, &source_cpu);
    }
    if (local_cpu.base) {
        rm_memory_cpu_unmap(local_target, &local_cpu);
    }
    if (system_cpu.base) {
        rm_memory_cpu_unmap(system_target, &system_cpu);
    }
    if (source) {
        rm_memory_unref(source);
    }
    if (local_target) {
        rm_memory_unref(local_target);
    }
    if (system_target) {
        rm_memory_unref(system_target);
    }
    if (dev) {
        rm_close(dev);
    }
    return rc;
}
