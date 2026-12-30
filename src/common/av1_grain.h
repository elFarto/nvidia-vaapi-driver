#ifndef NV_COMMON_AV1_GRAIN_H
#define NV_COMMON_AV1_GRAIN_H

#include <stdbool.h>
#include <stdint.h>

#include <classes/video/nvdec_drv.h>

/* Parsed AV1 film-grain frame parameters with signed AR coefficients. */
typedef struct nv_av1_grain_params {
   bool apply_grain;
   bool overlap_flag;
   bool clip_to_restricted_range;
   bool chroma_scaling_from_luma;
   uint16_t grain_seed;
   uint8_t num_y_points;
   uint8_t point_y_value[14];
   uint8_t point_y_scaling[14];
   uint8_t num_cb_points;
   uint8_t point_cb_value[10];
   uint8_t point_cb_scaling[10];
   uint8_t num_cr_points;
   uint8_t point_cr_value[10];
   uint8_t point_cr_scaling[10];
   uint8_t grain_scaling_minus_8;
   uint8_t ar_coeff_lag;
   int8_t ar_coeffs_y[24];
   int8_t ar_coeffs_cb[25];
   int8_t ar_coeffs_cr[25];
   uint8_t ar_coeff_shift_minus_6;
   uint8_t grain_scale_shift;
   uint8_t cb_mult;
   uint8_t cb_luma_mult;
   uint16_t cb_offset;
   uint8_t cr_mult;
   uint8_t cr_luma_mult;
   uint16_t cr_offset;
} nv_av1_grain_params;

bool nv_av1_grain_params_valid(const nv_av1_grain_params* grain);
void nv_av1_prepare_grain(const nv_av1_grain_params* grain, uint32_t depth, av1_fgs_cfg_t* config,
                          AV1FilmGrainMemory* memory);

#endif
