// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// qsctl: device-control connection for the QuadSilicon panel app.
//
// Uses the daemon (XPC, com.quadsilicon.daemon) when it is running, so the panel works while
// apps stream audio. Without the daemon it opens the QUAD-CAPTURE directly through libquad and
// keeps it open, with its own libusb event thread for MIDI/SysEx input.
//
// Not thread-safe: call everything except the message handler from one serial queue.
#ifndef QSCTL_H
#define QSCTL_H

#include <stddef.h>
#include <stdint.h>

typedef struct qsctl qsctl;

enum qsctl_mode { QSCTL_NONE = 0, QSCTL_DAEMON = 1, QSCTL_DIRECT = 2 };

// Called from a background thread for every complete SysEx message the device sends on the
// control cable (replies and unsolicited messages). In daemon mode the daemon forwards them.
typedef void (*qsctl_msg_fn)(void *ud, const uint8_t *msg, size_t len);

qsctl *qsctl_create(qsctl_msg_fn on_msg, void *ud);
void   qsctl_destroy(qsctl *c);

// (Re)connect: daemon first, then direct USB. Returns the mode now in use.
int qsctl_connect(qsctl *c);
void qsctl_disconnect(qsctl *c);
int qsctl_mode(qsctl *c);
// Human-readable reason for the last failure ("" if none).
const char *qsctl_error(qsctl *c);

// Send a complete SysEx message (F0..F7) on the control cable. 0 on success.
int qsctl_sysex(qsctl *c, const uint8_t *msg, size_t len);
// Send a SysEx message and wait up to wait_ms for the device's next SysEx message.
// Returns 0 and sets *rlen (0 = no reply in time).
int qsctl_request(qsctl *c, const uint8_t *msg, size_t len, int wait_ms,
                  uint8_t *reply, size_t cap, size_t *rlen);

// Roland DT1 write: address a[4], data bytes.
int qsctl_dt1(qsctl *c, uint8_t a0, uint8_t a1, uint8_t a2, uint8_t a3, const uint8_t *data, size_t n);

int qsctl_get_rate(qsctl *c, unsigned *hz);
int qsctl_set_rate(qsctl *c, unsigned hz);   // blocks while the device switches (up to ~8 s)

#endif
