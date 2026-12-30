#include "profile.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>

#include <class/cl2080.h>
#include <ctrl/ctrl0080/ctrl0080gpu.h>
#include <ctrl/ctrl2080/ctrl2080ce.h>
#include <ctrl/ctrl2080/ctrl2080gpu.h>
#include <ctrl/ctrl2080/ctrl2080mc.h>

#include "channel.h"
#include "drm/layout.h"
#include "transport.h"
#include "video_classes.h"

_Static_assert(RM_MAX_CLASSES >= NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE, "class snapshot size");
_Static_assert(RM_MAX_ENGINES >= NV2080_GPU_MAX_ENGINES_LIST_SIZE, "engine snapshot size");

static bool engine_has_class(const rm_engine_caps* engine, uint32_t cls) {
   for (uint32_t i = 0; i < engine->class_count; ++i) {
      if (engine->classes[i] == cls) {
         return true;
      }
   }
   return false;
}

/* Never infer a binding from the device-wide class list. Prefer the lowest
 * supported instance of a class regardless of RM enumeration order. */
static uint32_t find_engine(const rm_capabilities* caps, uint32_t family, uint32_t cls) {
   uint32_t best = 0;
   for (uint32_t i = 0; i < caps->engine_count; ++i) {
      const rm_engine_caps* engine = &caps->engines[i];
      uint32_t type = engine->type;
      bool matches = type == family;
      if (family == NV2080_ENGINE_TYPE_COPY0) {
         matches = NV2080_ENGINE_TYPE_IS_COPY(type);
      } else if (family == NV2080_ENGINE_TYPE_NVDEC0) {
         matches = NV2080_ENGINE_TYPE_IS_NVDEC(type);
      }
      if (matches && (!best || type < best) && engine_has_class(engine, cls)) {
         best = type;
      }
   }
   return best;
}

int32_t rm_profile_select(const rm_capabilities* caps, rm_profile* out) {
   if (!caps || !out) {
      return -EINVAL;
   }
   *out = (rm_profile){0};
   rm_profile profile = {.architecture = caps->architecture, .implementation = caps->implementation};
   if (!rm_channel_select(caps, &profile)) {
      return -ENOTSUP;
   }
   for (const uint32_t* cls = nv_copy_classes; *cls; ++cls) {
      profile.copy_engine = find_engine(caps, NV2080_ENGINE_TYPE_COPY0, *cls);
      if (profile.copy_engine) {
         profile.copy_class = *cls;
         break;
      }
   }
   for (const nv_video_class* video = nv_video_classes; video->decoder; ++video) {
      profile.engine = find_engine(caps, NV2080_ENGINE_TYPE_NVDEC0, video->decoder);
      if (!profile.engine) {
         continue;
      }
      if (video->reconstruction) {
         profile.reconstruction_engine = find_engine(caps, NV2080_ENGINE_TYPE_VP, video->reconstruction);
         if (!profile.reconstruction_engine) {
            continue;
         }
         profile.reconstruction_class = video->reconstruction;
         profile.presentation_engine = find_engine(caps, NV2080_ENGINE_TYPE_PPP, video->presentation);
         if (profile.presentation_engine) {
            profile.presentation_class = video->presentation;
         }
      }
      profile.decoder = video->decoder;
      profile.max_surface_width = profile.max_surface_height = video->max_surface_size;
      *out = profile;
      return 0;
   }
   return -ENOTSUP;
}

int32_t rm_gpu_query_capabilities(rm_device* dev, rm_capabilities* out) {
   if (!dev || !out) {
      return -EINVAL;
   }
   *out = (rm_capabilities){0};

   NV2080_CTRL_MC_GET_ARCH_INFO_PARAMS arch = {0};
   int32_t rc = rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_MC_GET_ARCH_INFO, &arch, sizeof arch);
   if (!rc) {
      out->architecture = arch.architecture;
      out->implementation = arch.implementation;
   }

   NV0080_CTRL_GPU_GET_CLASSLIST_V2_PARAMS classes = {0};
   rc = rm_control(dev, dev->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2, &classes, sizeof classes);
   if (rc) {
      /* The legacy query uses an output pointer in its parameter block. */
      NV0080_CTRL_GPU_GET_CLASSLIST_PARAMS legacy = {
          .numClasses = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE,
          .classList = (NvP64)classes.classList,
      };
      rc = rm_control(dev, dev->device, NV0080_CTRL_CMD_GPU_GET_CLASSLIST, &legacy, sizeof legacy);
      classes.numClasses = legacy.numClasses;
   }
   if (rc) {
      return rc;
   }
   uint32_t class_count = classes.numClasses;
   if (class_count > NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE) {
      class_count = NV0080_CTRL_GPU_CLASSLIST_MAX_SIZE;
   }
   for (uint32_t i = 0; i < class_count; ++i) {
      out->classes[out->class_count++] = classes.classList[i];
   }

   NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS engines = {0};
   rc = rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2, &engines, sizeof engines);
   if (rc) {
      NV2080_CTRL_GPU_GET_ENGINES_PARAMS legacy = {
          .engineCount = NV2080_GPU_MAX_ENGINES_LIST_SIZE,
          .engineList = (NvP64)engines.engineList,
      };
      rc = rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES, &legacy, sizeof legacy);
      engines.engineCount = legacy.engineCount;
   }
   if (rc) {
      return rc;
   }
   uint32_t engine_count = engines.engineCount;
   if (engine_count > NV2080_GPU_MAX_ENGINES_LIST_SIZE) {
      engine_count = NV2080_GPU_MAX_ENGINES_LIST_SIZE;
   }
   for (uint32_t i = 0; i < engine_count; ++i) {
      rm_engine_caps* engine = &out->engines[out->engine_count++];
      engine->type = engines.engineList[i];
      NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS list = {
          .engineType = engine->type,
          .numClasses = RM_MAX_CLASSES,
          .classList = (NvP64)engine->classes,
      };
      rc = rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST, &list, sizeof list);
      if (rc) {
         /* An unavailable optional engine must not disable decode. */
         continue;
      }
      if (list.numClasses > RM_MAX_CLASSES) {
         return -EOVERFLOW;
      }
      engine->class_count = list.numClasses;
   }

   return 0;
}

bool rm_profile_supports_fourcc(const rm_profile* profile, uint32_t fourcc) {
   return profile && (profile->surface_formats & nv_format_bit(fourcc));
}

static void query_copy_caps(rm_device* dev, rm_profile* profile) {
   NV2080_CTRL_CE_GET_CAPS_V2_PARAMS caps = {.ceEngineType = profile->copy_engine};
   if (rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_CE_GET_CAPS_V2, &caps, sizeof caps)) {
      NV2080_CTRL_CE_GET_CAPS_PARAMS legacy = {
          .ceEngineType = profile->copy_engine,
          .capsTblSize = sizeof caps.capsTbl,
          .capsTbl = (NvP64)caps.capsTbl,
      };
      if (rm_control(dev, dev->subdevice, NV2080_CTRL_CMD_CE_GET_CAPS, &legacy, sizeof legacy)) {
         return;
      }
   }
   profile->copy_caps_known = true;
   profile->copy_nonpipelined_bl = NV2080_CTRL_CE_GET_CAP(caps.capsTbl, NV2080_CTRL_CE_CAPS_CE_SUPPORTS_NONPIPELINED_BL);
   profile->copy_sysmem = NV2080_CTRL_CE_GET_CAP(caps.capsTbl, NV2080_CTRL_CE_CAPS_CE_SYSMEM);
}

int32_t rm_profile_query(rm_device* dev, rm_profile* out) {
   if (!dev || !out) {
      return -EINVAL;
   }
   rm_capabilities* caps = malloc(sizeof *caps);
   if (!caps) {
      return -ENOMEM;
   }
   int32_t rc = rm_gpu_query_capabilities(dev, caps);
   if (!rc) {
      rc = rm_profile_select(caps, out);
   }
   if (!rc && out->copy_engine) {
      query_copy_caps(dev, out);
   }
   free(caps);
   return rc;
}
