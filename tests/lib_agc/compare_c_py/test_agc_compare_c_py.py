# Copyright 2026 XMOS LIMITED.
# This Software is subject to the terms of the XMOS Public Licence: Version 1.
"""Compare the C AGC with the py_voice AGC, sample by sample, with loss control enabled.

Both run AGC_PROFILE_XCV_COMMS (the Python configuration is read from agc_profiles.h) on the same
input and per-frame meta-data. The meta-data steps through near-end, far-end, double-talk and
silence, so the loss-control gain ramps up and down between all of its targets, and the AGC gain
adapts throughout.
"""
import re
from pathlib import Path

import numpy as np
from py_voice.modules.agc import agc as py_agc, lc_state
from run_dut import run_dut
import py_vs_c_utils as pvc

XE_PATH = Path(__file__).parents[1] / "test_bin_agc" / "bin" / "test_bin_agc"
PROFILES_H = Path(__file__).parents[3] / "lib_voice" / "api" / "agc" / "agc_profiles.h"

FRAME_ADVANCE = 240

# Largest allowed difference between the C and Python output samples
MAX_ERROR_DB = 0.02
# Output samples below this magnitude are not compared in dB
MIN_LEVEL = 1e-5

# Per-frame meta-data for each scenario, as in the AGC unit tests (test_process_frame.h):
# level of the input relative to near-end speech, VNR, AEC correlation, reference active flag, and
# the proportion of the frame energy given as the reference power.
SCENARIOS = {
    "near":    dict(level_db=0,   vnr=1.0, corr=0.1,   ref_active=0, power_scale=0.1),
    "far":     dict(level_db=-30, vnr=0.0, corr=0.995, ref_active=1, power_scale=0.95),
    "double":  dict(level_db=0,   vnr=1.0, corr=0.91,  ref_active=1, power_scale=0.5),
    "silence": dict(level_db=-40, vnr=0.0, corr=0.0,   ref_active=0, power_scale=0.5),
}

# (scenario, number of frames); each segment is long enough for the loss-control gain to settle
SEQUENCE = [
    ("silence", 40), ("near", 60), ("silence", 60), ("far", 60), ("double", 60), ("near", 60),
    ("double", 40), ("far", 60), ("silence", 60), ("near", 60), ("far", 60), ("silence", 60),
    ("double", 60), ("silence", 40),
]

# Changes of loss-control state that SEQUENCE must produce. Double-talk to silence, and far-end to
# near-end, need both activity timers to expire in the same frame, so they are not included.
TRANSITIONS = [
    ("SILENCE", "NEAR"), ("NEAR", "SILENCE"), ("SILENCE", "FAR"), ("FAR", "SILENCE"),
    ("FAR", "DOUBLE"), ("DOUBLE", "FAR"), ("NEAR", "DOUBLE"), ("DOUBLE", "NEAR"),
    ("SILENCE", "DOUBLE"),
]

NEAR_LEVEL_DBFS = -26


def read_profile(name):
    """Return the fields of an agc_config_t profile macro from agc_profiles.h as numbers."""
    text = PROFILES_H.read_text()
    body = re.search(rf"#define {name} \(agc_config_t\){{(.*?)}}", text, re.S).group(1)
    fields = {}
    for key, f32_val, int_val in re.findall(r"\.(\w+)\s*=\s*(?:f32_to_float_s32\(([^)]+)\)|([-\w.]+))", body):
        fields[key] = float(f32_val.rstrip("f")) if f32_val else int(int_val)
    return fields


def py_config(profile):
    # The Python model has these two loss-control parameters fixed
    assert np.float32(profile["lc_vnr_low"]) == np.float32(0.2)
    assert profile["lc_vnr_low_count_limit"] == 17

    conf = {k: v for k, v in profile.items() if k not in ("gain", "vnr_threshold")}
    conf.update(init_gain=profile["gain"], vad_threshold=profile["vnr_threshold"],
                input_channel_count=1, output_channel_count=1)
    general = dict(fs=16000, frame_advance=FRAME_ADVANCE, proc_frame_length=512,
                   input_channel_count=1, output_channel_count=1)
    return {"general": general, "agc": conf}


def to_float_s32(values):
    """Return float_s32_t mantissa and exponent pairs, with one bit of headroom, as a flat array."""
    mant, exp = np.frexp(values)
    return np.stack([np.round(mant * 2**30), exp - 30], axis=-1).astype(np.int32).ravel()


def make_input(seed=8357):
    """Return the Q1.31 input frames, and the meta-data words for each frame.

    The meta-data words are the VNR, AEC reference power and AEC correlation as float_s32_t
    mantissa and exponent pairs, then the reference active flag, as test_bin_agc reads them.
    """
    rng = np.random.default_rng(seed)
    frames, meta = [], []
    for scenario, n_frames in SEQUENCE:
        s = SCENARIOS[scenario]
        rms = 10 ** ((NEAR_LEVEL_DBFS + s["level_db"]) / 20)
        for _ in range(n_frames):
            x = np.clip(rng.normal(0, rms, FRAME_ADVANCE), -0.99, 0.99)
            x = np.round(x * 2**31).astype(np.int32)
            energy = np.sum((x / 2**31) ** 2)
            m = to_float_s32([s["vnr"], energy * s["power_scale"], s["corr"]])
            frames.append(x)
            meta.append(np.append(m, s["ref_active"]).astype(np.int32))
    return frames, meta


def process_c(frames, meta, target, tmp_folder):
    # meta.bin is an extra input file test_bin_agc reads alongside input.bin; run_dut only
    # handles input.bin/output.bin, so it must be written before run_dut is invoked.
    np.concatenate(meta).tofile(tmp_folder / "meta.bin")
    output, _ = run_dut(np.concatenate(frames), XE_PATH, target=target, tmp_folder=tmp_folder)
    return output.astype(np.float64) / 2**31


def process_py(frames, meta, config):
    model = py_agc(config)
    output, lc_gain, state = [], [], []
    for x, m in zip(frames, meta):
        vnr, ref_power, corr = pvc.float_s32_arr_to_double(m[:6])
        ref_active = int(m[6])
        md = {"vnr": {"vnr": vnr},
              "aec": {"ref_power": ref_power, "corr_factor": corr,
                      "ref_flag": ref_active, "ref_active_flag": ref_active}}
        out, md = model.process_frame(x.reshape(1, -1).astype(np.float64) / 2**31, md)
        output.append(out[0])
        lc_gain.append(md["agc"]["lc_gain"])
        state.append(lc_state.state_to_string(md["agc"]["lc_state"]))
    return np.concatenate(output), np.array(lc_gain), state


def test_agc_c_py(target, tmp_path):
    config = py_config(read_profile("AGC_PROFILE_XCV_COMMS"))
    frames, meta = make_input()

    out_c = process_c(frames, meta, target, tmp_path)
    out_py, lc_gain_py, state_py = process_py(frames, meta, config)
    assert out_c.shape == out_py.shape

    # The input must produce every expected change of state, and the loss-control gain must reach
    # every target
    changes = {(a, b) for a, b in zip(state_py, state_py[1:]) if a != b}
    missing = [t for t in TRANSITIONS if t not in changes]
    assert not missing, f"Loss-control state changes not produced: {missing}"
    for target_gain in ("lc_gain_max", "lc_gain_double_talk", "lc_gain_silence", "lc_gain_min"):
        assert np.any(np.isclose(lc_gain_py, config["agc"][target_gain])), f"{target_gain} not reached"

    compared = np.abs(out_py) > MIN_LEVEL
    error_db = np.zeros_like(out_py)
    error_db[compared] = 20 * np.log10(np.abs(out_c[compared]) / np.abs(out_py[compared]))
    worst = int(np.argmax(np.abs(error_db)))
    frame = worst // FRAME_ADVANCE
    print(f"Compared {np.count_nonzero(compared)} of {out_py.size} samples. Largest error "
          f"{error_db[worst]:+.4f} dB at sample {worst} (frame {frame}, Python lc_gain "
          f"{lc_gain_py[frame]:.4f})")

    assert np.all(np.sign(out_c[compared]) == np.sign(out_py[compared]))
    assert np.max(np.abs(error_db)) < MAX_ERROR_DB
    assert np.max(np.abs(out_c[~compared])) < 2 * MIN_LEVEL
