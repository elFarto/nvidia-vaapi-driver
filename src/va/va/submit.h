#ifndef NV_VA_SUBMIT_H
#define NV_VA_SUBMIT_H

#include <stdint.h>
#include "context.h"

VAStatus nv_va_submit_picture(nv_va_context* ctx, const nv_picture* pic);
/* Retire a queued job if its completion fence is ready; safe if already retired. */
int32_t nv_va_retire_job(nv_driver* drv, uint64_t job_id);
/* Drain all jobs belonging to a context or to the whole driver before teardown. */
void nv_va_drain_context_jobs(nv_driver* drv, nv_va_context* ctx);
void nv_va_drain_all_jobs(nv_driver* drv);

#endif
