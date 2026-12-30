#ifndef NV_COMMON_NVDEC_CAPS_H
#define NV_COMMON_NVDEC_CAPS_H

#include <stdbool.h>
#include <stdint.h>

/* NV0080_CTRL_CMD_NVDEC_GET_CAPS returns an 8-byte capsTbl. These helpers
 * mirror the checks in libnvcuvid 470/620 so VA profile selection and the
 * historical compatibility reporter agree on product capabilities. */
enum { NV_NVDEC_CAPS_BYTES = 8 };

static inline bool nvdec_caps_h264_disabled(const uint8_t* caps) {
   return (caps[2] & 0x01u) != 0;
}

static inline bool nvdec_caps_hevc_disabled(const uint8_t* caps) {
   return (caps[1] & 0x01u) != 0;
}

/* R470 skips this VP8 gate for C1B0. The class resolver handles that case. */
static inline bool nvdec_caps_vp8_supported(const uint8_t* caps) {
   return (caps[0] & 0x01u) && (caps[4] & 0x04u);
}

static inline bool nvdec_caps_vp9_high_supported(const uint8_t* caps) {
   return (caps[0] & 0x01u) && (caps[4] & 0x10u);
}

/* C9B0 and CFB0 per-engine disable flags in libnvcuvid 620. */
static inline bool nvdec_caps_av1_disabled(const uint8_t* caps) {
   return (caps[3] & 0x01u) != 0;
}

static inline bool nvdec_caps_vp9_disabled(const uint8_t* caps) {
   return !(caps[0] & 0x01u) || (caps[3] & 0x02u);
}

#endif
