#ifndef NV_VA_FOURCC_H
#define NV_VA_FOURCC_H

#include <va/va.h>

/* libva defines P208 and the packed 4:2:2 formats but not the semiplanar
 * P210/P212 VA names. Keep guarded local definitions matching DRM. */
#ifndef VA_FOURCC_P208
#define VA_FOURCC_P208 VA_FOURCC('P', '2', '0', '8')
#endif
#ifndef VA_FOURCC_P210
#define VA_FOURCC_P210 VA_FOURCC('P', '2', '1', '0')
#endif
#ifndef VA_FOURCC_P212
#define VA_FOURCC_P212 VA_FOURCC('P', '2', '1', '2')
#endif
#ifndef VA_FOURCC_Q416
#define VA_FOURCC_Q416 VA_FOURCC('Q', '4', '1', '6')
#endif
/* Semiplanar 4:4:4 VA names matching the NVIDIA/DRM formats. */
#ifndef VA_FOURCC_NV24
#define VA_FOURCC_NV24 VA_FOURCC('N', 'V', '2', '4')
#endif
#ifndef VA_FOURCC_P410
#define VA_FOURCC_P410 VA_FOURCC('P', '4', '1', '0')
#endif
#ifndef VA_FOURCC_P412
#define VA_FOURCC_P412 VA_FOURCC('P', '4', '1', '2')
#endif

#endif
