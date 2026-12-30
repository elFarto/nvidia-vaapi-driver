#ifndef NV_NVDEC_H
#define NV_NVDEC_H

#include <stdbool.h>
#include <stdint.h>

#include <classes/video/nvdec_drv.h>

#include "video/decoder.h"

typedef struct nvdec_features {
   bool new_h264;
   bool extended_setup;
   bool wide_addresses;
   bool scratch_4dc;
   bool intra_top;
   bool always_set_display;
   uint8_t layout_8bit, layout_high_depth;
} nvdec_features;

const nvdec_features* nvdec_features_for_class(uint32_t decoder);

static inline uint8_t nvdec_output_layout(const nvdec_features* features, uint32_t bit_depth) {
   return bit_depth == 8 ? features->layout_8bit : features->layout_high_depth;
}

enum { NVDEC_SUBCHANNEL = 2 };
/* NVDEC SEMAPHORE_D releases a four-word structure, so every independent
 * fence starts a new four-word group in the shared semaphore. */
enum {
   NVDEC_DECODED = 0,
   NVDEC_COPIED = 4,
   NVDEC_CLEARED = 8,
   NVDEC_HOST_GATE = 12,
   NVDEC_FENCE_SLOTS = 16,
};
_Static_assert(NVDEC_DECODED % 4 == 0 && NVDEC_COPIED % 4 == 0 && NVDEC_CLEARED % 4 == 0 && NVDEC_HOST_GATE % 4 == 0,
               "NVDEC fence slots are four-word aligned");

typedef struct nvdec_status_check {
   const nvdec_status_s* status;
   uint32_t expected;
   bool check_expected;
   bool skip_expected;
   bool allow_error8;
   bool require_nonzero;
} nvdec_status_check;

int32_t nvdec_check_status(const nvdec_status_check* check);

bool nvdec_probe_nv12(const rm_profile* profile, bool cross_gpu);
int32_t nvdec_plan_semiplanar(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, uint32_t fourcc,
                              nv_decode_plan* out);
int32_t nvdec_plan_semiplanar_max(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                                  uint32_t fourcc, uint8_t max_gob_height, nv_decode_plan* out);
int32_t nvdec_plan_444(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, uint8_t bit_depth,
                       nv_decode_plan* out);
int32_t nvdec_plan_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, nv_decode_plan* out);
int32_t nvdec_plan_display(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst, uint32_t fourcc,
                           nv_decode_plan* out);
int32_t nvdec_plan_display_nv12(const nv_decoder* dec, const nv_picture* pic, const nv_surface_alloc* dst, const nv_surface_alloc* display_dst,
                                nv_decode_plan* out);
int32_t nvdec_open(nv_decoder* dec, uint32_t application);
int32_t nvdec_open_desc(nv_decoder* dec, uint32_t application, const nv_channel_desc* desc);
int32_t nvdec_submit(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings, nv_job* job);
/* Wait for an external host gate before the decode executes. */
int32_t nvdec_submit_with_host_gate(nv_decoder* dec, const nv_cmd_writer* writer, const nv_bindings* bindings, nv_job* job);
int32_t nvdec_method(nv_cmd_writer* writer, uint32_t method, uint32_t value);
int32_t nvdec_address(nv_cmd_writer* writer, uint32_t method, uint64_t address, bool wide);

#endif
