// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// qs_volume.h - software output volume for the Core Audio plug-in.
//
// The QUAD-CAPTURE has no USB volume control (its OUTPUT knob is analog), so the plug-in
// scales playback itself. The scalar (0..1) is what macOS's volume slider and keys use; the
// curve dB = QS_VOL_MIN_DB * (1 - s)^2 is close to a log-taper pot: half the slider is
// -16 dB, one volume-key step (1/16) above zero is -56 dB. Scalar 0 is silence.
// Header-only so tests/test_volume.c can check the math without loading the plug-in.

#ifndef QS_VOLUME_H
#define QS_VOLUME_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define QS_VOL_MIN_DB (-64.0f)
#define QS_VOL_MAX_DB 0.0f

static inline float qs_vol_clamp_scalar(float s) {
    if (!(s > 0.0f)) return 0.0f; // also NaN
    return s > 1.0f ? 1.0f : s;
}

static inline float qs_vol_clamp_db(float db) {
    if (!(db > QS_VOL_MIN_DB)) return QS_VOL_MIN_DB; // also NaN
    return db > QS_VOL_MAX_DB ? QS_VOL_MAX_DB : db;
}

static inline float qs_vol_scalar_to_db(float s) {
    float u = 1.0f - qs_vol_clamp_scalar(s);
    return QS_VOL_MIN_DB * u * u;
}

static inline float qs_vol_db_to_scalar(float db) {
    return 1.0f - sqrtf(qs_vol_clamp_db(db) / QS_VOL_MIN_DB);
}

// Linear gain applied to the samples.
static inline float qs_vol_gain(float s, bool mute) {
    s = qs_vol_clamp_scalar(s);
    if (mute || s == 0.0f) return 0.0f;
    if (s == 1.0f) return 1.0f;
    return powf(10.0f, qs_vol_scalar_to_db(s) / 20.0f);
}

// Copies `frames` interleaved frames of `ch` channels from src to dst, scaled by a gain ramp
// from g0 to g1 over a buffer of n frames: frame k of the buffer gets g0 + (g1 - g0) * (k + 1) / n,
// so the last frame of the buffer is at g1. k0 is the index of src[0] within the buffer.
// The ramp avoids zipper noise when the volume changes during playback.
static inline void qs_vol_copy(float *dst, const float *src, uint64_t frames, uint32_t ch,
                               uint64_t k0, uint32_t n, float g0, float g1) {
    if (g0 == 1.0f && g1 == 1.0f) {
        memcpy(dst, src, (size_t)frames * ch * sizeof(float));
        return;
    }
    float dg = n ? (g1 - g0) / (float)n : 0.0f;
    for (uint64_t f = 0; f < frames; f++) {
        float g = (k0 + f + 1 >= n) ? g1 : g0 + dg * (float)(k0 + f + 1);
        for (uint32_t c = 0; c < ch; c++) dst[f * ch + c] = src[f * ch + c] * g;
    }
}

#endif
