#ifndef NV_COMMON_AV1_CDF_H
#define NV_COMMON_AV1_CDF_H

#include <stddef.h>
#include <stdint.h>

enum { NV_AV1_CDF_BYTES = 0x3000 };

/* Returns the packed NVDEC default coefficient tables for an AV1 default
 * quantizer category (0..3), or nullptr when that category is unavailable. */
const uint8_t* nv_av1_default_cdf(uint32_t category);

#endif
