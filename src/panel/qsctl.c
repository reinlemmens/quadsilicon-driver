// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// qsctl: see qsctl.h.
#include "qsctl.h"
#include "../libquad/quad.h"
#include "../common/qs_shm.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xpc/xpc.h>

struct qsctl {
    int mode;
    char err[160];
    qsctl_msg_fn on_msg;
    void *ud;

    // daemon mode
    xpc_connection_t conn;
    atomic_int daemon_lost;   // set by the connection's event handler

    // direct mode
    quad_dev *dev;
    pthread_t thread;
    atomic_int run;
    struct quad_sysex_acc acc;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint8_t last[512];
    size_t last_len;
    uint64_t last_seq;
};

/* ---------------------------------------------------------------- daemon */

static xpc_object_t daemon_call(qsctl *c, xpc_object_t msg) {
    if (!c->conn) {
        c->conn = xpc_connection_create_mach_service(QS_MACH_SERVICE, NULL, 0);
        // Device messages forwarded by the daemon (QS_OP_SUBSCRIBE), and connection errors.
        xpc_connection_set_event_handler(c->conn, ^(xpc_object_t e) {
            if (xpc_get_type(e) == XPC_TYPE_DICTIONARY) {
                size_t n = 0;
                const void *p = xpc_dictionary_get_data(e, "data", &n);
                if (xpc_dictionary_get_int64(e, "op") == QS_EV_SYSEX && p && n && c->on_msg)
                    c->on_msg(c->ud, p, n);
            } else if (e == XPC_ERROR_CONNECTION_INTERRUPTED) {
                atomic_store(&c->daemon_lost, 1);   // daemon restarted: reconnect and resubscribe
            }
        });
        xpc_connection_resume(c->conn);
    }
    xpc_object_t r = xpc_connection_send_message_with_reply_sync(c->conn, msg);
    if (xpc_get_type(r) != XPC_TYPE_DICTIONARY) {
        xpc_connection_cancel(c->conn);
        c->conn = NULL;
        if (c->mode == QSCTL_DAEMON) c->mode = QSCTL_NONE;
        snprintf(c->err, sizeof c->err, "daemon not reachable");
        return NULL;
    }
    if (!xpc_dictionary_get_bool(r, "ok")) {
        const char *e = xpc_dictionary_get_string(r, "err");
        snprintf(c->err, sizeof c->err, "%s", e ? e : "daemon request failed");
        return NULL;
    }
    return r;
}

static xpc_object_t daemon_msg(int op) {
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(m, "op", op);
    return m;
}

/* ---------------------------------------------------------------- direct */

static void on_midi(void *ud, const uint8_t *pk, size_t len) {
    qsctl *c = ud;
    uint8_t msg[512];
    // quad_sysex_feed returns at most one completed message per call; feed packet by packet
    // so back-to-back messages in one bulk transfer are all seen.
    for (size_t i = 0; i + 4 <= len; i += 4) {
        size_t n = quad_sysex_feed(&c->acc, 1, pk + i, 4, msg, sizeof msg);
        if (!n) continue;
        pthread_mutex_lock(&c->mu);
        memcpy(c->last, msg, n);
        c->last_len = n;
        c->last_seq++;
        pthread_cond_broadcast(&c->cv);
        pthread_mutex_unlock(&c->mu);
        if (c->on_msg) c->on_msg(c->ud, msg, n);
    }
}

static void on_error(void *ud, int err) { (void)ud; (void)err; }

static void *event_thread(void *arg) {
    qsctl *c = arg;
    pthread_setname_np("quadsilicon.panel.usb");
    while (atomic_load(&c->run)) quad_handle_events(c->dev, 100);
    return NULL;
}

static void direct_close(qsctl *c) {
    if (!c->dev) return;
    quad_midi_stop(c->dev);
    atomic_store(&c->run, 0);
    pthread_join(c->thread, NULL);
    quad_close(c->dev);
    c->dev = NULL;
}

static int direct_open(qsctl *c) {
    int r = quad_open(NULL, &c->dev);
    if (r) {
        c->dev = NULL;
        snprintf(c->err, sizeof c->err, r == LIBUSB_ERROR_NOT_FOUND ? "QUAD-CAPTURE not connected"
                                                                     : "cannot open QUAD-CAPTURE: %s",
                 libusb_error_name(r));
        return -1;
    }
    memset(&c->acc, 0, sizeof c->acc);
    struct quad_callbacks cb = {.midi = on_midi, .error = on_error, .ud = c};
    if ((r = quad_midi_start(c->dev, &cb)) != 0) {
        snprintf(c->err, sizeof c->err, "MIDI interface unavailable: %s", libusb_error_name(r));
        quad_close(c->dev);
        c->dev = NULL;
        return -1;
    }
    atomic_store(&c->run, 1);
    pthread_create(&c->thread, NULL, event_thread, c);
    return 0;
}

/* ---------------------------------------------------------------- public */

qsctl *qsctl_create(qsctl_msg_fn on_msg, void *ud) {
    qsctl *c = calloc(1, sizeof *c);
    c->on_msg = on_msg;
    c->ud = ud;
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->cv, NULL);
    return c;
}

void qsctl_destroy(qsctl *c) {
    if (!c) return;
    qsctl_disconnect(c);
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->cv);
    free(c);
}

void qsctl_disconnect(qsctl *c) {
    direct_close(c);
    if (c->conn) { xpc_connection_cancel(c->conn); c->conn = NULL; }
    c->mode = QSCTL_NONE;
}

int qsctl_connect(qsctl *c) {
    qsctl_disconnect(c);
    c->err[0] = 0;
    xpc_object_t r = daemon_call(c, daemon_msg(QS_OP_STATUS));
    if (r) {
        if (!xpc_dictionary_get_bool(r, "present")) {
            snprintf(c->err, sizeof c->err, "QUAD-CAPTURE not connected");
            return c->mode = QSCTL_NONE;
        }
        // Ask for device messages (replies, meters, front-panel changes). An older daemon
        // without QS_OP_SUBSCRIBE still works, just without them.
        daemon_call(c, daemon_msg(QS_OP_SUBSCRIBE));
        c->err[0] = 0;
        return c->mode = QSCTL_DAEMON;
    }
    if (direct_open(c) == 0) return c->mode = QSCTL_DIRECT;
    return c->mode = QSCTL_NONE;
}

int qsctl_mode(qsctl *c) {
    if (c->mode == QSCTL_DAEMON && atomic_exchange(&c->daemon_lost, 0)) {
        qsctl_disconnect(c);
        snprintf(c->err, sizeof c->err, "audio service restarted");
    }
    return c->mode;
}
const char *qsctl_error(qsctl *c) { return c->err; }

static int fail_direct(qsctl *c, int r) {
    snprintf(c->err, sizeof c->err, "USB: %s", libusb_error_name(r));
    if (r == LIBUSB_ERROR_NO_DEVICE || r == LIBUSB_ERROR_IO) qsctl_disconnect(c);
    return -1;
}

int qsctl_request(qsctl *c, const uint8_t *msg, size_t len, int wait_ms,
                  uint8_t *reply, size_t cap, size_t *rlen) {
    if (rlen) *rlen = 0;
    if (c->mode == QSCTL_DAEMON) {
        xpc_object_t m = daemon_msg(QS_OP_SYSEX);
        xpc_dictionary_set_data(m, "data", msg, len);
        xpc_dictionary_set_int64(m, "wait_ms", wait_ms);
        xpc_object_t r = daemon_call(c, m);
        if (!r) { if (!c->conn) c->mode = QSCTL_NONE; return -1; }
        size_t n = 0;
        const void *p = xpc_dictionary_get_data(r, "reply", &n);
        if (p && n && reply && rlen) { *rlen = n < cap ? n : cap; memcpy(reply, p, *rlen); }
        return 0;
    }
    if (c->mode != QSCTL_DIRECT) { snprintf(c->err, sizeof c->err, "not connected"); return -1; }

    pthread_mutex_lock(&c->mu);
    uint64_t seq = c->last_seq;
    pthread_mutex_unlock(&c->mu);
    int r = quad_send_sysex(c->dev, 1, msg, len);
    if (r) return fail_direct(c, r);
    if (wait_ms <= 0) return 0;

    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += wait_ms / 1000;
    dl.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&c->mu);
    while (c->last_seq == seq)
        if (pthread_cond_timedwait(&c->cv, &c->mu, &dl) != 0) break;
    if (c->last_seq != seq && reply && rlen) {
        *rlen = c->last_len < cap ? c->last_len : cap;
        memcpy(reply, c->last, *rlen);
    }
    pthread_mutex_unlock(&c->mu);
    return 0;
}

int qsctl_sysex(qsctl *c, const uint8_t *msg, size_t len) {
    return qsctl_request(c, msg, len, 0, NULL, 0, NULL);
}

int qsctl_dt1(qsctl *c, uint8_t a0, uint8_t a1, uint8_t a2, uint8_t a3, const uint8_t *data, size_t n) {
    uint8_t msg[80];
    const uint8_t addr[4] = {a0, a1, a2, a3};
    if (n > sizeof msg - 13) return -1;   // the parameter block is 59 data bytes
    size_t len = quad_build_dt1(msg, addr, data, n);
    return qsctl_sysex(c, msg, len);
}

int qsctl_get_rate(qsctl *c, unsigned *hz) {
    if (c->mode == QSCTL_DAEMON) {
        xpc_object_t r = daemon_call(c, daemon_msg(QS_OP_STATUS));
        if (!r) return -1;
        if (!xpc_dictionary_get_bool(r, "present")) {
            snprintf(c->err, sizeof c->err, "QUAD-CAPTURE not connected");
            c->mode = QSCTL_NONE;
            return -1;
        }
        *hz = (unsigned)xpc_dictionary_get_int64(r, "rate");
        return 0;
    }
    if (c->mode != QSCTL_DIRECT) return -1;
    uint8_t st;
    int r = quad_get_rate(c->dev, hz, &st);
    return r ? fail_direct(c, r) : 0;
}

int qsctl_set_rate(qsctl *c, unsigned hz) {
    if (c->mode == QSCTL_DAEMON) {
        xpc_object_t m = daemon_msg(QS_OP_SET_RATE);
        xpc_dictionary_set_int64(m, "rate", hz);
        return daemon_call(c, m) ? 0 : -1;
    }
    if (c->mode != QSCTL_DIRECT) return -1;
    int r = quad_set_rate(c->dev, hz);
    return r ? fail_direct(c, r) : 0;
}
