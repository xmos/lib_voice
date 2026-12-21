// Copyright 2022-2026 XMOS LIMITED.
// This Software is subject to the terms of the XMOS Public Licence: Version 1.
#include <stdlib.h>
#include "test_process_frame.h"
#include "xmath/xmath.h"
#include <pseudo_rand.h>

// Frames of random data at several levels are processed by two instances of the AGC: one has
// soft_clipping enabled, the other has it disabled. Samples below 0.5 must be unchanged, and a
// clipped sample x must be sign(x) * (1 - 0.25 / |x|) to within CLIP_TOLERANCE.

#define HALF_Q31 (1 << 30)
#define CLIP_TOLERANCE 4 // Q1.31 LSBs

void test_soft_clipping() {
    int32_t input[AGC_FRAME_ADVANCE];
    int32_t output_clip[AGC_FRAME_ADVANCE];
    int32_t output_no_clip[AGC_FRAME_ADVANCE];
    bfp_s32_t input_bfp;
    bfp_s32_init(&input_bfp, input, FRAME_EXP, AGC_FRAME_ADVANCE, 0);

    agc_state_t agc_clip;
    agc_config_t conf_clip = AGC_PROFILE_ASR;
    conf_clip.adapt_on_vnr = 0;
    conf_clip.soft_clipping = 1;
    conf_clip.lc_enabled = 0;
    agc_init(&agc_clip, &conf_clip);

    agc_state_t agc_no_clip;
    agc_config_t conf_no_clip = AGC_PROFILE_ASR;
    conf_no_clip.adapt_on_vnr = 0;
    conf_no_clip.soft_clipping = 0;
    conf_no_clip.lc_enabled = 0;
    agc_init(&agc_no_clip, &conf_no_clip);

    // Meta-data is constant and can be shared by the two AGC instances
    agc_meta_data_t md = agc_meta_data_init();

    // Random seed
    unsigned seed = 62809;

    // Scale the input down so that there is enough room to apply the max gain
    float_s32_t scale = float_s32_div(f32_to_float_s32(1), conf_clip.max_gain);

    unsigned clipped_count = 0;
    unsigned saturated_count = 0;
    unsigned quiet_frame_count = 0;

    for (unsigned iter = 0; iter < (1<<12)/F; ++iter) {
        for (unsigned idx = 0; idx < AGC_FRAME_ADVANCE; ++idx) {
            input[idx] = pseudo_rand_int32(&seed);
        }
        // Step the level by up to 18 dB so the output uses several exponents and exceeds full scale
        float_s32_t level = scale;
        level.exp += iter % 4;
        bfp_s32_headroom(&input_bfp);
        bfp_s32_scale(&input_bfp, &input_bfp, level);
        bfp_s32_use_exponent(&input_bfp, FRAME_EXP);

        agc_process_frame(&agc_clip, output_clip, input, &md);

        agc_process_frame(&agc_no_clip, output_no_clip, input, &md);

        unsigned frame_clipped = 0;
        for (unsigned idx = 0; idx < AGC_FRAME_ADVANCE; ++idx) {
            // Without soft clipping the output is the sample x in Q1.31, saturated when |x| >= 1
            const int64_t no_clip_abs = llabs((int64_t)output_no_clip[idx]);
            const int32_t sign = (output_no_clip[idx] < 0) ? -1 : 1;

            if (no_clip_abs < HALF_Q31) {
                // No soft-clipping should be applied
                TEST_ASSERT_EQUAL_INT32(output_no_clip[idx], output_clip[idx]);
            } else if (no_clip_abs < INT32_MAX) {
                // 1 - 0.25 / |x| in Q1.31 is 2^31 - 2^60 / |x| with |x| in Q1.31
                const int64_t expected = ((int64_t)1 << 31) - (((int64_t)1 << 60) / no_clip_abs);
                TEST_ASSERT_INT32_WITHIN(CLIP_TOLERANCE, sign * (int32_t)expected, output_clip[idx]);
                frame_clipped = 1;
                ++clipped_count;
            } else {
                // |x| >= 1, so 1 - 0.25 / |x| is at least 0.75
                TEST_ASSERT_GREATER_OR_EQUAL_INT32(3 << 29, sign * output_clip[idx]);
                frame_clipped = 1;
                ++saturated_count;
            }
        }
        quiet_frame_count += !frame_clipped;
    }

    TEST_ASSERT_GREATER_THAN_UINT32(0, clipped_count);
    TEST_ASSERT_GREATER_THAN_UINT32(0, saturated_count);
    TEST_ASSERT_GREATER_THAN_UINT32(0, quiet_frame_count);
}
