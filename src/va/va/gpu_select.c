#include "gpu_select.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

static const rm_card_info* find_card(const rm_inventory* inventory, bool by_gpu_id, uint32_t value) {
   for (size_t i = 0; i < inventory->count; ++i) {
      const rm_card_info* card = &inventory->cards[i];
      if ((by_gpu_id && card->gpu_id == value) || (!by_gpu_id && card->minor_number == value)) {
         return card;
      }
   }
   return nullptr;
}

static int32_t parse_nvd_gpu(const char* text, bool* by_gpu_id, uint32_t* value) {
   if (!text || !text[0]) {
      return -EINVAL;
   }

   const char* p = text;
   uint32_t parsed = 0;
   if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
      p += 2;
      if (!p[0]) {
         return -EINVAL;
      }
      for (; *p; ++p) {
         uint32_t digit = 0;
         if (*p >= '0' && *p <= '9') {
            digit = (uint32_t)(*p - '0');
         } else if (*p >= 'a' && *p <= 'f') {
            digit = (uint32_t)(*p - 'a') + 10;
         } else if (*p >= 'A' && *p <= 'F') {
            digit = (uint32_t)(*p - 'A') + 10;
         } else {
            return -EINVAL;
         }
         if (parsed > (UINT32_MAX - digit) / 16) {
            return -ERANGE;
         }
         parsed = parsed * 16 + digit;
      }
      *by_gpu_id = true;
      *value = parsed;
      return 0;
   }

   for (; *p; ++p) {
      if (*p < '0' || *p > '9') {
         return -EINVAL;
      }
      uint32_t digit = (uint32_t)(*p - '0');
      if (parsed > (UINT32_MAX - digit) / 10) {
         return -ERANGE;
      }
      parsed = parsed * 10 + digit;
   }
   *by_gpu_id = false;
   *value = parsed;
   return 0;
}

int32_t nv_gpu_select(const rm_inventory* inventory, const nv_drm_device_info* drm_info, const char* nvd_gpu, nv_gpu_selection* out) {
   if (!inventory || !out) {
      return -EINVAL;
   }
   *out = (nv_gpu_selection){0};
   if (inventory->count > (size_t)NV_MAX_DEVICES) {
      return -EINVAL;
   }

   bool by_gpu_id = false;
   uint32_t value = 0;
   if (nvd_gpu) {
      int32_t rc = parse_nvd_gpu(nvd_gpu, &by_gpu_id, &value);
      if (rc) {
         return rc;
      }
   }

   if (inventory->count == 0) {
      return nvd_gpu ? -ENOENT : -ENODEV;
   }

   if (!nvd_gpu) {
      if (drm_info) {
         const rm_card_info* card = find_card(inventory, true, drm_info->gpu_id);
         if (!card) {
            return -ENOENT;
         }
         *out = (nv_gpu_selection){
             .card = card,
             .presentation = NV_PRESENTATION_SAME_GPU,
             .source = "drm-fd",
         };
      } else {
         *out = (nv_gpu_selection){
             .card = &inventory->cards[0],
             .presentation = NV_PRESENTATION_FOREIGN,
             .source = "first",
         };
      }
      return 0;
   }

   const rm_card_info* card = find_card(inventory, by_gpu_id, value);
   if (!card) {
      return -ENOENT;
   }
   nv_presentation_mode presentation = NV_PRESENTATION_FOREIGN;
   if (drm_info) {
      presentation = drm_info->gpu_id == card->gpu_id ? NV_PRESENTATION_SAME_GPU : NV_PRESENTATION_OTHER_NVIDIA;
   }
   *out = (nv_gpu_selection){
       .card = card,
       .presentation = presentation,
       .source = by_gpu_id ? "env:gpu_id" : "env:minor",
   };
   return 0;
}

const char* nv_presentation_mode_name(nv_presentation_mode mode) {
   switch (mode) {
      case NV_PRESENTATION_SAME_GPU:
         return "same-gpu";
      case NV_PRESENTATION_OTHER_NVIDIA:
         return "other-nvidia";
      case NV_PRESENTATION_FOREIGN:
         return "foreign";
      default:
         return "unknown";
   }
}
