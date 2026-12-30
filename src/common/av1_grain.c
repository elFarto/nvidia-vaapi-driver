#include "av1_grain.h"
#include "av1_gaussian.h"

#include <stdint.h>
#include <string.h>

enum {
   LUMA_WIDTH = 82,
   LUMA_HEIGHT = 73,
   CHROMA_WIDTH = 44,
   CHROMA_HEIGHT = 38,
   GRAIN_PAD = 3,
   /* NVDEC starts its packed template at the first AV1 grain sampling position. */
   LUMA_CROP_OFFSET = 9,
   CHROMA_CROP_OFFSET = 6,
};

static int32_t round_shift(int32_t value, uint32_t shift) {
   return (value + (1 << (shift - 1))) >> shift;
}

static void scaling_lut(uint8_t table[256], const uint8_t* x, const uint8_t* y, uint32_t count) {
   if (!count) {
      memset(table, 0, 256);
      return;
   }
   memset(table, y[0], x[0]);
   for (uint32_t i = 1; i < count; ++i) {
      int32_t span = x[i] - x[i - 1];
      int32_t slope = ((int32_t)y[i] - y[i - 1]) * ((65536 + span / 2) / span);
      for (int32_t j = 0; j < span; ++j) {
         table[x[i - 1] + j] = y[i - 1] + round_shift(j * slope, 16);
      }
   }
   memset(table + x[count - 1], y[count - 1], 256 - x[count - 1]);
}

static void synthesize_template(int16_t grain[LUMA_HEIGHT][LUMA_WIDTH], int32_t width, int32_t height, uint16_t seed,
                                const int8_t* coeffs, const nv_av1_grain_params* params, uint32_t depth,
                                const int16_t luma[LUMA_HEIGHT][LUMA_WIDTH]) {
   uint32_t noise_shift = 12 - depth + params->grain_scale_shift;
   for (int32_t y = 0; y < height; ++y) {
      for (int32_t x = 0; x < width; ++x) {
         uint32_t bit = (seed ^ (seed >> 1) ^ (seed >> 3) ^ (seed >> 12)) & 1;
         seed = (seed >> 1) | (bit << 15);
         grain[y][x] = round_shift(av1_gaussian_sequence[seed >> 5], noise_shift);
      }
   }

   int32_t lag = params->ar_coeff_lag;
   int32_t center = 1 << (depth - 1);
   for (int32_t y = GRAIN_PAD; y < height; ++y) {
      for (int32_t x = GRAIN_PAD; x < width - GRAIN_PAD; ++x) {
         int32_t sum = 0;
         uint32_t pos = 0;
         for (int32_t dy = -lag; dy <= 0; ++dy) {
            int32_t end = dy == 0 ? 0 : lag + 1;
            for (int32_t dx = -lag; dx < end; ++dx) {
               sum += grain[y + dy][x + dx] * coeffs[pos++];
            }
         }
         if (luma && params->num_y_points) {
            int32_t lx = 2 * x - GRAIN_PAD, ly = 2 * y - GRAIN_PAD;
            int32_t average = round_shift(luma[ly][lx] + luma[ly][lx + 1] + luma[ly + 1][lx] + luma[ly + 1][lx + 1], 2);
            sum += average * coeffs[pos];
         }
         int32_t value = grain[y][x] + round_shift(sum, params->ar_coeff_shift_minus_6 + 6);
         grain[y][x] = value < -center ? -center : value >= center ? center - 1 : value;
      }
   }
}

static void crop_template(int16_t* output, uint32_t size, uint32_t offset, const int16_t grain[LUMA_HEIGHT][LUMA_WIDTH]) {
   for (uint32_t y = 0; y < size; ++y) {
      memcpy(output + y * size, grain[y + offset] + offset, size * sizeof *output);
   }
}

bool nv_av1_grain_params_valid(const nv_av1_grain_params* grain) {
   if (!grain || !grain->apply_grain) {
      return true;
   }
   if (grain->num_y_points > 14 || grain->num_cb_points > 10 || grain->num_cr_points > 10) {
      return false;
   }
   for (uint32_t i = 1; i < grain->num_y_points; ++i) {
      if (grain->point_y_value[i] <= grain->point_y_value[i - 1]) {
         return false;
      }
   }
   for (uint32_t i = 1; i < grain->num_cb_points; ++i) {
      if (grain->point_cb_value[i] <= grain->point_cb_value[i - 1]) {
         return false;
      }
   }
   for (uint32_t i = 1; i < grain->num_cr_points; ++i) {
      if (grain->point_cr_value[i] <= grain->point_cr_value[i - 1]) {
         return false;
      }
   }
   return grain->grain_scaling_minus_8 <= 3 && grain->ar_coeff_lag <= 3 && grain->ar_coeff_shift_minus_6 <= 3 &&
          grain->grain_scale_shift <= 3;
}

void nv_av1_prepare_grain(const nv_av1_grain_params* grain, uint32_t depth, av1_fgs_cfg_t* config,
                          AV1FilmGrainMemory* memory) {
   memset(memory, 0, sizeof *memory);
   *config = (av1_fgs_cfg_t){
       .apply_grain = 1,
       .overlap_flag = grain->overlap_flag,
       .clip_to_restricted_range = grain->clip_to_restricted_range,
       .chroma_scaling_from_luma = grain->chroma_scaling_from_luma,
       .num_y_points_b = grain->num_y_points != 0,
       .num_cb_points_b = grain->num_cb_points != 0,
       .num_cr_points_b = grain->num_cr_points != 0,
       .scaling_shift = grain->grain_scaling_minus_8 + 8,
       .sw_random_seed = grain->grain_seed,
       .cb_offset = (int16_t)((int32_t)grain->cb_offset - 256),
       .cr_offset = (int16_t)((int32_t)grain->cr_offset - 256),
       .cb_mult = (char)((int32_t)grain->cb_mult - 128),
       .cb_luma_mult = (char)((int32_t)grain->cb_luma_mult - 128),
       .cr_mult = (char)((int32_t)grain->cr_mult - 128),
       .cr_luma_mult = (char)((int32_t)grain->cr_luma_mult - 128),
   };

   int16_t luma[LUMA_HEIGHT][LUMA_WIDTH] = {0};
   scaling_lut(memory->scaling_lut_y, grain->point_y_value, grain->point_y_scaling, grain->num_y_points);
   if (grain->num_y_points) {
      synthesize_template(luma, LUMA_WIDTH, LUMA_HEIGHT, grain->grain_seed, grain->ar_coeffs_y, grain, depth, nullptr);
      crop_template(memory->cropped_luma_grain_block, 64, LUMA_CROP_OFFSET, luma);
   }

   int16_t chroma[LUMA_HEIGHT][LUMA_WIDTH];
   if (grain->chroma_scaling_from_luma) {
      memcpy(memory->scaling_lut_cb, memory->scaling_lut_y, 256);
      memcpy(memory->scaling_lut_cr, memory->scaling_lut_y, 256);
   } else {
      scaling_lut(memory->scaling_lut_cb, grain->point_cb_value, grain->point_cb_scaling, grain->num_cb_points);
      scaling_lut(memory->scaling_lut_cr, grain->point_cr_value, grain->point_cr_scaling, grain->num_cr_points);
   }
   if (grain->num_cb_points || grain->chroma_scaling_from_luma) {
      synthesize_template(chroma, CHROMA_WIDTH, CHROMA_HEIGHT, grain->grain_seed ^ 0xb524, grain->ar_coeffs_cb, grain, depth, luma);
      crop_template(memory->cropped_cb_grain_block, 32, CHROMA_CROP_OFFSET, chroma);
   }
   if (grain->num_cr_points || grain->chroma_scaling_from_luma) {
      synthesize_template(chroma, CHROMA_WIDTH, CHROMA_HEIGHT, grain->grain_seed ^ 0x49d8, grain->ar_coeffs_cr, grain, depth, luma);
      crop_template(memory->cropped_cr_grain_block, 32, CHROMA_CROP_OFFSET, chroma);
   }
}
