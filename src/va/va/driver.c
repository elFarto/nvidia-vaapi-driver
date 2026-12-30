#include "driver.h"
#include "buffer.h"
#include "context.h"
#include "image.h"
#include "quarantine.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <va/va_drmcommon.h>

#include "drm/device.h"
#include "log.h"
#include "submit.h"

static void log_gpu_selection_error(int32_t rc, const char* nvd_gpu, const nv_drm_device_info* drm_info) {
   if (nvd_gpu) {
      switch (rc) {
         case -EINVAL:
            NV_LOG(NV_LOG_ERROR, "invalid NVD_GPU value '%s'", nvd_gpu);
            break;
         case -ERANGE:
            NV_LOG(NV_LOG_ERROR, "NVD_GPU value '%s' is out of range", nvd_gpu);
            break;
         case -ENOENT:
            NV_LOG(NV_LOG_ERROR, "NVD_GPU value '%s' matched no NVIDIA card", nvd_gpu);
            break;
         default:
            NV_LOG(NV_LOG_ERROR, "failed to select GPU: %s", strerror(-rc));
            break;
      }
      return;
   }
   if (rc == -ENOENT && drm_info) {
      NV_LOG(NV_LOG_ERROR, "DRM gpu_id 0x%x not found in card inventory", drm_info->gpu_id);
   } else if (rc == -ENODEV) {
      NV_LOG(NV_LOG_ERROR, "no NVIDIA decode GPU available");
   } else {
      NV_LOG(NV_LOG_ERROR, "failed to select NVIDIA GPU: %s", strerror(-rc));
   }
}

int32_t nv_driver_open(VADriverContextP ctx, nv_driver** out) {
   if (!ctx || !out) {
      return -EINVAL;
   }
   *out = nullptr;

   if (!ctx->drm_state) {
      NV_LOG(NV_LOG_ERROR, "no DRM state; a DRM fd is required");
      return -ENODEV;
   }
   struct drm_state* drm = ctx->drm_state;
   if (drm->fd < 0) {
      NV_LOG(NV_LOG_ERROR, "invalid DRM fd %d", drm->fd);
      return -EBADF;
   }

   char drm_driver[64] = {0};
   int32_t rc = nv_drm_driver_name(drm->fd, drm_driver, sizeof drm_driver);
   bool nvidia_fd = false;
   if (rc) {
      NV_LOG(NV_LOG_WARN, "failed to query DRM driver for fd %d: %s", drm->fd, strerror(-rc));
   } else {
      NV_LOG(NV_LOG_DEBUG, "DRM fd %d: driver %s", drm->fd, drm_driver);
      nvidia_fd = strcmp(drm_driver, "nvidia-drm") == 0;
   }

   rm_inventory inventory = {0};
   rc = rm_query_cards(&inventory);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "failed to enumerate NVIDIA cards: %s", rm_error_string(rc));
      return rc;
   }
   NV_LOG(NV_LOG_INFO, "NVIDIA driver %s, %zu card(s)", inventory.driver.string, inventory.count);

   nv_drm_device_info info = {0};
   if (nvidia_fd) {
      rc = nv_drm_device_info_query(drm->fd, inventory.driver.major, inventory.driver.minor, &info);
      if (rc) {
         NV_LOG(NV_LOG_ERROR, "failed to query NVIDIA DRM device: %s", strerror(-rc));
         return rc;
      }
      NV_LOG(NV_LOG_DEBUG, "DRM fd %d: gpu_id 0x%x, card %u, page kind %u/%u, sector %u", drm->fd, info.gpu_id, info.primary_index, info.generic_page_kind,
             info.page_kind_generation, info.sector_layout);
   }

   const char* nvd_gpu = getenv("NVD_GPU");
   nv_gpu_selection selection = {0};
   rc = nv_gpu_select(&inventory, nvidia_fd ? &info : nullptr, nvd_gpu, &selection);
   if (rc) {
      log_gpu_selection_error(rc, nvd_gpu, nvidia_fd ? &info : nullptr);
      return rc;
   }

   for (size_t i = 0; i < inventory.count; ++i) {
      const rm_card_info* card = &inventory.cards[i];
      NV_LOG(NV_LOG_DEBUG, "card %u: %s (gpu_id 0x%x)%s", card->minor_number, card->name[0] ? card->name : "name unavailable", card->gpu_id,
             card == selection.card ? " [selected]" : "");
   }

   NV_LOG(NV_LOG_INFO, "selected decode gpu_id 0x%x (minor %u) via %s; presentation %s", selection.card->gpu_id, selection.card->minor_number, selection.source,
          nv_presentation_mode_name(selection.presentation));

   rm_device* rm = nullptr;
   rc = rm_open(&rm, &inventory, selection.card);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "failed to open gpu_id 0x%x: %s", selection.card->gpu_id, rm_error_string(rc));
      return rc;
   }

   nv_drm_device_info decode_info = {0};
   bool have_decode_info = false;
   int32_t decode_fd = -1;
   int32_t drm_rc = nv_drm_open_render_node(&selection.card->pci, selection.card->gpu_id, inventory.driver.major, inventory.driver.minor, &decode_fd);
   if (!drm_rc) {
      drm_rc = nv_drm_device_info_query(decode_fd, inventory.driver.major, inventory.driver.minor, &decode_info);
      close(decode_fd);
      have_decode_info = drm_rc == 0;
   }
   if (!have_decode_info && nvidia_fd && selection.presentation == NV_PRESENTATION_SAME_GPU) {
      decode_info = info;
      have_decode_info = true;
   }
   if (!have_decode_info) {
      NV_LOG(NV_LOG_WARN, "failed to query decode DRM device metadata; native modifier unavailable");
   }

   nv_decode_caps decode_caps = {0};
   rc = rm_decode_caps_query(rm, &decode_caps);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "no decode capabilities for decoder %#x: %s", rm->profile.decoder, rm_error_string(rc));
      rm_close(rm);
      return rc;
   }

   nv_presentation_policy presentation;
   const char* split = getenv("NVD_SPLIT_PLANES");
   nv_presentation_init(&presentation, rm, selection.presentation, nvidia_fd ? &info : nullptr, split && !strcmp(split, "1"));

   rm->profile.surface_formats = nv_presentation_formats(&rm->profile, &decode_caps, presentation.kind != RM_MEMORY_KIND_LOCAL);
   nv_va_profiles profiles = {0};
   bool needs_copy = selection.presentation == NV_PRESENTATION_FOREIGN || presentation.linear_only;
   rc = nv_va_profiles_resolve(&profiles, &rm->profile, &decode_caps, needs_copy);
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "failed to resolve VA profiles: %s", rm_error_string(rc));
      rm_close(rm);
      return rc;
   }

   nv_driver* drv = calloc(1, sizeof *drv);
   if (!drv) {
      rm_close(rm);
      return -ENOMEM;
   }
   drv->drm_fd = drm->fd;
   drv->decode_info = decode_info;
   drv->have_decode_info = have_decode_info;
   const char* wait = getenv("NVD_WAIT_ON_END_PICTURE");
   drv->wait_on_end_picture = wait && strcmp(wait, "0") != 0;
   drv->presentation = presentation;
   if (drv->presentation.split_planes) {
      NV_LOG(NV_LOG_INFO, "using separate DMA-BUF objects for tiled NV12 planes");
   }
   drv->decode_minor_number = selection.card->minor_number;
   drv->gpu_source = selection.source;
   drv->rm = rm;
   drv->profiles = profiles;
   drv->export_drm_fd = -1;
   pthread_mutex_init(&drv->lock, nullptr);
   pthread_mutex_init(&drv->export_lock, nullptr);
   rc = nv_copy_init(&drv->copy, rm);
   if (!rc) {
      rc = nv_va_surface_pool_init(&drv->surfaces, drv);
   }
   if (rc) {
      NV_LOG(NV_LOG_ERROR, "failed to initialise surface pool: %s", strerror(-rc));
      if (drv->copy.dev) {
         nv_copy_close(&drv->copy);
      }
      pthread_mutex_destroy(&drv->export_lock);
      pthread_mutex_destroy(&drv->lock);
      rm_close(rm);
      free(drv);
      return rc;
   }

   NV_LOG(NV_LOG_DEBUG, "arch %#x implementation %#x FIFO %#x USERMODE %#x, engine/class: decode %#x/%#x copy %#x/%#x reconstruction %#x/%#x presentation %#x/%#x",
          rm->profile.architecture, rm->profile.implementation, rm->profile.fifo, rm->profile.usermode,
          rm->profile.engine, rm->profile.decoder, rm->profile.copy_engine, rm->profile.copy_class, rm->profile.reconstruction_engine,
          rm->profile.reconstruction_class, rm->profile.presentation_engine, rm->profile.presentation_class);
   NV_LOG(NV_LOG_INFO, "opened gpu_id 0x%x: FIFO %#x, decoder 0x%x, driver %u; presentation %s",
          selection.card->gpu_id, rm->profile.fifo, rm->profile.decoder, rm->driver.major,
          nv_presentation_mode_name(selection.presentation));
   if (rm->unified_memory) {
      NV_LOG(NV_LOG_INFO, "unified memory GPU: local allocations use system memory%s", rm->fully_coherent ? " (fully coherent)" : "");
   }
   NV_LOG(NV_LOG_DEBUG, "resolved %u VA profile(s)", profiles.count);
   *out = drv;
   return 0;
}

int32_t nv_driver_export_drm_fd(nv_driver* drv) {
   pthread_mutex_lock(&drv->export_lock);
   int32_t fd = drv->export_drm_fd;
   if (fd < 0) {
      int32_t rc = nv_drm_open_render_node(&drv->rm->card.pci, drv->rm->card.gpu_id, drv->rm->driver.major, drv->rm->driver.minor, &fd);
      if (rc) {
         fd = rc;
      } else {
         drv->export_drm_fd = fd;
      }
   }
   pthread_mutex_unlock(&drv->export_lock);
   return fd;
}

void nv_driver_close(nv_driver* drv) {
   if (!drv) {
      return;
   }
   if (drv->export_drm_fd >= 0) {
      close(drv->export_drm_fd);
   }
   nv_va_drain_all_jobs(drv);
   nv_va_pool_fini(&drv->contexts, nv_va_context_free);
   nv_job_registry_fini(&drv->jobs);
   nv_va_pool_fini(&drv->images, nv_va_image_free);
   nv_va_pool_fini(&drv->buffers, nv_va_buffer_free);
   nv_va_pool_fini(&drv->configs, free);
   nv_va_surface_pool_fini(&drv->surfaces);
   bool copy_quarantined = nv_copy_context_quarantined(&drv->copy);
   if (!copy_quarantined) {
      nv_copy_close(&drv->copy);
   }
   if (drv->rm) {
      rm_disconnect(drv->rm);
      nv_quarantine_release_all(drv);
      if (copy_quarantined) {
         nv_copy_close(&drv->copy);
      }
      rm_device_free(drv->rm);
   } else {
      nv_quarantine_release_all(drv);
      if (copy_quarantined) {
         nv_copy_close(&drv->copy);
      }
   }
   pthread_mutex_destroy(&drv->export_lock);
   pthread_mutex_destroy(&drv->lock);
   free(drv);
}
