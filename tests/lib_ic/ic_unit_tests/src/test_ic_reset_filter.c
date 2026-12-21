// Copyright 2026 XMOS LIMITED.
// This Software is subject to the terms of the XMOS Public Licence: Version 1.
#include "ic_unit_tests.h"
#include "ic.h"
#include <stdlib.h>

#define NUM_FRAMES (16)
// The output lags the y input by the y channel delay plus the overlap of the output frame
#define OUTPUT_DELAY (IC_Y_CHANNEL_DELAY_SAMPS + IC_FRAME_OVERLAP)
#define FIRST_CHECKED_FRAME ((OUTPUT_DELAY + IC_FRAME_ADVANCE - 1) / IC_FRAME_ADVANCE + 1)

static ic_state_t state;
static int32_t y_in[NUM_FRAMES * IC_FRAME_ADVANCE];
static int32_t x_in[NUM_FRAMES * IC_FRAME_ADVANCE];

// With a fast ratio threshold near zero every frame resets the filter, so every output frame must be the
// unprocessed y input, including the overlap-added first IC_FRAME_OVERLAP samples.
void test_reset_every_frame_outputs_input() {
    ic_init(&state);
    state.ic_adaption_controller_state.adaption_controller_config.fast_ratio_threshold = f64_to_float_s32(1e-9);

    unsigned seed = 3;
    for(int i=0; i<NUM_FRAMES * IC_FRAME_ADVANCE; i++) {
        x_in[i] = pseudo_rand_int32(&seed) >> 2;
        y_in[i] = (x_in[i] >> 1) + (pseudo_rand_int32(&seed) >> 4);
    }

    unsigned max_diff = 0;
    for(int f=0; f<NUM_FRAMES; f++) {
        int32_t y[IC_FRAME_ADVANCE], x[IC_FRAME_ADVANCE], output[IC_FRAME_ADVANCE];
        memcpy(y, &y_in[f * IC_FRAME_ADVANCE], sizeof(y));
        memcpy(x, &x_in[f * IC_FRAME_ADVANCE], sizeof(x));

        ic_filter(&state, y, x, output);
        ic_adapt(&state);

        if(f < FIRST_CHECKED_FRAME) {
            continue;
        }
        TEST_ASSERT_EQUAL_INT32_MESSAGE(UNSTABLE, state.ic_adaption_controller_state.control_flag, "Filter did not reset.");
        for(int i=0; i<IC_FRAME_ADVANCE; i++) {
            unsigned diff = abs(output[i] - y_in[f * IC_FRAME_ADVANCE + i - OUTPUT_DELAY]);
            max_diff = (diff > max_diff) ? diff : max_diff;
        }
    }
    //Windowing the overlap and converting the output back to the input exponent each round by up to half a unit.
    //The observed worst case is 1.
    TEST_ASSERT_LESS_OR_EQUAL_UINT32_MESSAGE(2, max_diff, "Reset frame output differs from the input.");
}
