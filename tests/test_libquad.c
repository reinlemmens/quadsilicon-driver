// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// Offline tests for libquad's SysEx encoding/decoding (no device needed).
#include "../src/libquad/quad.h"
#include "../src/common/usbmidi.h"
#include <assert.h>
#include <string.h>

static int eq(const uint8_t *a, const uint8_t *b, size_t n) { return memcmp(a, b, n) == 0; }

static size_t encode(struct usbmidi_enc *e, const uint8_t *b, size_t n, uint8_t *pk) {
    size_t o = 0;
    for (size_t i = 0; i < n; i++) o += usbmidi_encode_byte(e, QS_MIDI_CABLE, b[i], pk + o);
    return o;
}

// The 5-pin MIDI port (cable 0): byte stream <-> USB-MIDI packets.
static void midi_tests(void) {
    struct usbmidi_enc e = {0};
    uint8_t pk[256], back[256];
    // Note on with running status, then program change (2 bytes) with running status.
    const uint8_t s1[] = {0x90, 0x3C, 0x64, 0x40, 0x00, 0xC1, 0x05, 0x06};
    const uint8_t p1[] = {0x09,0x90,0x3C,0x64, 0x09,0x90,0x40,0x00, 0x0C,0xC1,0x05,0x00, 0x0C,0xC1,0x06,0x00};
    size_t n = encode(&e, s1, sizeof s1, pk);
    assert(n == sizeof p1 && eq(pk, p1, n));
    // Decoding expands running status (USB-MIDI always carries the status byte).
    const uint8_t full[] = {0x90,0x3C,0x64, 0x90,0x40,0x00, 0xC1,0x05, 0xC1,0x06};
    assert(usbmidi_decode(pk, n, 0, back, sizeof back) == sizeof full && eq(back, full, sizeof full));

    // SysEx of every length class, with a clock byte in the middle; system common.
    for (size_t len = 2; len <= 9; len++) {
        uint8_t sx[16] = {0xF0};
        for (size_t i = 1; i + 1 < len; i++) sx[i] = (uint8_t)i;
        sx[len - 1] = 0xF7;
        memset(&e, 0, sizeof e);
        n = encode(&e, sx, len, pk);
        assert(n == 4 * ((len + 2) / 3));
        unsigned last = pk[n - 4] & 0xF;
        assert(last == 0x4 + (len % 3 ? len % 3 : 3));   // CIN 5, 6 or 7 ends it
        assert(usbmidi_decode(pk, n, 0, back, sizeof back) == len && eq(back, sx, len));
    }
    memset(&e, 0, sizeof e);
    const uint8_t s2[] = {0xF0, 0x7E, 0xF8, 0x7F, 0x09, 0xF7, 0xF2, 0x10, 0x20, 0xF6, 0xF3, 0x02, 0x55};
    const uint8_t p2[] = {0x0F,0xF8,0,0, 0x04,0xF0,0x7E,0x7F, 0x06,0x09,0xF7,0, 0x03,0xF2,0x10,0x20,
                          0x05,0xF6,0,0, 0x02,0xF3,0x02,0};
    n = encode(&e, s2, sizeof s2, pk);
    assert(n == sizeof p2 && eq(pk, p2, n));   // 0x55 after F3 has no running status: dropped

    // Daemon filter: only cable 0 non-padding packets pass.
    const uint8_t mix[] = {0x09,0x90,0x3C,0x40, 0x14,0xF0,0x41,0x10, 0x00,0,0,0, 0x0B,0xB0,0x07,0x64};
    n = usbmidi_filter(mix, sizeof mix, 0, pk, sizeof pk);
    assert(n == 8 && pk[0] == 0x09 && pk[4] == 0x0B);
}

int main(void) {
    uint8_t m[64];
    // RQ1 of the full parameter block.
    const uint8_t rq1[] = {0xF0,0x41,0x10,0x00,0x00,0x56,0x11,0x01,0x00,0x00,0x00,0x00,0x00,0x00,0x3B,0x44,0xF7};
    const uint8_t a1[4] = {1, 0, 0, 0};
    size_t n = quad_build_rq1(m, a1, 0x3B);
    assert(n == sizeof rq1 && eq(m, rq1, n));

    // DT1 meter on: address 00 0A 00 00, data 01 -> sum = 128 - 11 = 0x75.
    const uint8_t a2[4] = {0, 0x0A, 0, 0}, d2 = 1;
    n = quad_build_dt1(m, a2, &d2, 1);
    const uint8_t dt1[] = {0xF0,0x41,0x10,0x00,0x00,0x56,0x12,0x00,0x0A,0x00,0x00,0x01,0x75,0xF7};
    assert(n == sizeof dt1 && eq(m, dt1, n));

    // USB-MIDI round trip on cable 1: pack like quad_send_sysex does, then decode.
    // 17-byte message -> 5 x CIN4 + 1 x CIN6 (2 bytes left: 0x44 0xF7).
    uint8_t pk[] = {
        0x14,0xF0,0x41,0x10, 0x14,0x00,0x00,0x56, 0x14,0x11,0x01,0x00, 0x14,0x00,0x00,0x00,
        0x14,0x00,0x00,0x3B, 0x16,0x44,0xF7,0x00,
        0x09,0x90,0x3C,0x40,   // a note-on on cable 0 must be ignored
    };
    uint8_t packed[64];
    size_t pn = quad_pack_sysex(packed, sizeof packed, 1, rq1, sizeof rq1);
    assert(pn == 24 && eq(packed, pk, 24));
    // 14 bytes: 4 x CIN4, then 2 bytes left -> CIN 6
    pn = quad_pack_sysex(packed, sizeof packed, 1, dt1, sizeof dt1);
    assert(pn == 20 && packed[16] == 0x16 && packed[18] == 0xF7);
    // exactly 3 bytes left at the end -> CIN 7
    const uint8_t six[] = {0xF0, 1, 2, 3, 4, 0xF7};
    pn = quad_pack_sysex(packed, sizeof packed, 1, six, sizeof six);
    assert(pn == 8 && packed[0] == 0x14 && packed[4] == 0x17 && packed[7] == 0xF7);
    struct quad_sysex_acc acc = {0};
    uint8_t out[64];
    size_t got = quad_sysex_feed(&acc, 1, pk, sizeof pk, out, sizeof out);
    assert(got == sizeof rq1 && eq(out, rq1, got));
    // split across two calls
    memset(&acc, 0, sizeof acc);
    assert(quad_sysex_feed(&acc, 1, pk, 12, out, sizeof out) == 0);
    got = quad_sysex_feed(&acc, 1, pk + 12, sizeof pk - 12, out, sizeof out);
    assert(got == sizeof rq1 && eq(out, rq1, got));
    midi_tests();
    return 0;
}
