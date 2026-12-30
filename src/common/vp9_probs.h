#ifndef COMPAT_VP9_PROBS_H
#define COMPAT_VP9_PROBS_H

#include <stddef.h>
#include <stdint.h>
#include <classes/video/nvdec_drv.h>

enum { VP9_TX_SELECT = 4, VP9_FILTER_SWITCHABLE = 4 };

void vp9_reset_probabilities(nvdec_vp9EntropyProbs_t *probs);
int32_t vp9_update_probabilities(nvdec_vp9EntropyProbs_t *probs, const uint8_t *header,
                             size_t bytes, nvdec_vp9_pic_s *desc);
void vp9_adapt_probabilities(nvdec_vp9EntropyProbs_t *probs, const nvdec_vp9EntropyCounts_t *counts,
                             const nvdec_vp9_pic_s *desc);

#endif
