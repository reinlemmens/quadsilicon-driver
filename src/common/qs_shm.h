// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// Shared-memory layout and XPC protocol between quadsilicond (USB helper daemon)
// and the QuadSilicon Core Audio HAL plug-in.
//
// The daemon owns the USB device. It creates one shared region with xpc_shmem_create()
// and hands it to the plug-in on "attach". Audio is exchanged as interleaved float32
// in two rings indexed by device sample time (frame counter of the capture stream).
#ifndef QS_SHM_H
#define QS_SHM_H

#include <stdatomic.h>
#include <stdint.h>

#define QS_MACH_SERVICE   "com.quadsilicon.daemon"
#define QS_SHM_MAGIC      0x51534d31u /* 'QSM1' */
#define QS_SHM_VERSION    1

#define QS_RING_FRAMES    16384u      /* power of two */
#define QS_MAX_IN_CH      6
#define QS_MAX_OUT_CH     4
#define QS_ZTS_PERIOD     QS_RING_FRAMES /* frames between zero time stamps */

// XPC messages (dictionary key "op", int64). Replies carry "ok" (bool) and "err" (string).
enum qs_op {
    QS_OP_ATTACH   = 1, // reply: "shm" (xpc_shmem)
    QS_OP_START    = 2, // start streaming; reply after first capture packet or error
    QS_OP_STOP     = 3,
    QS_OP_SET_RATE = 4, // "rate" (int64)
    QS_OP_SYSEX    = 5, // "data" (xpc data, complete F0..F7 message) -> sent on MIDI cable 1
    QS_OP_STATUS   = 6, // reply: "present", "running", "rate", "in_ch", "out_ch"
    QS_OP_SUBSCRIBE = 7, // the daemon then forwards every SysEx the device sends on cable 1
                         // to this connection as {"op": QS_EV_SYSEX, "data"} (no reply)
    // 5-pin MIDI port (USB-MIDI cable 0), for the CoreMIDI driver:
    QS_OP_MIDI_SUBSCRIBE = 8, // reply: "present". Then {"op": QS_EV_MIDI, "packets", "time"}
                              // for MIDI IN and {"op": QS_EV_PRESENCE, "present"} on plug/unplug
    QS_OP_MIDI_SEND = 9,      // "packets": USB-MIDI event packets (cable forced to 0), max
                              // QS_MIDI_MAX_SEND bytes; send without expecting a reply
};
#define QS_EV_SYSEX    100
#define QS_EV_MIDI     101   // "packets" (xpc data), "time" (uint64 mach_absolute_time)
#define QS_EV_PRESENCE 102   // "present" (bool)
#define QS_MIDI_MAX_SEND 512

// Seqlock-protected clock anchor: device sample time <-> mach_absolute_time().
// Written only by the daemon. Readers retry while seq is odd or changed.
struct qs_clock {
    _Atomic uint32_t seq;
    uint32_t _pad;
    double   sample_time;   // device frames
    uint64_t host_time;     // mach_absolute_time() at sample_time
    double   host_per_frame;// filtered host ticks per frame
};

struct qs_shm {
    uint32_t magic;
    uint32_t version;
    uint32_t ring_frames;   // QS_RING_FRAMES

    _Atomic uint32_t present;     // device connected and configured
    _Atomic uint32_t running;     // streams active
    _Atomic uint32_t sample_rate; // current device rate in Hz
    _Atomic uint32_t in_channels; // active capture channels (<= QS_MAX_IN_CH)
    _Atomic uint32_t out_channels;// active playback channels (<= QS_MAX_OUT_CH)
    _Atomic uint32_t generation;  // bumped on every start/rate change; clock restarts

    // Device sample time of the last captured frame + 1 (written by daemon).
    _Atomic uint64_t in_write_frame;
    // Device sample time of the next playback frame the daemon will send.
    _Atomic uint64_t out_read_frame;
    // Underrun/overrun counters, for diagnostics.
    _Atomic uint32_t xruns;
    _Atomic uint32_t usb_errors;

    struct qs_clock clock;

    // Interleaved float32 rings, stride QS_MAX_*_CH regardless of active channels.
    float in_ring[QS_RING_FRAMES * QS_MAX_IN_CH];
    float out_ring[QS_RING_FRAMES * QS_MAX_OUT_CH];
};

static inline void qs_clock_write(struct qs_clock *c, double st, uint64_t ht, double hpf) {
    uint32_t s = atomic_load_explicit(&c->seq, memory_order_relaxed);
    atomic_store_explicit(&c->seq, s + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    c->sample_time = st;
    c->host_time = ht;
    c->host_per_frame = hpf;
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&c->seq, s + 2, memory_order_relaxed);
}

static inline int qs_clock_read(const struct qs_clock *c, double *st, uint64_t *ht, double *hpf) {
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = atomic_load_explicit((_Atomic uint32_t *)&c->seq, memory_order_acquire);
        if (s1 & 1) continue;
        double a = c->sample_time; uint64_t b = c->host_time; double d = c->host_per_frame;
        atomic_thread_fence(memory_order_acquire);
        uint32_t s2 = atomic_load_explicit((_Atomic uint32_t *)&c->seq, memory_order_relaxed);
        if (s1 == s2) { *st = a; *ht = b; *hpf = d; return s1 != 0; }
    }
    return 0;
}

#endif
