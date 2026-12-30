#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "gpu_select.h"
#include "nvdec/mpeg2_nvdec.h"
#include "nvdec/nvdec.h"
#include "rm/channel.h"
#include "rm/device.h"
#include "rm/semaphore.h"
#include "rm/transport.h"
#include "video/decoder.h"
#include "video/job.h"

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
                    __LINE__, #expr, check_rc_,                            \
                    rm_error_string(check_rc_));                           \
            rc = 1;                                                        \
            goto out;                                                      \
        }                                                                  \
    } while (0)

int32_t main(void)
{
    int32_t rc = 1;
    rm_inventory inventory = {0};
    nv_gpu_selection selection = {0};
    rm_device *dev = nullptr;
    rm_semaphore *stall = nullptr;
    rm_semaphore *done = nullptr;
    nv_job *job = nullptr;
    nv_decoder dec = {0};
    nv_decoder fresh = {0};

    CHECK_RC(rm_query_cards(&inventory));
    CHECK(inventory.count > 0);
    CHECK_RC(nv_gpu_select(&inventory, nullptr, getenv("NVD_GPU"), &selection));
    printf("card minor %u gpu_id %#x, driver %s\n",
           selection.card->minor_number, selection.card->gpu_id,
           inventory.driver.string);
    CHECK_RC(rm_open(&dev, &inventory, selection.card));

    const nv_decoder_ops *ops = nv_decoder_select(NV_DECODE_CODEC_MPEG2,
                                                  &dev->profile, false);
    if (!ops) {
        fprintf(stderr, "no MPEG-2 decoder backend for this GPU\n");
        rc = 1;
        goto out;
    }
    if (ops != &nv_mpeg2_nvdec_ops) {
        printf("skipped: rm-timeout requires the NVDEC path, got %s\n",
               ops->name);
        rc = 77;
        goto out;
    }
    printf("backend: %s\n", ops->name);

    CHECK_RC(rm_semaphore_create(&stall, dev, 1));
    uint64_t stall_addr = 0;
    CHECK_RC(rm_semaphore_address(stall, 0, &stall_addr));

    dec = (nv_decoder){ .ops = ops, .dev = dev };
    CHECK_RC(nv_decoder_start(&dec));

    /* A host semaphore acquire that is never released stalls the channel
     * before the NVDEC completion release at the end of the pushbuffer. */
    uint32_t words[16];
    nv_cmd_writer writer;
    channel_writer_init(&writer, words, sizeof words / sizeof *words);
    CHECK_RC(channel_encode_semaphore(dec.channel, &writer, 0,
                                      dec.channel->ops->host_semaphore,
                                      NV_SEM_ACQUIRE, stall_addr,
                                      0x12345678u));
    nv_bindings bindings = { .output = NV_OUTPUT_DIRECT };

    printf("submitting stalled channel; waiting for timeout...\n");
    job = nv_job_create();
    CHECK(job);
    CHECK_RC(nvdec_submit(&dec, &writer, &bindings, job));
    int32_t decode_rc = nv_fence_wait(&job->completion, 2000);
    if (decode_rc) {
        nv_channel *queued[] = {dec.channel};
        nv_decoder_cancel(&dec, queued, 1);
    }
    printf("completion wait returned %d (%s), failed=%d opened=%d quarantined=%d\n",
           decode_rc, rm_error_string(decode_rc), dec.failed, dec.opened,
           dec.quarantined);
    CHECK(decode_rc == -ETIMEDOUT);
    CHECK(dec.failed && !dec.opened && !dec.quarantined);
    CHECK(!dec.channel && !dec.done);

    /* A fresh channel must still schedule and complete a host release. */
    fresh = (nv_decoder){ .ops = ops, .dev = dev };
    CHECK_RC(nv_decoder_start(&fresh));
    CHECK_RC(rm_semaphore_create(&done, dev, 1));
    CHECK_RC(channel_signal(fresh.channel, 0, fresh.channel->ops->host_semaphore,
                            done, 0, 7));
    CHECK_RC(rm_semaphore_wait(done, 0, 7, 2000));
    nv_decoder_close(&fresh);
    printf("channel stopped and a fresh channel completed a host release\n");
    rc = 0;

out:
    nv_job_unref(job);
    nv_decoder_close(&fresh);
    if (!dec.quarantined) {
        nv_decoder_close(&dec);
    }
    /* If stop failed, RM teardown must precede releasing detached wrappers. */
    if (dev) {
        rm_disconnect(dev);
        if (dec.quarantined) {
            nv_decoder_guard_release(&dec.guard);
        }
        rm_device_free(dev);
    }
    if (done) {
        /* Safe after rm_disconnect: wrapper cleanup skips RM calls. */
        rm_semaphore_destroy(done);
    }
    if (stall) {
        rm_semaphore_destroy(stall);
    }
    return rc;
}
