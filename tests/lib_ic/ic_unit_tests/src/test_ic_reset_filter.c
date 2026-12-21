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

static void make_inputs() {
    unsigned seed = 3;
    for(int i=0; i<NUM_FRAMES * IC_FRAME_ADVANCE; i++) {
        x_in[i] = pseudo_rand_int32(&seed) >> 2;
        y_in[i] = (x_in[i] >> 1) + (pseudo_rand_int32(&seed) >> 4);
    }
}

static void filter_frame(int f, int32_t output[IC_FRAME_ADVANCE]) {
    int32_t y[IC_FRAME_ADVANCE], x[IC_FRAME_ADVANCE];
    memcpy(y, &y_in[f * IC_FRAME_ADVANCE], sizeof(y));
    memcpy(x, &x_in[f * IC_FRAME_ADVANCE], sizeof(x));
    ic_filter(&state, y, x, output);
}

// With a fast ratio threshold near zero every frame resets the filter, so every output frame must be the
// unprocessed y input, including the overlap-added first IC_FRAME_OVERLAP samples.
void test_reset_every_frame_outputs_input() {
    ic_init(&state);
    state.ic_adaption_controller_state.adaption_controller_config.fast_ratio_threshold = f64_to_float_s32(1e-9);
    make_inputs();

    unsigned max_diff = 0;
    for(int f=0; f<NUM_FRAMES; f++) {
        int32_t output[IC_FRAME_ADVANCE];
        filter_frame(f, output);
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

// Delayed y input at sample j of the IC_FRAME_LENGTH sample frame of frame f, in q31 units
static double y_frame(int f, int j) {
    return y_in[f * IC_FRAME_ADVANCE + j - (IC_FRAME_LENGTH - IC_FRAME_ADVANCE) - IC_Y_CHANNEL_DELAY_SAMPS];
}

// Rising overlap window, as the Python model defines it: np.hanning(2*(IC_FRAME_OVERLAP+2) - 1)[1:IC_FRAME_OVERLAP+1]
static double overlap_window(int i) {
    return 0.5 - 0.5 * cos(2 * M_PI * (i + 1) / (2 * (IC_FRAME_OVERLAP + 1)));
}

// The y frame as windowed for the output: the first IC_FRAME_ADVANCE samples zeroed and both overlaps windowed
static double windowed_y_frame(int f, int j) {
    if(j < IC_FRAME_ADVANCE) {
        return 0;
    }
    if(j < IC_FRAME_ADVANCE + IC_FRAME_OVERLAP) {
        return overlap_window(j - IC_FRAME_ADVANCE) * y_frame(f, j);
    }
    if(j >= 2 * IC_FRAME_ADVANCE) {
        return overlap_window(IC_FRAME_LENGTH - 1 - j) * y_frame(f, j);
    }
    return y_frame(f, j);
}

// The first reset after adapting must keep the overlap of the last filtered frame, and adapt with the windowed
// input in place of the error of the filter it clears.
void test_first_reset_keeps_filtered_overlap() {
    ic_init(&state);
    // A VNR prediction at the low threshold adapts at full mu
    state.vnr_pred_state.input_vnr_pred = f32_to_float_s32(0);
    make_inputs();

    const int reset_frame = NUM_FRAMES - 1;
    int32_t output[IC_FRAME_ADVANCE];
    for(int f=0; f<reset_frame; f++) {
        filter_frame(f, output);
        ic_adapt(&state);
        TEST_ASSERT_TRUE_MESSAGE(state.ic_adaption_controller_state.control_flag != UNSTABLE, "Filter reset before the reset frame.");
    }

    double overlap_prev[IC_FRAME_OVERLAP];
    for(int i=0; i<IC_FRAME_OVERLAP; i++) {
        overlap_prev[i] = ldexp(state.overlap_bfp[0].data[i], state.overlap_bfp[0].exp + 31);
    }

    state.ic_adaption_controller_state.adaption_controller_config.fast_ratio_threshold = f64_to_float_s32(1e-9);
    filter_frame(reset_frame, output);

    // Error now holds the FFT of the windowed y frame that ic_adapt() adapts with. Invert a copy of it.
    static complex_s32_t DWORD_ALIGNED Error_copy[IC_FD_FRAME_LENGTH];
    memcpy(Error_copy, state.Error[0], sizeof(Error_copy));
    bfp_complex_s32_t Error_bfp = state.Error_bfp[0];
    Error_bfp.data = Error_copy;
    bfp_s32_t error_bfp;
    ic_ifft(&error_bfp, &Error_bfp);
    double error[IC_FRAME_LENGTH];
    for(int j=0; j<IC_FRAME_LENGTH; j++) {
        error[j] = ldexp(error_bfp.data[j], error_bfp.exp + 31);
    }

    double max_error_diff = 0, max_output_diff = 0, max_raw_input_diff = 0;
    for(int j=0; j<IC_FRAME_LENGTH; j++) {
        max_error_diff = fmax(max_error_diff, fabs(error[j] - windowed_y_frame(reset_frame, j)));
    }
    for(int i=0; i<IC_FRAME_ADVANCE; i++) {
        double expected = y_frame(reset_frame, IC_FRAME_ADVANCE + i);
        if(i < IC_FRAME_OVERLAP) {
            // The previous overlap plus this frame's windowed input, which is not the unprocessed input
            double overlap_added = overlap_prev[i] + windowed_y_frame(reset_frame, IC_FRAME_ADVANCE + i);
            max_raw_input_diff = fmax(max_raw_input_diff, fabs(overlap_added - expected));
            expected = overlap_added;
        }
        max_output_diff = fmax(max_output_diff, fabs(output[i] - expected));
    }
    //The error goes through a block floating point FFT and IFFT. The observed worst cases are 25 for the error
    //and 1 for the output, against 1.8e8 between the filtered overlap and the unprocessed input.
    TEST_ASSERT_TRUE_MESSAGE(max_raw_input_diff > (1 << 20), "Filtered overlap does not differ from the input.");
    TEST_ASSERT_TRUE_MESSAGE(max_error_diff <= 64, "Reset frame error differs from the windowed input.");
    TEST_ASSERT_TRUE_MESSAGE(max_output_diff <= 64, "Reset frame output differs from the previous overlap plus the windowed input.");
}

// While bypassed the IC must not reset the filter, even when the fast ratio exceeds its threshold, and must
// output the unprocessed input.
void test_bypass_holds_filter() {
    ic_init(&state);
    state.vnr_pred_state.input_vnr_pred = f32_to_float_s32(0);
    make_inputs();

    const int bypass_frame = NUM_FRAMES / 2;
    int32_t output[IC_FRAME_ADVANCE];
    for(int f=0; f<bypass_frame; f++) {
        filter_frame(f, output);
        ic_adapt(&state);
    }

    static int16_t h_hat_before[IC_Y_CHANNELS][IC_X_CHANNELS*IC_FILTER_PHASES][IC_FRAME_ADVANCE];
    memcpy(h_hat_before, state.h_hat, sizeof(h_hat_before));
    TEST_ASSERT_TRUE_MESSAGE(state.h_hat_bfp[0][0].exp != -1024, "Filter did not adapt before bypass.");

    state.config_params.bypass = 1;
    state.ic_adaption_controller_state.adaption_controller_config.fast_ratio_threshold = f64_to_float_s32(1e-9);
    unsigned max_diff = 0;
    for(int f=bypass_frame; f<NUM_FRAMES; f++) {
        filter_frame(f, output);
        ic_adapt(&state);
        // The first bypassed frame adds the overlap of the last filtered frame
        for(int i=(f == bypass_frame) ? IC_FRAME_OVERLAP : 0; i<IC_FRAME_ADVANCE; i++) {
            unsigned diff = abs(output[i] - y_in[f * IC_FRAME_ADVANCE + i - OUTPUT_DELAY]);
            max_diff = (diff > max_diff) ? diff : max_diff;
        }
    }
    TEST_ASSERT_EQUAL_MEMORY_MESSAGE(h_hat_before, state.h_hat, sizeof(h_hat_before), "Filter changed while bypassed.");
    //A bypassed output goes through a block floating point FFT and IFFT. The observed worst case is 13.
    TEST_ASSERT_LESS_OR_EQUAL_UINT32_MESSAGE(64, max_diff, "Bypassed output differs from the input.");
}
