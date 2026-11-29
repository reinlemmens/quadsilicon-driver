// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// Tests for the plug-in's software volume curve and gain ramp (src/driver/qs_volume.h).

#include <stdio.h>
#include <stdlib.h>

#include "../src/driver/qs_volume.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
#define NEAR(a, b, eps) (fabsf((float)(a) - (float)(b)) <= (eps))

int main(void) {
    // Curve end points and shape.
    CHECK(NEAR(qs_vol_scalar_to_db(1.0f), 0.0f, 1e-6f));
    CHECK(NEAR(qs_vol_scalar_to_db(0.0f), QS_VOL_MIN_DB, 1e-6f));
    CHECK(NEAR(qs_vol_scalar_to_db(0.5f), -16.0f, 1e-4f));
    CHECK(NEAR(qs_vol_scalar_to_db(1.0f / 16.0f), -56.25f, 1e-3f));

    // Monotonic, and dB -> scalar inverts scalar -> dB.
    float prev = -1000.0f;
    for (int i = 0; i <= 1000; i++) {
        float s = (float)i / 1000.0f;
        float db = qs_vol_scalar_to_db(s);
        CHECK(db > prev);
        prev = db;
        CHECK(NEAR(qs_vol_db_to_scalar(db), s, 1e-4f));
    }

    // Clamping, including NaN.
    CHECK(qs_vol_scalar_to_db(2.0f) == 0.0f);
    CHECK(qs_vol_scalar_to_db(-1.0f) == QS_VOL_MIN_DB);
    CHECK(qs_vol_scalar_to_db(NAN) == QS_VOL_MIN_DB);
    CHECK(qs_vol_db_to_scalar(12.0f) == 1.0f);
    CHECK(qs_vol_db_to_scalar(-200.0f) == 0.0f);
    CHECK(qs_vol_db_to_scalar(NAN) == 0.0f);

    // Gain: unity at full scale, silence at zero or muted.
    CHECK(qs_vol_gain(1.0f, false) == 1.0f);
    CHECK(qs_vol_gain(0.0f, false) == 0.0f);
    CHECK(qs_vol_gain(1.0f, true) == 0.0f);
    CHECK(NEAR(qs_vol_gain(0.5f, false), powf(10.0f, -16.0f / 20.0f), 1e-6f));

    // Copy at unity is exact.
    float src[4 * 8], dst[4 * 8];
    for (int i = 0; i < 32; i++) src[i] = 1.0f;
    qs_vol_copy(dst, src, 8, 4, 0, 8, 1.0f, 1.0f);
    for (int i = 0; i < 32; i++) CHECK(dst[i] == 1.0f);

    // Ramp reaches g1 on the last frame, every channel of a frame gets the same gain.
    qs_vol_copy(dst, src, 8, 4, 0, 8, 1.0f, 0.0f);
    for (int f = 0; f < 8; f++) {
        float want = 1.0f - (float)(f + 1) / 8.0f;
        for (int c = 0; c < 4; c++) CHECK(NEAR(dst[f * 4 + c], want, 1e-6f));
    }
    CHECK(dst[7 * 4] == 0.0f);

    // A partial copy (frames 4..7 of an 8-frame buffer) continues the same ramp.
    qs_vol_copy(dst, src, 4, 4, 4, 8, 0.0f, 1.0f);
    CHECK(NEAR(dst[0], 5.0f / 8.0f, 1e-6f));
    CHECK(dst[3 * 4] == 1.0f);

    if (failures) {
        fprintf(stderr, "%d volume test(s) failed\n", failures);
        return 1;
    }
    return 0;
}
