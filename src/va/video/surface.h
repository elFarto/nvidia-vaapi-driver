#ifndef NV_VIDEO_SURFACE_H
#define NV_VIDEO_SURFACE_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "drm/layout.h"
#include "video/fence.h"
#include "rm/decode_caps.h"
#include "rm/device.h"
#include "rm/memory.h"

enum { NV_SURFACE_MAX_OBJECTS = 2 };

typedef struct nv_surface_import_object {
   int32_t fd;              /* borrowed until the storage duplicates it */
   uint64_t size;       /* client-visible allocation size */
   uint64_t map_offset; /* offset in the internal contiguous GPU range */
   uint64_t map_size;   /* bytes mapped from the object */
} nv_surface_import_object;

typedef struct nv_surface_import {
   nv_layout layout;
   uint32_t usage; /* enum nv_surface_usage bitmask */
   uint32_t modifier_count;
   const uint64_t* modifiers; /* borrowed only while creating the surface */
   uint32_t object_count;
   bool split_planes;
   nv_surface_import_object objects[NV_SURFACE_MAX_OBJECTS];
} nv_surface_import;

typedef struct nv_surface_desc {
   uint32_t width;
   uint32_t height;
   uint32_t fourcc;
   uint32_t usage; /* enum nv_surface_usage bitmask */
   uint32_t modifier_count;
   const uint64_t* modifiers;
} nv_surface_desc;

typedef struct nv_surface_placement {
   uint64_t alignment;
   enum rm_memory_kind kind;
   uint32_t memory_flags; /* RM_MEMORY_* flags */
   bool exportable;
   bool split_planes;
   bool cpu_map;
} nv_surface_placement;

typedef struct nv_surface_alloc {
   nv_layout layout;             /* exact physical layout and DRM modifier */
   nv_surface_placement placement; /* memory domain, flags and allocation options */
} nv_surface_alloc;

typedef struct nv_surface_object {
   rm_memory* memory;
   rm_gpu_mapping gpu;
   int32_t prime_fd; /* cached export, protected by the surface lock */
} nv_surface_object;

typedef struct nv_surface_storage {
   nv_surface_alloc spec; /* immutable layout and placement in the decoder's address space */
   nv_surface_import spec_import; /* retained only while mapping an imported storage */
   nv_surface_object objects[NV_SURFACE_MAX_OBJECTS];
   rm_va_range range;  /* reserved only for multiple objects */
   rm_cpu_mapping cpu; /* single-object CPU mappings only */
   /* Protected by the owning driver's job registry lock. */
   struct nv_storage_access* accesses;
   bool quarantined;
   nv_fence last_write; /* completion fence of the latest accepted write */
   _Atomic uint32_t refs;
} nv_surface_storage;

typedef enum nv_decode_error_type {
   NV_DECODE_ERROR_NONE = 0,
   NV_DECODE_ERROR_SLICE_MISSING,
   NV_DECODE_ERROR_MB,
   NV_DECODE_ERROR_RESET,
} nv_decode_error_type;

typedef struct nv_surface_error {
   nv_decode_error_type type;
   uint32_t start_mb, end_mb, num_mb;
} nv_surface_error;

enum nv_content {
   NV_CONTENT_EMPTY,
   NV_CONTENT_PENDING,
   NV_CONTENT_READY,
   NV_CONTENT_FAILED,
};

/* CPU-only codec history shared by surface generations. The backend embeds
 * this header first. History must never retain a decoder or GPU resources. */
typedef struct nv_decode_history {
   _Atomic uint32_t refs;
} nv_decode_history;

void nv_decode_history_set(nv_decode_history** slot, nv_decode_history* history);

typedef struct nv_surface {
   rm_device* dev;
   uint32_t width;
   uint32_t height;
   uint32_t fourcc;
   uint32_t usage;
   uint32_t modifier_count;
   uint64_t* modifiers; /* owned, empty means unconstrained */
   /* Each occupied slot owns one reference, even when aliased. */
   nv_surface_storage* decode;  /* unmodified reconstruction for references */
   nv_surface_storage* display; /* optional second decoder output */
   nv_surface_storage* presentation;
   uint64_t generation;
   bool exported; /* A client has received a DMA-BUF descriptor. */
   uint64_t pending_job; /* job ID of the latest accepted write, 0 if retired */
   enum nv_content content;
   nv_decode_history* history;
   uint64_t writer_job;
   uint32_t writer_id;
   enum nv_decode_codec writer_codec; /* valid with a nonzero writer_id */
   uint32_t coded_width, coded_height; /* last reconstruction */
   bool first_field;
   uint32_t writer_sequence;
   nv_surface_error error; /* structured result of the latest accepted write */
   _Atomic uint32_t refs;
   pthread_mutex_t lock;
} nv_surface;

static inline bool nv_surface_decode_failed(const nv_surface* surface) {
   return surface && (surface->content == NV_CONTENT_FAILED || surface->error.type != NV_DECODE_ERROR_NONE);
}

int32_t surface_create(rm_device* dev, const nv_surface_desc* desc, nv_surface** out);
/* Create a complete surface and its imported presentation storage together. */
int32_t surface_import(rm_device* dev, const nv_surface_import* req, nv_surface** out);
void surface_storage_ref(nv_surface_storage* storage);
void surface_storage_unref(nv_surface_storage* storage);

static inline nv_surface_storage* surface_output_storage(const nv_surface* surface) {
   if (!surface) {
      return nullptr;
   }
   return surface->presentation ? surface->presentation : surface->display ? surface->display : surface->decode;
}
void surface_set_write_fence(nv_surface* surface, const nv_fence* fence);
void surface_set_write_fences(nv_surface* surface, const nv_fence* decode_fence, const nv_fence* display_fence, const nv_fence* presentation_fence);
bool surface_allows_modifier(const nv_surface* surface, uint64_t modifier);
int32_t surface_storage_alloc(rm_device* dev, const nv_surface_alloc* req, nv_surface_storage** out);
/* Unified memory has no separate VRAM address space: an imported
 * block-linear system-backed surface is local placement for direct decode. */
enum rm_memory_kind nv_surface_import_placement_kind(const rm_device* dev, enum rm_memory_kind kind, enum nv_image_kind image_kind);
int32_t surface_storage_import(rm_device* dev, const nv_surface_import* req, nv_surface_storage** out);
bool surface_spec_matches(const nv_surface_alloc* spec, const nv_surface_alloc* req);
void surface_ref(nv_surface* surface);
void surface_unref(nv_surface* surface);

#endif
