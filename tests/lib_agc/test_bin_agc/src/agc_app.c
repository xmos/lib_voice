// Copyright 2026 XMOS LIMITED.
// This Software is subject to the terms of the XMOS Public Licence: Version 1.
#include <assert.h>

#include <agc.h>

#include <fileio.h>

// Words of meta-data per frame: the VNR, AEC reference power and AEC correlation as float_s32_t
// mantissa and exponent pairs, then the reference active flag
#define META_WORDS 7

void agc_task(const char *meta_file_name, const char *input_file_name, const char *output_file_name){
    file_t meta_file, input_file, output_file;

    // Open meta_file containing the AGC meta-data for each frame
    int ret = file_open(&meta_file, meta_file_name, "rb");
    assert((!ret) && "Failed to open file");
    // Open binary files for input and output of the AGC
    ret = file_open(&input_file, input_file_name, "rb");
    assert((!ret) && "Failed to open file");
    ret = file_open(&output_file, output_file_name, "wb");
    assert((!ret) && "Failed to open file");

    int32_t file_size = get_file_size(&input_file);
    unsigned frame_count = file_size / sizeof(int32_t);
    unsigned block_count = frame_count / AGC_FRAME_ADVANCE;
    assert(((unsigned)get_file_size(&meta_file) == block_count * META_WORDS * sizeof(int32_t)) && "meta-data does not match input");

    int32_t DWORD_ALIGNED frame[AGC_FRAME_ADVANCE] = {0};
    int32_t meta[META_WORDS];

    agc_state_t agc_state;
    agc_config_t agc_conf = AGC_PROFILE_XCV_COMMS;
    agc_init(&agc_state, &agc_conf);

    for(unsigned b = 0; b < block_count; b++){
        file_read(&input_file, (uint8_t*)frame, sizeof(int32_t) * AGC_FRAME_ADVANCE);
        file_read(&meta_file, (uint8_t*)meta, sizeof(meta));

        agc_meta_data_t md;
        md.vnr_flag = (float_s32_t){meta[0], meta[1]};
        md.aec_ref_power = (float_s32_t){meta[2], meta[3]};
        md.aec_corr_factor = (float_s32_t){meta[4], meta[5]};
        md.ref_active_flag = meta[6];

        // Process in place, so that the case where output is the same array as input is tested
        agc_process_frame(&agc_state, frame, frame, &md);

        file_write(&output_file, (uint8_t*)frame, sizeof(int32_t) * AGC_FRAME_ADVANCE);
    }
    file_close(&meta_file);
    file_close(&input_file);
    file_close(&output_file);
    shutdown_session();
}

#if X86_BUILD
int main(void) {
    agc_task("meta.bin", "input.bin", "output.bin");
    return 0;
}
#else
int main(void) {
#if TEST_WAV_XSCOPE
    chanend_t xscope_chan = chanend_alloc();
    xscope_io_init(xscope_chan);
#endif
    agc_task("meta.bin", "input.bin", "output.bin");
#if TEST_WAV_XSCOPE
    chanend_free(xscope_chan);
#endif
    return 0;
}
#endif
