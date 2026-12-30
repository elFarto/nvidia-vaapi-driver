#ifndef NV_RM_PROFILE_H
#define NV_RM_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct rm_device rm_device;

#define RM_MAX_CLASSES 256u
#define RM_MAX_ENGINES 128u

/* Plain data selected from the advertised card capabilities. */
typedef struct rm_profile {
   uint32_t architecture, implementation; /* Diagnostics only. */
   uint32_t fifo, usermode, decoder, engine, copy_class, copy_engine;
   uint32_t reconstruction_engine, presentation_engine;
   uint32_t reconstruction_class; /* Separate MSPDEC channel on GK104. */
   uint32_t presentation_class;   /* Optional MSPPP channel on GK104. */
   bool virtual_ranges;
   bool copy_caps_known, copy_nonpipelined_bl, copy_sysmem;
   uint32_t surface_formats; /* Bits indexed by nv_format_table(). */
   uint32_t max_surface_width;
   uint32_t max_surface_height;
} rm_profile;

bool rm_profile_supports_fourcc(const rm_profile* profile, uint32_t fourcc);

typedef struct rm_engine_caps {
   uint32_t type;
   uint32_t class_count;
   uint32_t classes[RM_MAX_CLASSES];
} rm_engine_caps;

/* Snapshot of the device queries used for profile selection. */
typedef struct rm_capabilities {
   uint32_t classes[RM_MAX_CLASSES];
   uint32_t class_count;
   rm_engine_caps engines[RM_MAX_ENGINES];
   uint32_t engine_count;
   uint32_t architecture;
   uint32_t implementation;
} rm_capabilities;

int32_t rm_gpu_query_capabilities(rm_device* dev, rm_capabilities* out);
int32_t rm_profile_select(const rm_capabilities* caps, rm_profile* out);
int32_t rm_profile_query(rm_device* dev, rm_profile* out);

#endif
