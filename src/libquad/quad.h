// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// libquad: user-space USB access to the Roland QUAD-CAPTURE (UA-55, 0582:012f) via libusb.
//
// Covers the device's fixed endpoints, stream formats and implicit-feedback clocking, the
// sample-rate vendor request, and the DSP control SysEx on USB-MIDI cable 1.
#ifndef QUAD_H
#define QUAD_H

#include <libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

#define QUAD_VID 0x0582
#define QUAD_PID 0x012f

#define QUAD_IFACE_PLAY 0
#define QUAD_IFACE_CAP  1
#define QUAD_IFACE_MIDI 2

typedef struct quad_dev quad_dev;

// Capture: called from the libusb event thread for every received isochronous packet.
// frames: interleaved int32 (24-bit audio left-justified in 32-bit slots), ch slots per frame.
// sample_time: device frame counter of the first frame. host_time: mach_absolute_time()
// when the transfer completed.
typedef void (*quad_capture_fn)(void *ud, const int32_t *frames, unsigned nframes, unsigned ch,
                                uint64_t sample_time, uint64_t host_time);
// Playback: fill nframes interleaved int32 frames of ch slots for device time sample_time.
typedef void (*quad_playback_fn)(void *ud, int32_t *frames, unsigned nframes, unsigned ch,
                                 uint64_t sample_time);
// Error/stop notification (device gone, transfer error). Called from the event thread.
typedef void (*quad_error_fn)(void *ud, int libusb_err);
// Called once per completed capture transfer, after its packets were delivered:
// sample_time_end = frame counter after the last frame, host_time as for capture.
typedef void (*quad_cap_done_fn)(void *ud, uint64_t sample_time_end, uint64_t host_time);
// A transfer could not be rescheduled in time and was skipped (an audio dropout; streaming
// continues). capture: 1 for the capture side (the gap is delivered as silence), 0 playback.
typedef void (*quad_dropout_fn)(void *ud, int capture);
// MIDI input on any cable (raw 4-byte USB-MIDI event packets).
typedef void (*quad_midi_fn)(void *ud, const uint8_t *packets, size_t len);

struct quad_callbacks {
    quad_capture_fn  capture;
    quad_cap_done_fn cap_done;
    quad_playback_fn playback;
    quad_error_fn    error;
    quad_dropout_fn  dropout;
    quad_midi_fn     midi;
    void *ud;
};

struct quad_stream_info {
    unsigned rate;
    unsigned play_ch, cap_ch;        // 32-bit slots per frame
    unsigned play_alt, cap_alt;      // altsettings used
    unsigned packets_per_sec;        // isochronous service rate
    unsigned play_maxpkt, cap_maxpkt;
};

// Open the first QUAD-CAPTURE and claim interfaces 0..2. ctx may be NULL (default context).
int  quad_open(libusb_context *ctx, quad_dev **out);
void quad_close(quad_dev *d);
libusb_device_handle *quad_handle(quad_dev *d);

// Dump descriptors (all interfaces, altsettings, endpoints, class-specific blobs).
void quad_dump_descriptors(quad_dev *d, FILE *f);

// Sample rate (vendor request 40 03 0008 0000, polled with C0 03 0001 0000).
int quad_get_rate(quad_dev *d, unsigned *hz, uint8_t *status);
// Fails with LIBUSB_ERROR_NOT_SUPPORTED for rates no altsetting lists (the device has
// 44.1, 48, 96 and 192 kHz; no 88.2/176.4).
int quad_set_rate(quad_dev *d, unsigned hz);
int quad_rate_supported(quad_dev *d, unsigned hz);

// Stream layout the device uses at a given rate: altsetting, channels and max packet sizes
// from the format/endpoint descriptors (defaults <= 96 kHz 4 play / 6 cap slots, above
// 2 / 2, alt 1 if the descriptors list no rates). LIBUSB_ERROR_NOT_SUPPORTED if no alt has hz.
int quad_stream_layout(quad_dev *d, unsigned hz, struct quad_stream_info *info);

// Start/stop isochronous streaming at the device's current rate (call quad_set_rate first).
// Playback runs first; playback packet sizes follow capture packet sizes (implicit feedback).
int  quad_stream_start(quad_dev *d, unsigned hz, const struct quad_callbacks *cb);
void quad_stream_stop(quad_dev *d);
int  quad_streaming(quad_dev *d);
const struct quad_stream_info *quad_stream_current(quad_dev *d);
// Why the last stream stopped on its own ("" if it did not).
const char *quad_stream_fail_detail(quad_dev *d);

// Give the calling thread (the one running libusb events) real-time scheduling. macOS
// rejects isochronous transfers scheduled too close to the current bus frame, so a few
// milliseconds of preemption in the event loop is an audio dropout.
int quad_thread_realtime(void);

// MIDI: async bulk-in reader (delivers to cb->midi). Started by quad_stream_start, or
// explicitly for control-only use.
int  quad_midi_start(quad_dev *d, const struct quad_callbacks *cb);
void quad_midi_stop(quad_dev *d);

// Send a complete SysEx message (F0 .. F7) on USB-MIDI cable `cable` (1 = Roland DSP).
int quad_send_sysex(quad_dev *d, unsigned cable, const uint8_t *msg, size_t len);

// Send raw 4-byte USB-MIDI event packets (any cable) on the MIDI bulk OUT endpoint.
int quad_send_midi(quad_dev *d, const uint8_t *packets, size_t len);

// Pack a complete SysEx message into 4-byte USB-MIDI event packets. Returns bytes written.
size_t quad_pack_sysex(uint8_t *pk, size_t cap, unsigned cable, const uint8_t *msg, size_t len);

// Run libusb events (blocking up to timeout_ms).
int quad_handle_events(quad_dev *d, int timeout_ms);

// Roland SysEx helpers (model 00 00 56, device 10).
size_t quad_build_dt1(uint8_t *out, const uint8_t addr[4], const uint8_t *data, size_t n);
size_t quad_build_rq1(uint8_t *out, const uint8_t addr[4], uint32_t size);

// Extract SysEx bytes for `cable` from USB-MIDI packets into an accumulator.
// Returns the length of a completed message (copied to msg), 0 if none completed yet.
struct quad_sysex_acc { uint8_t buf[512]; size_t len; };
size_t quad_sysex_feed(struct quad_sysex_acc *acc, unsigned cable, const uint8_t *pkts,
                       size_t len, uint8_t *msg, size_t cap);

#endif
