#ifndef NV_VIDEO_SUBMIT_H
#define NV_VIDEO_SUBMIT_H

#include <stdint.h>
#include "video/plan.h"

typedef struct nv_picture_update {
   nv_surface_update target, display_target;
} nv_picture_update;

/* Both client outputs commit or roll back while all surfaces are locked. */
int32_t nv_prepare_picture_locked(const nv_presentation_policy* policy, const nv_decoder* dec, const nv_picture* pic, nv_bindings* bindings,
                                  nv_picture_update* update);
void nv_finish_picture_locked(nv_picture_update* update, bool commit);

#endif
