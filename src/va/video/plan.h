#ifndef NV_VIDEO_PLAN_H
#define NV_VIDEO_PLAN_H

#include <stdint.h>
#include "video/decoder.h"
#include "video/presentation.h"

enum nv_storage_action {
   NV_STORAGE_KEEP,
   NV_STORAGE_ALLOCATE,
   NV_STORAGE_SHARE,
   NV_STORAGE_DROP,
};

typedef struct nv_surface_plan {
   nv_surface_alloc presentation, reconstruction, display;
   enum nv_storage_action presentation_action, decode_action, display_action;
} nv_surface_plan;

typedef struct nv_picture_plan {
   nv_surface_plan target, display_target;
   enum nv_output_op output, clean_output;
} nv_picture_plan;

/* Planning is allocation-free. Hold all input and output locks through finish. */
int32_t nv_surface_plan_decode(const nv_presentation_policy* policy, const nv_decoder* dec, const nv_picture* pic, nv_picture_plan* plan);
int32_t nv_surface_plan_export(const nv_presentation_policy* policy, const nv_surface* surface, nv_surface_plan* plan);

/* Unchanged slots are borrowed. Changed slots hold provisional references
 * until the caller commits or discards the update. */
typedef struct nv_surface_update {
   nv_surface* surface;
   nv_surface_storage *presentation, *decode, *display;
} nv_surface_update;

int32_t nv_surface_stage_locked(nv_surface* surface, const nv_surface_plan* plan, nv_surface_update* update);
void nv_surface_finish_locked(nv_surface_update* update, bool commit);

#endif
