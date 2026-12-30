#ifndef NV_VA_QUARANTINE_H
#define NV_VA_QUARANTINE_H

#include <stdint.h>
#include "video/decoder.h"
#include "video/picture.h"

typedef struct nv_driver nv_driver;

/* Retain a failed job's pinned surfaces, storages, input and detached guard. */
bool nv_quarantine_add_job(nv_driver* drv, nv_job* job, nv_decoder_guard* guard);
/* Retain storage wrappers whose GPU access could not be proven stopped, with
 * no decoder guard attached. */
bool nv_quarantine_add_storages(nv_driver* drv, nv_surface_storage* const* storages, uint32_t count);
/* Release retained wrappers after RM client teardown has quiesced the GPU. */
void nv_quarantine_release_all(nv_driver* drv);

#endif
