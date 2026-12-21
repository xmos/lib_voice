// Copyright 2022-2026 XMOS LIMITED.
// This Software is subject to the terms of the XMOS Public Licence: Version 1.
#include <limits.h>
#include "agc_defines.h"
#include "xmath/xmath.h"
#include <agc.h>

void agc_init(agc_state_t *agc, agc_config_t *config)
{
    agc->config = *config;

    agc->x_slow = f32_to_float_s32(0);
    agc->x_fast = f32_to_float_s32(0);
    agc->x_peak = f32_to_float_s32(0);

    agc->lc_t_far = 0;
    agc->lc_t_near = 0;

    agc->lc_near_power_est = f32_to_float_s32(0.001F);
    agc->lc_far_power_est = f32_to_float_s32(0.001F);
    agc->lc_near_bg_power_est = f32_to_float_s32(0.001F);
    agc->lc_gain = agc->config.lc_gain_silence;
    agc->lc_far_bg_power_est = f32_to_float_s32(0.001F);
    agc->lc_corr_val = f32_to_float_s32(0);
    agc->lc_vnr_low_count = 0;
    agc->frame_count = 0;
}

agc_meta_data_t agc_meta_data_init()
{
    agc_meta_data_t md;
    md.vnr_flag = AGC_META_DATA_NO_VNR;
    md.aec_ref_power = AGC_META_DATA_NO_AEC;
    md.aec_corr_factor = AGC_META_DATA_NO_AEC;
    md.ref_active_flag = AGC_META_DATA_NO_REF;
    return md;
}

// Returns the soft-clipped sample as a mantissa with exponent FRAME_EXP
static int32_t apply_soft_clipping(int32_t mant, exponent_t exp)
{
    float_s32_t sample = {mant, exp};
    float_s32_t sample_abs = float_s32_abs(sample);

    if (float_s32_gt(AGC_SOFT_CLIPPING_THRESH, sample_abs)) {
        return float_s32_to_s32(sample, FRAME_EXP);
    }

    // Division by zero is not possible after the absolute value test against AGC_SOFT_CLIPPING_THRESH
    float_s32_t sample_limit = float_s32_div(AGC_SOFT_CLIPPING_NUMERATOR, sample_abs);
    sample_limit = float_s32_sub(FLOAT_S32_ONE, sample_limit);

    if (0 > mant) {
        sample_limit.mant = -sample_limit.mant;
    }

    return float_s32_to_s32(sample_limit, FRAME_EXP);
}

void agc_process_frame(agc_state_t *agc,
                       int32_t output[AGC_FRAME_ADVANCE],
                       const int32_t input[AGC_FRAME_ADVANCE],
                       agc_meta_data_t *meta_data)
{
    int vnr_flag;

    if (agc->config.adapt_on_vnr == 0) {
        vnr_flag = 1;
    } else {
        vnr_flag = float_s32_gt(meta_data->vnr_flag, agc->config.vnr_threshold);
    }

    bfp_s32_t input_bfp;
    bfp_s32_init(&input_bfp, (int32_t *)input, FRAME_EXP, AGC_FRAME_ADVANCE, 1);

    bfp_s32_t output_bfp;
    bfp_s32_init(&output_bfp, (int32_t *)output, FRAME_EXP, AGC_FRAME_ADVANCE, 0);

    if (agc->config.adapt) {
        // Get max absolute sample value by comparing the absolute values of the min and max.
        // An alternative approach is to form a new vector with the absolute values and then find
        // the max value, which took 48 fewer cycles but required an extra 760 bytes of memory.
        float_s32_t max_sample = float_s32_abs(bfp_s32_max(&input_bfp));
        float_s32_t min_sample = float_s32_abs(bfp_s32_min(&input_bfp));
        float_s32_t max_abs_value;

        if (float_s32_gte(max_sample, min_sample)) {
            max_abs_value = max_sample;
        } else {
            max_abs_value = min_sample;
        }

        unsigned rising = float_s32_gte(max_abs_value, agc->x_slow);
        if (rising) {
            agc->x_slow = float_s32_ema(agc->x_slow, max_abs_value, AGC_ALPHA_SLOW_RISE);
            agc->x_fast = float_s32_ema(agc->x_fast, max_abs_value, AGC_ALPHA_FAST_RISE);
        } else {
            agc->x_slow = float_s32_ema(agc->x_slow, max_abs_value, AGC_ALPHA_SLOW_FALL);
            agc->x_fast = float_s32_ema(agc->x_fast, max_abs_value, AGC_ALPHA_FAST_FALL);
        }

        float_s32_t gained_max_abs_value = float_s32_mul(max_abs_value, agc->config.gain);
        unsigned exceed_threshold = float_s32_gte(gained_max_abs_value, agc->config.upper_threshold);

        if (exceed_threshold || vnr_flag) {
            // Only adapt if the gained max abs value exceeds the upper threshold or if VNR indicates voice activity
            unsigned peak_rising = float_s32_gte(agc->x_fast, agc->x_peak);
            if (peak_rising) {
                agc->x_peak = float_s32_ema(agc->x_peak, agc->x_fast, AGC_ALPHA_PEAK_RISE);
            } else {
                agc->x_peak = float_s32_ema(agc->x_peak, agc->x_fast, AGC_ALPHA_PEAK_FALL);
            }

            float_s32_t gained_pk = float_s32_mul(agc->x_peak, agc->config.gain);
            unsigned near_only = (agc->lc_t_near != 0) && (agc->lc_t_far == 0);

            if (float_s32_gte(gained_pk, agc->config.upper_threshold)) {
                // reduce gain if above upper threshold
                agc->config.gain = float_s32_mul(agc->config.gain_dec, agc->config.gain);
            } else if (float_s32_gte(agc->config.lower_threshold, gained_pk) &&
                       (agc->config.lc_enabled == 0 || near_only != 0)) {
                // increase gain if below lower threshold and LC is either disabled or near-end only
                agc->config.gain = float_s32_mul(agc->config.gain_inc, agc->config.gain);
            }

            if (float_s32_gte(agc->config.gain, agc->config.max_gain)) {
                agc->config.gain = agc->config.max_gain;
            }

            if (float_s32_gte(agc->config.min_gain, agc->config.gain)) {
                agc->config.gain = agc->config.min_gain;
            }
        }
    }

    // Loss control uses the input frame power, measured here because output can be the same array
    float_s32_t frame_power = FLOAT_S32_ZERO;
    if (agc->config.lc_enabled) {
        frame_power = float_s64_to_float_s32(bfp_s32_energy(&input_bfp));
    }

    // Startup delay to mute the output at boot
    agc->frame_count += 1;
    if (agc->frame_count < agc->config.startup_delay) {
        bfp_s32_set(&output_bfp, 0, -1024);
    }
    else {
        bfp_s32_scale(&output_bfp, &input_bfp, agc->config.gain);
    }

    if (agc->config.lc_enabled) {

        // if reference is active, update the far power, otherwise far background power
        if (meta_data->ref_active_flag) {
            agc->lc_far_power_est = meta_data->aec_ref_power;
        }
        else {
            agc->lc_far_bg_power_est = meta_data->aec_ref_power;
        }
        if (float_s32_gte(AGC_LC_FAR_BG_POWER_EST_MIN, agc->lc_far_bg_power_est)) {
            agc->lc_far_bg_power_est = AGC_LC_FAR_BG_POWER_EST_MIN;
        }

        // near power is smoothed input power
        agc->lc_near_power_est = float_s32_ema(agc->lc_near_power_est, frame_power, AGC_ALPHA_LC_EST_DEC);

        // Update the low VNR counter
        if (float_s32_gt(agc->config.lc_vnr_low, meta_data->vnr_flag)) {
            agc->lc_vnr_low_count += 1;
        } else {
            agc->lc_vnr_low_count = 0;
        }

        // If VNR has been low a while, and there's not ref correlation,
        // update the near background power estimate
        agc->lc_corr_val = meta_data->aec_corr_factor;
        if ((agc->lc_vnr_low_count >= agc->config.lc_vnr_low_count_limit) &&
            (float_s32_gt(agc->config.lc_corr_threshold, agc->lc_corr_val))){
            agc->lc_near_bg_power_est = float_s32_ema(agc->lc_near_bg_power_est, frame_power, AGC_ALPHA_LC_NEAR_BG_EST);
        }
        if (float_s32_gt(agc->lc_near_bg_power_est, frame_power)) {
            // if current frame is lower than the background estimate, set the background to current frame
            agc->lc_near_bg_power_est = frame_power;
        }

        // Ensure minimum background power estimate
        if (float_s32_gte(AGC_LC_NEAR_BG_POWER_EST_MIN, agc->lc_near_bg_power_est)) {
            agc->lc_near_bg_power_est = AGC_LC_NEAR_BG_POWER_EST_MIN;
        }

        // If the far-end correlation is high, start the far-end activity timer
        if (float_s32_gt(agc->lc_corr_val, agc->config.lc_corr_threshold)) {
            agc->lc_t_far = agc->config.lc_n_frame_far;
        } else {
            if (agc->lc_t_far > 0) {
                --agc->lc_t_far;
            }
        }

        // If there is far end, require a higher level of near end before starting timer
        float_s32_t delta = (agc->lc_t_far > 0) ? agc->config.lc_near_delta_far_active : agc->config.lc_near_delta;

        // If the near end energy is much higher than the background, start the near end timer
        if (float_s32_gt(agc->lc_near_power_est, float_s32_mul(delta, agc->lc_near_bg_power_est))) {
            agc->lc_t_near = agc->config.lc_n_frame_near;
        } else {
            // Silence
            if (agc->lc_t_near > 0) {
                --agc->lc_t_near;
            }
        }

        // Adapt loss control gain based on recent near/far end activity
        float_s32_t lc_target_gain;
        if (agc->lc_t_far <= 0 && agc->lc_t_near > 0) {
            // Near-end only
            lc_target_gain = agc->config.lc_gain_max;
        } else if (agc->lc_t_far <= 0 && agc->lc_t_near <= 0) {
            // Silence
            lc_target_gain = agc->config.lc_gain_silence;
        } else if (agc->lc_t_far > 0 && agc->lc_t_near <= 0) {
            // Far-end only
            lc_target_gain = agc->config.lc_gain_min;
        } else {
            // Double talk
            lc_target_gain = agc->config.lc_gain_double_talk;
        }

        // When changing from one value of lc_target_gain to a different one, the change
        // is applied gradually, sample-by-sample in the frame, using lc_gamma_inc/dec.
        // The lc_scale array is initially set to the target value and then overwritten
        // from the beginning as required to transition from the previous lc_gain value.
        // This will create a BFP array representing the gradual scale changes which
        // can be applied by multiplying element-wise using the VPU.
        int32_t lc_scale[AGC_FRAME_ADVANCE];
        bfp_s32_t lc_scale_bfp;

        // All values of the transition are between the previous lc_gain and lc_target_gain,
        // so each one fits at the larger of their two normalised exponents.
        exponent_t lc_scale_exp = MAX(agc->lc_gain.exp - HR_S32(agc->lc_gain.mant),
                                      lc_target_gain.exp - HR_S32(lc_target_gain.mant));
        bfp_s32_init(&lc_scale_bfp, lc_scale, lc_scale_exp, AGC_FRAME_ADVANCE, 0);
        bfp_s32_set(&lc_scale_bfp, float_s32_to_s32(lc_target_gain, lc_scale_exp), lc_scale_exp);
        // The loop below writes lc_scale directly. The larger of the two gains has no headroom at
        // lc_scale_exp, and no value of the transition is larger.
        lc_scale_bfp.hr = 0;

        for (unsigned idx = 0; idx < AGC_FRAME_ADVANCE; ++idx) {
            if (float_s32_gt(agc->lc_gain, lc_target_gain)) {
                agc->lc_gain = float_s32_mul(agc->lc_gain, agc->config.lc_gamma_dec);
                if (float_s32_gt(lc_target_gain, agc->lc_gain)) {
                    agc->lc_gain = lc_target_gain;
                }
                lc_scale[idx] = float_s32_to_s32(agc->lc_gain, lc_scale_bfp.exp);
            } else if (float_s32_gt(lc_target_gain, agc->lc_gain)) {
                agc->lc_gain = float_s32_mul(agc->lc_gain, agc->config.lc_gamma_inc);
                if (float_s32_gt(agc->lc_gain, lc_target_gain)) {
                    agc->lc_gain = lc_target_gain;
                }
                lc_scale[idx] = float_s32_to_s32(agc->lc_gain, lc_scale_bfp.exp);
            } else {
                break;
            }
        }

        bfp_s32_mul(&output_bfp, &output_bfp, &lc_scale_bfp);
    }

    // Soft clipping writes the output at FRAME_EXP. It is skipped when the headroom limits every
    // sample to at most 0.5, i.e. 2^(exp + 31 - hr) <= 0.5, which also makes exp >= FRAME_EXP below.
    if (agc->config.soft_clipping && (output_bfp.exp + 31 - (exponent_t)output_bfp.hr) >= 0) {
        // Samples with a magnitude below thresh are below 0.5 and only need the left shift.
        // When exp >= 0, thresh is 0 and every sample goes to apply_soft_clipping().
        const int32_t thresh = float_s32_to_s32(AGC_SOFT_CLIPPING_THRESH, output_bfp.exp);
        const left_shift_t shl = output_bfp.exp - FRAME_EXP;
        for (unsigned idx = 0; idx < AGC_FRAME_ADVANCE; ++idx) {
            const int32_t sample = output[idx];
            if (sample >= thresh || sample <= -thresh) {
                output[idx] = apply_soft_clipping(sample, output_bfp.exp);
            } else {
                output[idx] = sample << shl;
            }
        }
    } else {
        bfp_s32_use_exponent(&output_bfp, FRAME_EXP);
    }
}
