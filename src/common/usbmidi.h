// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// USB-MIDI 1.0 event packets <-> MIDI byte stream, for the QUAD-CAPTURE's MIDI port
// (cable 0; cable 1 carries Roland's DSP SysEx). Header-only, no dependencies: used by the
// daemon (cable filter), the CoreMIDI driver (encode/decode) and the tests.
//
// Packet: byte 0 = cable << 4 | CIN, bytes 1..3 = MIDI bytes (USB Device Class Definition for
// MIDI Devices 1.0, section 4).
#ifndef QS_USBMIDI_H
#define QS_USBMIDI_H

#include <stddef.h>
#include <stdint.h>

#define QS_MIDI_CABLE 0   // the 5-pin MIDI IN/OUT jacks

// MIDI bytes carried by each Code Index Number (0 and 1 are reserved / cable events).
static const uint8_t usbmidi_cin_len[16] = {0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1};

// Copy the packets of `cable` from pk (len bytes, whole packets) to out; returns bytes written.
// Padding packets (CIN 0/1) are dropped.
static inline size_t usbmidi_filter(const uint8_t *pk, size_t len, unsigned cable, uint8_t *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i + 4 <= len && o + 4 <= cap; i += 4) {
        if ((pk[i] >> 4) != cable || usbmidi_cin_len[pk[i] & 0xF] == 0) continue;
        for (int k = 0; k < 4; k++) out[o + k] = pk[i + k];
        o += 4;
    }
    return o;
}

// Decode packets of `cable` to MIDI bytes; returns bytes written to out.
static inline size_t usbmidi_decode(const uint8_t *pk, size_t len, unsigned cable, uint8_t *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i + 4 <= len; i += 4) {
        if ((pk[i] >> 4) != cable) continue;
        unsigned n = usbmidi_cin_len[pk[i] & 0xF];
        if (o + n > cap) break;
        for (unsigned k = 0; k < n; k++) out[o++] = pk[i + 1 + k];
    }
    return o;
}

// Byte-stream encoder: keeps running status and partial messages across calls.
struct usbmidi_enc {
    uint8_t buf[3];
    uint8_t n;        // bytes in buf
    uint8_t need;     // length of the message being collected (0: none)
    uint8_t status;   // running status (channel messages only)
    uint8_t sysex;    // inside F0 .. F7
};

static inline unsigned usbmidi_emit(unsigned cable, unsigned cin, const uint8_t *b, unsigned n, uint8_t out[4]) {
    out[0] = (uint8_t)((cable & 0xF) << 4 | (cin & 0xF));
    for (unsigned k = 0; k < 3; k++) out[1 + k] = k < n ? b[k] : 0;
    return 4;
}

// Feed one MIDI byte; writes at most one packet to out and returns its size (0 or 4).
static inline unsigned usbmidi_encode_byte(struct usbmidi_enc *e, unsigned cable, uint8_t b, uint8_t out[4]) {
    if (b >= 0xF8)                                   // real time: may appear anywhere
        return usbmidi_emit(cable, 0xF, &b, 1, out);
    if (e->sysex) {
        if (b < 0x80) {
            e->buf[e->n++] = b;
            if (e->n == 3) { e->n = 0; return usbmidi_emit(cable, 0x4, e->buf, 3, out); }
            return 0;
        }
        if (b == 0xF7) {
            e->buf[e->n++] = b;
            unsigned n = e->n;
            e->n = 0; e->sysex = 0;
            return usbmidi_emit(cable, 0x4 + n, e->buf, n, out);   // CIN 5, 6 or 7
        }
        e->sysex = 0; e->n = 0;                        // unterminated SysEx: drop the tail
    }
    if (b == 0xF0) {
        e->sysex = 1; e->status = 0; e->need = 0;
        e->buf[0] = b; e->n = 1;
        return 0;
    }
    if (b >= 0x80) {
        e->n = 0; e->need = 0;
        if (b < 0xF0) {                                // channel message
            e->status = b;
            e->buf[0] = b; e->n = 1;
            e->need = (b & 0xF0) == 0xC0 || (b & 0xF0) == 0xD0 ? 2 : 3;
            return 0;
        }
        e->status = 0;                                 // system common clears running status
        if (b == 0xF1 || b == 0xF3) { e->buf[0] = b; e->n = 1; e->need = 2; return 0; }
        if (b == 0xF2) { e->buf[0] = b; e->n = 1; e->need = 3; return 0; }
        if (b == 0xF6) return usbmidi_emit(cable, 0x5, &b, 1, out);
        return 0;                                      // F4, F5, stray F7: undefined
    }
    if (!e->need) {                                    // data byte: running status?
        if (!e->status) return 0;
        e->buf[0] = e->status; e->n = 1;
        e->need = (e->status & 0xF0) == 0xC0 || (e->status & 0xF0) == 0xD0 ? 2 : 3;
    }
    e->buf[e->n++] = b;
    if (e->n < e->need) return 0;
    unsigned n = e->n;
    unsigned cin = e->buf[0] < 0xF0 ? (unsigned)(e->buf[0] >> 4) : (n == 2 ? 0x2 : 0x3);
    e->n = 0; e->need = 0;
    return usbmidi_emit(cable, cin, e->buf, n, out);
}

#endif
