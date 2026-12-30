#include "vp9_probs.h"
#include "vp9_defaults.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

struct vp9_bool_decoder {
    const uint8_t *data;
    size_t bits, position;
    uint32_t range, value;
};

static uint32_t read_bool(struct vp9_bool_decoder *decoder, uint32_t probability)
{
    uint32_t split = 1 + ((decoder->range - 1) * probability >> 8);
    uint32_t bit = decoder->value >= split;
    if (bit) {
        decoder->range -= split;
        decoder->value -= split;
    } else {
        decoder->range = split;
    }
    while (decoder->range < 128) {
        decoder->range <<= 1;
        decoder->value <<= 1;
        size_t position = decoder->position++;
        if (position < decoder->bits)
            decoder->value |= (decoder->data[position / 8] >> (7 - position % 8)) & 1;
    }
    return bit;
}

static uint32_t literal(struct vp9_bool_decoder *decoder, uint32_t bits)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < bits; ++i)
        value = 2 * value + read_bool(decoder, 128);
    return value;
}

static uint32_t probability_delta(struct vp9_bool_decoder *decoder)
{
    if (!literal(decoder, 1))
        return literal(decoder, 4);
    if (!literal(decoder, 1))
        return 16 + literal(decoder, 4);
    if (!literal(decoder, 1))
        return 32 + literal(decoder, 5);
    uint32_t value = literal(decoder, 7);
    return 64 + (value < 65 ? value : 2 * value - 65 + literal(decoder, 1));
}

static int32_t recenter(int32_t value, int32_t midpoint)
{
    if (value > 2 * midpoint)
        return value;
    return value & 1 ? midpoint - (value + 1) / 2 : midpoint + value / 2;
}

static void update_probability(struct vp9_bool_decoder *decoder, uint8_t *probability)
{
    if (!read_bool(decoder, 252))
        return;
    uint32_t index = probability_delta(decoder);
    /* VP9's inverse delta map puts 7 + 13*k first, then the remaining
     * values in ascending order, with the final entry repeated. */
    uint32_t value = index < 20 ? 7 + 13 * index : index - 19 + (index - 14) / 12;
    if (index == 254)
        value = 253;
    int32_t midpoint = *probability - 1;
    *probability = midpoint <= 127 ? 1 + recenter(value, midpoint) :
                                    255 - recenter(value, 254 - midpoint);
}

void vp9_reset_probabilities(nvdec_vp9EntropyProbs_t *probs)
{
    memset(probs, 0, sizeof *probs);
    for (uint32_t i = 0; i < 10; ++i) {
        for (uint32_t j = 0; j < 10; ++j) {
            const uint8_t *values = key_y + 9 * (10 * i + j);
            memcpy(probs->kf_bmode_prob[i][j], values, 8);
            probs->kf_bmode_probB[i][j][0] = values[8];
        }
        memcpy(probs->kf_uv_mode_prob[i], key_uv + 9 * i, 8);
        probs->kf_uv_mode_probB[i][0] = key_uv[9 * i + 8];
    }
    for (uint32_t i = 0; i < 16; ++i) {
        memcpy(probs->a.partition_prob[0][i], key_partition + 3 * i, 3);
        memcpy(probs->a.partition_prob[1][i], inter_partition + 3 * i, 3);
    }
    memcpy(probs->a.tx8x8_prob, (uint8_t[]){100, 66}, 2);
    memcpy(probs->a.tx16x16_prob, (uint8_t[]){20, 152, 15, 101}, 4);
    memcpy(probs->a.tx32x32_prob, (uint8_t[]){3, 136, 37, 5, 52, 13}, 6);
    const uint8_t *defaults[] = {coef_4x4, coef_8x8, coef_16x16, coef_32x32};
    uint8_t (*tables[])[2][6][6][4] = {
        probs->a.probCoeffs, probs->a.probCoeffs8x8, probs->a.probCoeffs16x16, probs->a.probCoeffs32x32,
    };
    for (uint32_t tx = 0; tx < 4; ++tx) {
        const uint8_t *source = defaults[tx];
        for (uint32_t plane = 0; plane < 2; ++plane)
            for (uint32_t ref = 0; ref < 2; ++ref)
                for (uint32_t band = 0; band < 6; ++band)
                    for (uint32_t ctx = 0; ctx < (band ? 6 : 3); ++ctx) {
                        uint8_t *dest = tables[tx][plane][ref][band][ctx];
                        memcpy(dest, source, 3);
                        source += 3;
                    }
    }
    memcpy(probs->a.mbskip_probs, (uint8_t[]){192, 128, 64}, 3);
    for (uint32_t i = 0; i < 7; ++i)
        memcpy(probs->a.inter_mode_prob[i], default_inter_mode_probs + 3 * i, 3);
    for (uint32_t i = 0; i < 4; ++i) {
        memcpy(probs->a.sb_ymode_prob[i], default_if_y_probs + 9 * i, 8);
        probs->a.sb_ymode_probB[i][0] = default_if_y_probs[9 * i + 8];
    }
    for (uint32_t i = 0; i < 10; ++i) {
        memcpy(probs->a.uv_mode_prob[i], default_if_uv_probs + 9 * i, 8);
        probs->a.uv_mode_probB[i][0] = default_if_uv_probs[9 * i + 8];
    }
    memcpy(probs->a.intra_inter_prob, default_intra_inter_p, sizeof default_intra_inter_p);
    memcpy(probs->a.comp_inter_prob, default_comp_inter_p, sizeof default_comp_inter_p);
    memcpy(probs->a.comp_ref_prob, default_comp_ref_p, sizeof default_comp_ref_p);
    memcpy(probs->a.single_ref_prob, default_single_ref_p, sizeof default_single_ref_p);
    memcpy(probs->a.switchable_interp_prob, default_switchable_interp_prob, sizeof default_switchable_interp_prob);
    probs->a.nmvc = (nvdec_nmv_context){
        .joints = {32, 64, 96}, .sign = {128, 128},
        .classes = {{224, 144, 192, 168, 192, 176, 192, 198, 198, 245},
                    {216, 128, 176, 160, 176, 176, 192, 198, 198, 208}},
        .class0 = {{216}, {208}},
        .bits = {{136, 140, 148, 160, 176, 192, 224, 234, 234, 240},
                 {136, 140, 148, 160, 176, 192, 224, 234, 234, 240}},
        .class0_fp = {{{128, 128, 64}, {96, 112, 64}}, {{128, 128, 64}, {96, 112, 64}}},
        .fp = {{64, 96, 64}, {64, 96, 64}}, .class0_hp = {160, 160}, .hp = {128, 128},
    };
}

static void update_probs(struct vp9_bool_decoder *decoder, uint8_t *values, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        update_probability(decoder, &values[i]);
}

static void update_mv(struct vp9_bool_decoder *decoder, uint8_t *values, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i)
        if (read_bool(decoder, 252))
            values[i] = 2 * literal(decoder, 7) + 1;
}

int32_t vp9_update_probabilities(nvdec_vp9EntropyProbs_t *probs, const uint8_t *header,
                             size_t bytes, nvdec_vp9_pic_s *desc)
{
    if (!bytes)
        return -EINVAL;
    struct vp9_bool_decoder decoder = { header, bytes * 8, 8, 255, header[0] };
    if (literal(&decoder, 1))
        return -EINVAL;
    uint32_t mode = desc->lossless ? 0 : literal(&decoder, 2);
    if (mode == 3)
        mode += literal(&decoder, 1);
    desc->transform_mode = mode;
    if (mode == VP9_TX_SELECT) {
        for (uint32_t context = 0; context < 2; ++context)
            update_probability(&decoder, &probs->a.tx8x8_prob[context][0]);
        for (uint32_t context = 0; context < 2; ++context)
            for (uint32_t node = 0; node < 2; ++node)
                update_probability(&decoder, &probs->a.tx16x16_prob[context][node]);
        for (uint32_t context = 0; context < 2; ++context)
            for (uint32_t node = 0; node < 3; ++node)
                update_probability(&decoder, &probs->a.tx32x32_prob[context][node]);
    }


    uint8_t (*tables[])[2][6][6][4] = {
        probs->a.probCoeffs, probs->a.probCoeffs8x8, probs->a.probCoeffs16x16, probs->a.probCoeffs32x32,
    };
    for (uint32_t tx = 0; tx < 4 && tx <= mode; ++tx) {
        if (!literal(&decoder, 1))
            continue;
        for (uint32_t plane = 0; plane < 2; ++plane)
            for (uint32_t ref = 0; ref < 2; ++ref)
                for (uint32_t band = 0; band < 6; ++band)
                    for (uint32_t ctx = 0; ctx < (band ? 6 : 3); ++ctx)
                        update_probs(&decoder, tables[tx][plane][ref][band][ctx], 3);
    }
    update_probs(&decoder, probs->a.mbskip_probs, 3);
    if (!desc->keyFrame && !desc->intraOnly) {
        for (uint32_t i = 0; i < 7; ++i)
            update_probs(&decoder, probs->a.inter_mode_prob[i], 3);
        if (desc->mcomp_filter_type == VP9_FILTER_SWITCHABLE)
            update_probs(&decoder, &probs->a.switchable_interp_prob[0][0], 8);
        update_probs(&decoder, probs->a.intra_inter_prob, 4);
        const uint8_t *bias = desc->refFrameSignBias;
        if ((bias[1] != bias[2] || bias[1] != bias[3]) && literal(&decoder, 1)) {
            desc->comp_pred_mode = 1 + literal(&decoder, 1);
            uint32_t fixed = bias[1] == bias[2] ? 3 : bias[1] == bias[3] ? 2 : 1;
            desc->comp_fixed_ref = fixed;
            desc->comp_var_ref[0] = fixed == 1 ? 2 : 1;
            desc->comp_var_ref[1] = fixed == 3 ? 2 : 3;
        }
        if (desc->comp_pred_mode == 2)
            update_probs(&decoder, probs->a.comp_inter_prob, 5);
        if (desc->comp_pred_mode != 1)
            update_probs(&decoder, &probs->a.single_ref_prob[0][0], 10);
        if (desc->comp_pred_mode != 0)
            update_probs(&decoder, probs->a.comp_ref_prob, 5);
        for (uint32_t i = 0; i < 4; ++i) {
            update_probs(&decoder, probs->a.sb_ymode_prob[i], 8);
            update_probs(&decoder, probs->a.sb_ymode_probB[i], 1);
        }
        for (uint32_t i = 0; i < 16; ++i)
            update_probs(&decoder, probs->a.partition_prob[1][i], 3);
        nvdec_nmv_context *mv = &probs->a.nmvc;
        update_mv(&decoder, mv->joints, 3);
        for (uint32_t i = 0; i < 2; ++i) {
            update_mv(&decoder, &mv->sign[i], 1);
            update_mv(&decoder, mv->classes[i], 10);
            update_mv(&decoder, mv->class0[i], 1);
            update_mv(&decoder, mv->bits[i], 10);
        }
        for (uint32_t i = 0; i < 2; ++i) {
            update_mv(&decoder, &mv->class0_fp[i][0][0], 6);
            update_mv(&decoder, mv->fp[i], 3);
        }
        if (desc->allow_high_precision_mv) {
            for (uint32_t i = 0; i < 2; ++i) {
                update_mv(&decoder, &mv->class0_hp[i], 1);
                update_mv(&decoder, &mv->hp[i], 1);
            }
        }
    }
    return decoder.position > decoder.bits + 8 ? -EINVAL : 0;
}

static uint8_t merge(uint8_t prior, uint32_t left, uint32_t right, uint32_t saturation, uint32_t max_weight)
{
    uint32_t total = left + right;
    if (!total)
        return prior;
    uint32_t observed = (256 * left + total / 2) / total;
    observed = observed == 0 ? 1 : observed > 255 ? 255 : observed;
    uint32_t weight = max_weight * (total < saturation ? total : saturation) / saturation;
    return ((256 - weight) * prior + weight * observed + 128) / 256;
}

static void merge_pair(uint8_t *prob, const uint32_t counts[2])
{
    *prob = merge(*prob, counts[0], counts[1], 20, 128);
}

/* Each mask identifies the leaf symbols reached by one branch of a node. */
struct vp9_branch { uint32_t left, right; };
static const struct vp9_branch tree3[] = {{1, 6}, {2, 4}};
static const struct vp9_branch tree4[] = {{1, 14}, {2, 12}, {4, 8}};
static const struct vp9_branch intra_tree[] = {
    {1, 1022}, {512, 510}, {2, 508}, {52, 456}, {4, 48},
    {16, 32}, {8, 448}, {256, 192}, {64, 128},
};
static const struct vp9_branch mv_class_tree[] = {
    {1, 2046}, {2, 2044}, {12, 2032}, {4, 8}, {48, 1984},
    {16, 32}, {64, 1920}, {384, 1536}, {128, 256}, {512, 1024},
};

static void merge_tree(uint8_t *probs, const uint32_t *counts, const struct vp9_branch *tree, uint32_t nodes)
{
    for (uint32_t i = 0; i < nodes; ++i) {
        uint32_t left = 0, right = 0;
        for (uint32_t j = 0; j <= nodes; ++j) {
            left += (tree[i].left & (1u << j)) ? counts[j] : 0;
            right += (tree[i].right & (1u << j)) ? counts[j] : 0;
        }
        probs[i] = merge(probs[i], left, right, 20, 128);
    }
}

static void merge_intra(uint8_t probs[8], uint8_t *last, const uint32_t counts[10])
{
    uint8_t all[9];
    memcpy(all, probs, 8);
    all[8] = *last;
    merge_tree(all, counts, intra_tree, 9);
    memcpy(probs, all, 8);
    *last = all[8];
}

void vp9_adapt_probabilities(nvdec_vp9EntropyProbs_t *probs, const nvdec_vp9EntropyCounts_t *counts,
                             const nvdec_vp9_pic_s *desc)
{
    bool intra = desc->keyFrame || desc->intraOnly;
    uint32_t weight = !intra && desc->prevIsKeyFrame ? 128 : 112;
    uint8_t (*tables[])[2][6][6][4] = {
        probs->a.probCoeffs, probs->a.probCoeffs8x8, probs->a.probCoeffs16x16, probs->a.probCoeffs32x32,
    };
    const uint32_t (*tokens[])[2][6][6][4] = {
        counts->countCoeffs, counts->countCoeffs8x8, counts->countCoeffs16x16, counts->countCoeffs32x32,
    };
    for (uint32_t tx = 0; tx < 4; ++tx)
        for (uint32_t plane = 0; plane < 2; ++plane)
            for (uint32_t ref = 0; ref < 2; ++ref)
                for (uint32_t band = 0; band < 6; ++band)
                    for (uint32_t ctx = 0; ctx < (band ? 6 : 3); ++ctx) {
                        uint8_t *p = tables[tx][plane][ref][band][ctx];
                        const uint32_t *c = tokens[tx][plane][ref][band][ctx];
                        uint32_t eob = counts->countEobs[tx][plane][ref][band][ctx];
                        if (eob >= c[3])
                            p[0] = merge(p[0], c[3], eob - c[3], 24, weight);
                        p[1] = merge(p[1], c[0], c[1] + c[2], 24, weight);
                        p[2] = merge(p[2], c[1], c[2], 24, weight);
                    }
    if (intra)
        return;
    nvdec_vp9AdaptiveEntropyProbs_t *a = &probs->a;
    for (uint32_t i = 0; i < 7; ++i)
        for (uint32_t j = 0; j < 3; ++j)
            merge_pair(&a->inter_mode_prob[i][j], counts->inter_mode_counts[i][j]);
    for (uint32_t i = 0; i < 4; ++i) {
        merge_pair(&a->intra_inter_prob[i], counts->intra_inter_count[i]);
        merge_intra(a->sb_ymode_prob[i], a->sb_ymode_probB[i], counts->sb_ymode_counts[i]);
        if (desc->mcomp_filter_type == VP9_FILTER_SWITCHABLE)
            merge_tree(a->switchable_interp_prob[i], counts->switchable_interp_counts[i], tree3, 2);
    }
    for (uint32_t i = 0; i < 10; ++i)
        merge_intra(a->uv_mode_prob[i], a->uv_mode_probB[i], counts->uv_mode_counts[i]);
    for (uint32_t i = 0; i < 16; ++i)
        merge_tree(a->partition_prob[1][i], counts->partition_counts[i], tree4, 3);
    for (uint32_t i = 0; i < 5; ++i) {
        merge_pair(&a->comp_inter_prob[i], counts->comp_inter_count[i]);
        merge_pair(&a->comp_ref_prob[i], counts->comp_ref_count[i]);
        if (desc->comp_pred_mode != 1)
            for (uint32_t j = 0; j < 2; ++j)
                merge_pair(&a->single_ref_prob[i][j], counts->single_ref_count[i][j]);
    }
    for (uint32_t i = 0; i < 3; ++i)
        merge_pair(&a->mbskip_probs[i], counts->mbskip_count[i]);
    if (desc->transform_mode == VP9_TX_SELECT)
        for (uint32_t i = 0; i < 2; ++i) {
            merge_pair(a->tx8x8_prob[i], counts->tx8x8_count[i]);
            merge_tree(a->tx16x16_prob[i], counts->tx16x16_count[i], tree3, 2);
            merge_tree(a->tx32x32_prob[i], counts->tx32x32_count[i], tree4, 3);
        }
    nvdec_nmv_context *mv = &a->nmvc;
    const nvdec_nmv_context_counts *c = &counts->nmvcount;
    merge_tree(mv->joints, c->joints, tree4, 3);
    for (uint32_t i = 0; i < 2; ++i) {
        merge_pair(&mv->sign[i], c->sign[i]);
        merge_tree(mv->classes[i], c->classes[i], mv_class_tree, 10);
        merge_pair(mv->class0[i], c->class0[i]);
        for (uint32_t j = 0; j < 10; ++j)
            merge_pair(&mv->bits[i][j], c->bits[i][j]);
        for (uint32_t j = 0; j < 2; ++j)
            merge_tree(mv->class0_fp[i][j], c->class0_fp[i][j], tree4, 3);
        merge_tree(mv->fp[i], c->fp[i], tree4, 3);
        if (desc->allow_high_precision_mv) {
            merge_pair(&mv->class0_hp[i], c->class0_hp[i]);
            merge_pair(&mv->hp[i], c->hp[i]);
        }
    }
}
