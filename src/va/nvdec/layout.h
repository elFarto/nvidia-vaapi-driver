#ifndef NV_DECODE_LAYOUT_H
#define NV_DECODE_LAYOUT_H

#include <stdint.h>
#include "video/decoder.h"

bool nv_decode_two_plane_layout(const nv_layout* layout, nv_dimensions coded);
bool nv_decode_nv12_layout(const nv_picture* pic, const nv_surface_alloc* dst);
bool nv_decode_yuv_layout(const nv_picture* pic, const nv_surface_alloc* dst);
uint64_t nv_decode_modifier(const nv_decoder* dec, uint8_t gob_height);
bool nv_decode_local_modifier_matches(const nv_decoder* dec, const nv_layout* layout);
nv_surface_alloc nv_decode_private_image(const nv_decoder* dec, const nv_layout* layout, enum nv_image_kind kind);
int32_t nv_decode_private_layout(const nv_decoder* dec, uint32_t width, uint32_t height, uint32_t fourcc, nv_surface_alloc* out);
int32_t nv_decode_private_layout_from(const nv_decoder* dec, const nv_layout* dst, uint32_t fourcc, nv_surface_alloc* out);
bool nv_decode_matching_reference(nv_dimensions coded, const nv_surface_alloc* target, nv_dimensions ref_coded, const nv_surface_alloc* ref);
bool nv_decode_scaled_reference(nv_dimensions coded, const nv_surface_alloc* target, nv_dimensions ref_coded, const nv_surface_alloc* ref);

#endif
