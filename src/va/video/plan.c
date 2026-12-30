#include "plan.h"

#include <errno.h>
#include <stdint.h>

/* Both callers must honour a destination already handed to a client.
 * A fresh surface can also reuse a compatible exportable reconstruction. */
static nv_surface_storage* visible_image(const nv_surface* surface) {
   return surface->display ? surface->display : surface->decode;
}

static int32_t fixed_presentation(const nv_surface* surface, nv_surface_alloc* out) {
   const nv_surface_alloc* spec = &surface->presentation->spec;
   if (!spec->placement.exportable || spec->layout.fourcc != surface->fourcc ||
       !nv_layout_covers(&spec->layout, surface->width, surface->height) ||
       !surface_allows_modifier(surface, spec->layout.modifier)) {
      return -ENOTSUP;
   }
   /* Export the VA surface extent even if the backing image is larger. */
   *out = *spec;
   out->layout.width = surface->width;
   out->layout.height = surface->height;
   return 0;
}

static int32_t presentation_option(const nv_presentation_policy* policy, const nv_surface* surface, uint32_t index, nv_surface_alloc* out) {
   if (surface->presentation) {
      if (index) {
         return -ENOENT;
      }
      return fixed_presentation(surface, out);
   }
   return nv_presentation_candidate(policy, surface, index, out);
}

static enum nv_storage_action presentation_action(const nv_surface* surface, const nv_surface_alloc* alloc) {
   if (surface->presentation) {
      return NV_STORAGE_KEEP;
   }
   const nv_surface_storage* visible = visible_image(surface);
   return visible && surface_spec_matches(&visible->spec, alloc) ? NV_STORAGE_SHARE : NV_STORAGE_ALLOCATE;
}

static int32_t plan_presentation(const nv_presentation_policy* policy, const nv_surface* surface, nv_surface_plan* plan) {
   *plan = (nv_surface_plan){0};
   int32_t rc = -ENOTSUP;
   for (uint32_t i = 0;; ++i) {
      int32_t candidate_rc = presentation_option(policy, surface, i, &plan->presentation);
      if (!candidate_rc) {
         rc = 0;
         break;
      }
      if (candidate_rc == -ENOENT) {
         return rc;
      }
      rc = candidate_rc;
   }
   plan->presentation_action = presentation_action(surface, &plan->presentation);
   return 0;
}

int32_t nv_surface_plan_export(const nv_presentation_policy* policy, const nv_surface* surface, nv_surface_plan* plan) {
   if (nv_surface_decode_failed(surface)) {
      return -EIO;
   }
   int32_t rc = plan_presentation(policy, surface, plan);
   if (rc) {
      return rc;
   }
   /* Until standalone conversion exists, never export blank storage for
    * a picture whose only copy is in a private reconstruction. */
   if (visible_image(surface) && plan->presentation_action == NV_STORAGE_ALLOCATE) {
      return -ENOTSUP;
   }
   return 0;
}

/* Only the final image for this client surface may alias presentation.
 * An intermediate must be distinct even if its allocation spec matches. */
static int32_t plan_slot(const nv_picture* pic, const nv_surface* surface, const nv_surface_plan* plan, const nv_surface_storage* current,
                         const nv_surface_alloc* spec, bool direct, enum nv_storage_action* action) {
   const nv_surface_storage* published = plan->presentation_action == NV_STORAGE_SHARE ? visible_image(surface) : surface->presentation;
   if (!spec->layout.fourcc) {
      *action = current ? NV_STORAGE_DROP : NV_STORAGE_KEEP;
   } else if (!nv_layout_covers(&spec->layout, pic->coded.width, pic->coded.height)) {
      return -EINVAL;
   } else if (direct) {
      if (!surface_spec_matches(&plan->presentation, spec)) {
         return -EINVAL;
      }
      *action = current && current == published ? NV_STORAGE_KEEP : NV_STORAGE_SHARE;
   } else if (!current || current == published || !surface_spec_matches(&current->spec, spec)) {
      *action = NV_STORAGE_ALLOCATE;
   }
   if (pic->part == NV_SECOND_FIELD && *action != NV_STORAGE_KEEP) {
      return -EINVAL;
   }
   return 0;
}

static int32_t plan_outputs(const nv_picture* pic, const nv_surface* surface, nv_surface_plan* plan, enum nv_output_op output) {
   bool direct = output == NV_OUTPUT_DIRECT;
   bool display = plan->display.layout.fourcc != 0;
   int32_t rc = plan_slot(pic, surface, plan, surface->decode, &plan->reconstruction, direct && !display, &plan->decode_action);
   if (rc) {
      return rc;
   }
   return plan_slot(pic, surface, plan, surface->display, &plan->display, direct && display, &plan->display_action);
}

static int32_t try_decode_candidate(const nv_decoder* dec, const nv_picture* pic, const nv_surface* target, const nv_surface* display,
                                    const nv_surface_alloc* target_presentation, const nv_surface_alloc* display_presentation, nv_picture_plan* plan) {
   nv_picture_plan candidate = {0};
   candidate.target.presentation = *target_presentation;
   candidate.target.presentation_action = presentation_action(target, target_presentation);
   if (display) {
      candidate.display_target.presentation = *display_presentation;
      candidate.display_target.presentation_action = presentation_action(display, display_presentation);
   }
   nv_decode_plan decode = {0};
   int32_t rc = dec->ops->plan(dec, pic, &candidate.target.presentation, display ? &candidate.display_target.presentation : nullptr, &decode);
   if (rc) {
      return rc;
   }
   if (!decode.reconstruction.layout.fourcc || (display && !decode.display.layout.fourcc)) {
      return -EINVAL;
   }
   candidate.output = decode.output;
   candidate.clean_output = decode.clean_output;
   candidate.target.reconstruction = decode.reconstruction;
   if (display) {
      candidate.display_target.display = decode.display;
      rc = plan_outputs(pic, display, &candidate.display_target, decode.output);
      if (rc) {
         return rc;
      }
   } else {
      candidate.target.display = decode.display;
   }
   rc = plan_outputs(pic, target, &candidate.target, display ? decode.clean_output : decode.output);
   if (rc) {
      return rc;
   }
   for (uint32_t i = 0; i < NV_MAX_REFERENCES; ++i) {
      const nv_surface* ref = pic->refs[i];
      if (ref && (ref == target || ref == display || !ref->decode ||
                  !dec->ops->reference_compatible(pic->coded, &decode.reconstruction, nv_surface_coded(ref), &ref->decode->spec))) {
         return -EINVAL;
      }
   }
   *plan = candidate;
   return 0;
}

int32_t nv_surface_plan_decode(const nv_presentation_policy* policy, const nv_decoder* dec, const nv_picture* pic, nv_picture_plan* plan) {
   const nv_surface *target = pic->target, *display = pic->display_target;
   if (!target || target == display || (display && display->dev != target->dev)) {
      return -EINVAL;
   }
   int32_t last = -ENOTSUP;
   for (uint32_t ti = 0;; ++ti) {
      nv_surface_alloc target_alloc;
      int32_t rc = presentation_option(policy, target, ti, &target_alloc);
      if (rc == -ENOENT) {
         break;
      }
      if (rc) {
         last = rc;
         continue;
      }
      if (!display) {
         rc = try_decode_candidate(dec, pic, target, nullptr, &target_alloc, nullptr, plan);
         if (!rc) {
            return 0;
         }
         last = rc;
         continue;
      }
      for (uint32_t di = 0;; ++di) {
         nv_surface_alloc display_alloc;
         int32_t drc = presentation_option(policy, display, di, &display_alloc);
         if (drc == -ENOENT) {
            break;
         }
         if (drc) {
            last = drc;
            continue;
         }
         rc = try_decode_candidate(dec, pic, target, display, &target_alloc, &display_alloc, plan);
         if (!rc) {
            return 0;
         }
         last = rc;
      }
   }
   return last;
}

static int32_t stage_slot(rm_device* dev, enum nv_storage_action action, const nv_surface_alloc* spec, nv_surface_storage* shared, nv_surface_storage** slot) {
   switch (action) {
      case NV_STORAGE_KEEP:
         return 0;
      case NV_STORAGE_DROP:
         *slot = nullptr;
         return 0;
      case NV_STORAGE_SHARE:
         if (!shared) {
            return -EINVAL;
         }
         surface_storage_ref(shared);
         *slot = shared;
         return 0;
      case NV_STORAGE_ALLOCATE:
         return surface_storage_alloc(dev, spec, slot);
   }
   return -EINVAL;
}

int32_t nv_surface_stage_locked(nv_surface* surface, const nv_surface_plan* plan, nv_surface_update* update) {
   *update = (nv_surface_update){
       .surface = surface,
       .presentation = surface->presentation,
       .decode = surface->decode,
       .display = surface->display,
   };
   int32_t rc = stage_slot(surface->dev, plan->presentation_action, &plan->presentation, visible_image(surface), &update->presentation);
   if (!rc) {
      rc = stage_slot(surface->dev, plan->decode_action, &plan->reconstruction, update->presentation, &update->decode);
   }
   if (!rc) {
      rc = stage_slot(surface->dev, plan->display_action, &plan->display, update->presentation, &update->display);
   }
   if (rc) {
      nv_surface_finish_locked(update, false);
   }
   return rc;
}

static void finish_slot(nv_surface_storage** slot, nv_surface_storage* next, bool commit) {
   if (*slot == next) {
      return;
   }
   if (commit) {
      surface_storage_unref(*slot);
      *slot = next;
   } else {
      surface_storage_unref(next);
   }
}

void nv_surface_finish_locked(nv_surface_update* update, bool commit) {
   nv_surface* surface = update->surface;
   if (commit && surface->decode != update->decode) {
      nv_decode_history_set(&surface->history, nullptr);
      surface->writer_job = 0;
      surface->writer_id = 0;
   }
   finish_slot(&surface->decode, update->decode, commit);
   finish_slot(&surface->display, update->display, commit);
   finish_slot(&surface->presentation, update->presentation, commit);
}
