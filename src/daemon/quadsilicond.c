// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// quadsilicond: USB helper daemon for the QUAD-CAPTURE.
//
// Runs as a LaunchDaemon (system domain) with the mach service com.quadsilicon.daemon.
// Owns the USB device through libquad, streams audio while at least one client asked
// for it, and exchanges audio with the HAL plug-in through one shared-memory region
// (see src/common/qs_shm.h).
//
// Threads:
//   event thread  libusb event loop, real-time priority; runs the isochronous callbacks
//                 that convert samples and fill/drain the rings.
//   devq          serial dispatch queue for open/close/start/stop/rate/SysEx.
//   xpc queue     incoming client messages (forwarded synchronously to devq).
#include "../common/qs_shm.h"
#include "../common/usbmidi.h"
#include "../libquad/quad.h"

#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <os/log.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xpc/xpc.h>

static os_log_t LOG;
static libusb_context *g_ctx;
static dispatch_queue_t g_devq;
static struct qs_shm *g_shm;
static size_t g_shm_size;
static xpc_object_t g_shmem;

static quad_dev *g_dev;          // devq only
static int g_start_count;        // devq only
static unsigned g_rate = 44100;  // devq only: last known device rate

// Stream state touched by the event thread.
static double g_ticks_per_sec;
static struct {
    int have_anchor;
    double st;          // last filtered sample time
    double ht;          // filtered host time at st
    double hpf;         // host ticks per frame
    int64_t out_offset; // playback frame -> ring timeline offset; INT64_MIN until locked
} g_rt;

// SysEx reply capture (event thread writes, devq reads).
static struct quad_sysex_acc g_acc;
static uint8_t g_reply[512];
static _Atomic size_t g_reply_len;

/* ---------------------------------------------------------------- real-time callbacks */

static void rt_clock_update(uint64_t st_end, uint64_t host) {
    double st = (double)st_end, ht = (double)host;
    if (!g_rt.have_anchor) {
        g_rt.st = st; g_rt.ht = ht;
        g_rt.hpf = g_ticks_per_sec / atomic_load(&g_shm->sample_rate);
        g_rt.have_anchor = 1;
    } else {
        double dst = st - g_rt.st;
        if (dst <= 0) return;
        double pred = g_rt.ht + dst * g_rt.hpf;
        double err = ht - pred;
        // Second-order DLL: phase gain 0.02, frequency gain small. Completion times are
        // late by a roughly constant USB latency, which only shifts the timeline.
        g_rt.ht = pred + 0.02 * err;
        g_rt.hpf += 0.0002 * err / dst;
        double nominal = g_ticks_per_sec / atomic_load(&g_shm->sample_rate);
        if (g_rt.hpf < nominal * 0.99 || g_rt.hpf > nominal * 1.01) g_rt.hpf = nominal;
        // Re-anchor hard if we are way off (e.g. a stall).
        if (err > 0.05 * g_ticks_per_sec || err < -0.05 * g_ticks_per_sec) { g_rt.ht = ht; g_rt.hpf = nominal; }
        g_rt.st = st;
    }
    qs_clock_write(&g_shm->clock, g_rt.st, (uint64_t)g_rt.ht, g_rt.hpf);
}

static void on_capture(void *ud, const int32_t *fr, unsigned n, unsigned ch, uint64_t st, uint64_t host) {
    (void)ud; (void)host;
    const float k = 1.0f / 2147483648.0f;
    unsigned mask = QS_RING_FRAMES - 1;
    unsigned use = ch < QS_MAX_IN_CH ? ch : QS_MAX_IN_CH;
    for (unsigned i = 0; i < n; i++) {
        float *dst = &g_shm->in_ring[((st + i) & mask) * QS_MAX_IN_CH];
        const int32_t *src = fr + i * ch;
        unsigned c = 0;
        for (; c < use; c++) dst[c] = (float)src[c] * k;
        for (; c < QS_MAX_IN_CH; c++) dst[c] = 0.0f;
    }
    atomic_store_explicit(&g_shm->in_write_frame, st + n, memory_order_release);
}

static void on_cap_done(void *ud, uint64_t st_end, uint64_t host) {
    (void)ud;
    if (st_end) rt_clock_update(st_end, host);
}

static void on_playback(void *ud, int32_t *fr, unsigned n, unsigned ch, uint64_t pst) {
    (void)ud;
    if (g_rt.out_offset == INT64_MIN) {
        // Lock the playback timeline to the capture timeline once capture is running:
        // the frame we fill now is played "now", i.e. at the current capture position.
        if (!g_rt.have_anchor) { memset(fr, 0, (size_t)n * ch * 4); return; }
        g_rt.out_offset = (int64_t)atomic_load(&g_shm->in_write_frame) - (int64_t)pst;
    }
    unsigned mask = QS_RING_FRAMES - 1;
    unsigned use = ch < QS_MAX_OUT_CH ? ch : QS_MAX_OUT_CH;
    uint64_t t0 = (uint64_t)((int64_t)pst + g_rt.out_offset);
    for (unsigned i = 0; i < n; i++) {
        float *src = &g_shm->out_ring[((t0 + i) & mask) * QS_MAX_OUT_CH];
        int32_t *dst = fr + i * ch;
        unsigned c = 0;
        for (; c < use; c++) {
            float v = src[c];
            src[c] = 0.0f;   // consume, so a stalled client yields silence instead of a loop
            if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
            dst[c] = v >= 1.0f ? INT32_MAX : (int32_t)(v * 2147483648.0f);
        }
        for (; c < ch; c++) dst[c] = 0;
    }
    atomic_store_explicit(&g_shm->out_read_frame, t0 + n, memory_order_release);
}

static void dev_lost(void);
static int stream_start(char *err, size_t errlen);

static void on_dropout(void *ud, int capture) {
    (void)ud; (void)capture;
    atomic_fetch_add(&g_shm->xruns, 1);
}

static void on_error(void *ud, int err) {
    (void)ud;
    atomic_fetch_add(&g_shm->usb_errors, 1);
    os_log_error(LOG, "stream error %{public}s", libusb_error_name(err));
    dispatch_async(g_devq, ^{ dev_lost(); });
}

// Connections that asked for device messages: SysEx on cable 1 (QS_OP_SUBSCRIBE, the panel)
// and the MIDI port on cable 0 (QS_OP_MIDI_SUBSCRIBE, the CoreMIDI driver). Touched only on g_subq.
#define MAX_SUBS 8
static dispatch_queue_t g_subq;
static xpc_connection_t g_subs[MAX_SUBS];
static xpc_connection_t g_midi_subs[MAX_SUBS];

// Send ev to every connection in subs; takes over the reference to ev.
static void send_all(xpc_connection_t *subs, xpc_object_t ev) {
    dispatch_async(g_subq, ^{
        for (int i = 0; i < MAX_SUBS; i++)
            if (subs[i]) xpc_connection_send_message(subs[i], ev);
        xpc_release(ev);   // plain C: blocks do not retain XPC objects, this is the only ref
    });
}

static void broadcast(const uint8_t *msg, size_t n) {
    xpc_object_t ev = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(ev, "op", QS_EV_SYSEX);
    xpc_dictionary_set_data(ev, "data", msg, n);
    send_all(g_subs, ev);
}

static void broadcast_presence(int present) {
    xpc_object_t ev = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(ev, "op", QS_EV_PRESENCE);
    xpc_dictionary_set_bool(ev, "present", present);
    send_all(g_midi_subs, ev);
}

// Add peer to subs (no-op if present). Returns -1 if full. Call on g_subq.
static int sub_add(xpc_connection_t *subs, xpc_connection_t peer) {
    int free_slot = -1;
    for (int i = 0; i < MAX_SUBS; i++) {
        if (subs[i] == peer) return 0;
        if (!subs[i] && free_slot < 0) free_slot = i;
    }
    if (free_slot < 0) return -1;
    subs[free_slot] = peer;
    return 0;
}

static void on_midi(void *ud, const uint8_t *pk, size_t len) {
    (void)ud;
    uint8_t port[512];
    size_t pn = usbmidi_filter(pk, len, QS_MIDI_CABLE, port, sizeof port);
    if (pn) {   // the 5-pin MIDI IN jack -> CoreMIDI driver
        xpc_object_t ev = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_int64(ev, "op", QS_EV_MIDI);
        xpc_dictionary_set_data(ev, "packets", port, pn);
        xpc_dictionary_set_uint64(ev, "time", mach_absolute_time());
        send_all(g_midi_subs, ev);
    }
    uint8_t msg[512];
    // quad_sysex_feed returns at most one message per call: feed one packet at a time.
    for (size_t i = 0; i + 4 <= len; i += 4) {
        size_t n = quad_sysex_feed(&g_acc, 1, pk + i, 4, msg, sizeof msg);
        if (!n) continue;
        if (atomic_load(&g_reply_len) == 0) {
            memcpy(g_reply, msg, n);
            atomic_store(&g_reply_len, n);
        }
        broadcast(msg, n);
    }
}

static const struct quad_callbacks g_cb = {
    .capture = on_capture, .cap_done = on_cap_done, .playback = on_playback, .error = on_error,
    .dropout = on_dropout, .midi = on_midi,
};

/* ---------------------------------------------------------------- device management (devq) */

static void publish_layout(void) {
    struct quad_stream_info in;
    if (g_dev && quad_stream_layout(g_dev, g_rate, &in) == 0) {
        atomic_store(&g_shm->in_channels, in.cap_ch < QS_MAX_IN_CH ? in.cap_ch : QS_MAX_IN_CH);
        atomic_store(&g_shm->out_channels, in.play_ch < QS_MAX_OUT_CH ? in.play_ch : QS_MAX_OUT_CH);
    }
    atomic_store(&g_shm->sample_rate, g_rate);
}

static void dev_open(void) {
    if (g_dev) return;
    int r = quad_open(g_ctx, &g_dev);
    if (r) { os_log_error(LOG, "open failed: %{public}s", libusb_error_name(r)); g_dev = NULL; return; }
    unsigned hz; uint8_t st;
    if (quad_get_rate(g_dev, &hz, &st) == 0 && hz) g_rate = hz;
    quad_midi_start(g_dev, &g_cb);
    publish_layout();
    atomic_store(&g_shm->present, 1);
    broadcast_presence(1);
    os_log(LOG, "QUAD-CAPTURE opened, %u Hz", g_rate);
}

static void stream_stop(void) {
    if (g_dev && quad_streaming(g_dev)) quad_stream_stop(g_dev);
    atomic_store(&g_shm->running, 0);
}

static void dev_close(void) {
    stream_stop();
    if (g_dev) { quad_close(g_dev); g_dev = NULL; }
    if (atomic_exchange(&g_shm->present, 0)) broadcast_presence(0);
}

static void dev_lost(void) {
    os_log(LOG, "device lost / stream failed; reopening");
    dev_close();
    dev_open();   // succeeds if it was only a stream error
    if (g_dev && g_start_count > 0) {
        char e[128];   // resume streaming for existing clients
        if (stream_start(e, sizeof e)) os_log_error(LOG, "resume failed: %{public}s", e);
    }
}

static int stream_start(char *err, size_t errlen) {
    if (!g_dev) dev_open();
    if (!g_dev) { snprintf(err, errlen, "QUAD-CAPTURE not connected"); return -1; }
    if (quad_streaming(g_dev)) return 0;
    memset(g_shm->in_ring, 0, sizeof g_shm->in_ring);
    memset(g_shm->out_ring, 0, sizeof g_shm->out_ring);
    memset(&g_rt, 0, sizeof g_rt);
    g_rt.out_offset = INT64_MIN;
    atomic_store(&g_shm->in_write_frame, 0);
    atomic_store(&g_shm->out_read_frame, 0);
    atomic_store(&g_shm->clock.seq, 0);
    atomic_fetch_add(&g_shm->generation, 1);
    publish_layout();
    int r = quad_stream_start(g_dev, g_rate, &g_cb);
    if (r) { snprintf(err, errlen, "stream start: %s", libusb_error_name(r)); return -1; }
    // Wait for the first capture data so the clock is valid when the HAL asks.
    for (int i = 0; i < 200 && atomic_load(&g_shm->clock.seq) == 0; i++) usleep(5000);
    if (atomic_load(&g_shm->clock.seq) == 0) {
        quad_stream_stop(g_dev);
        snprintf(err, errlen, "no capture data from device");
        return -1;
    }
    atomic_store(&g_shm->running, 1);
    os_log(LOG, "streaming at %u Hz", g_rate);
    return 0;
}

static int set_rate(unsigned hz, char *err, size_t errlen) {
    static const unsigned ok[] = {44100, 48000, 96000, 192000};   // device descriptors (captures/probe.txt)
    int valid = 0;
    for (size_t i = 0; i < sizeof ok / sizeof *ok; i++) valid |= ok[i] == hz;
    if (!valid) { snprintf(err, errlen, "unsupported rate %u", hz); return -1; }
    if (!g_dev) dev_open();
    if (!g_dev) { snprintf(err, errlen, "QUAD-CAPTURE not connected"); return -1; }
    int was = quad_streaming(g_dev);
    stream_stop();
    int r = quad_set_rate(g_dev, hz);
    if (r) { snprintf(err, errlen, "set rate: %s", libusb_error_name(r)); }
    else g_rate = hz;
    publish_layout();
    atomic_fetch_add(&g_shm->generation, 1);   // plug-in notices and runs a HAL rate change
    if (was && stream_start(err, errlen)) return -1;
    return r ? -1 : 0;
}

/* ---------------------------------------------------------------- hotplug + event thread */

static int LIBUSB_CALL hotplug_cb(libusb_context *ctx, libusb_device *dev, libusb_hotplug_event ev, void *ud) {
    (void)ctx; (void)dev; (void)ud;
    if (ev == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED) {
        dispatch_async(g_devq, ^{
            dev_open();
            if (g_start_count > 0) { char e[128]; stream_start(e, sizeof e); }
        });
    } else {
        dispatch_async(g_devq, ^{ os_log(LOG, "QUAD-CAPTURE unplugged"); dev_close(); });
    }
    return 0;
}

static void set_realtime(void) {
    if (quad_thread_realtime() != 0) os_log_error(LOG, "realtime policy failed");
}

static void *event_thread(void *arg) {
    (void)arg;
    pthread_setname_np("quadsilicon.usb");
    set_realtime();
    for (;;) libusb_handle_events_completed(g_ctx, NULL);
    return NULL;
}

/* ---------------------------------------------------------------- XPC */

struct peer_state { int starts; };

static void reply_err(xpc_object_t reply, const char *e) {
    xpc_dictionary_set_bool(reply, "ok", false);
    xpc_dictionary_set_string(reply, "err", e);
}

// MIDI OUT jack: packets from the CoreMIDI driver, sent in arrival order on devq.
static void midi_send(xpc_object_t msg) {
    size_t len = 0;
    const uint8_t *pk = xpc_dictionary_get_data(msg, "packets", &len);
    if (!pk || !len || len % 4 || len > QS_MIDI_MAX_SEND) return;
    uint8_t *copy = malloc(len);
    if (!copy) return;
    for (size_t i = 0; i < len; i += 4) {   // the port is cable 0; cable 1 is not for clients
        copy[i] = (uint8_t)(QS_MIDI_CABLE << 4 | (pk[i] & 0x0F));
        copy[i + 1] = pk[i + 1]; copy[i + 2] = pk[i + 2]; copy[i + 3] = pk[i + 3];
    }
    dispatch_async(g_devq, ^{
        if (g_dev) {
            int r = quad_send_midi(g_dev, copy, len);
            if (r) os_log_error(LOG, "MIDI out: %{public}s", libusb_error_name(r));
        }
        free(copy);
    });
}

static void handle_msg(xpc_connection_t peer, struct peer_state *ps, xpc_object_t msg) {
    int64_t op = xpc_dictionary_get_int64(msg, "op");
    if (op == QS_OP_MIDI_SEND) { midi_send(msg); return; }   // sent without a reply
    xpc_object_t reply = xpc_dictionary_create_reply(msg);
    if (!reply) return;
    char errbuf[160] = {0};
    char *err = errbuf;
    const size_t errlen = sizeof errbuf;
    __block int rc = 0;
    switch (op) {
    case QS_OP_ATTACH:
        xpc_dictionary_set_value(reply, "shm", g_shmem);
        break;
    case QS_OP_START:
        dispatch_sync(g_devq, ^{
            rc = stream_start(err, errlen);
            if (!rc) { g_start_count++; ps->starts++; }
        });
        break;
    case QS_OP_STOP:
        dispatch_sync(g_devq, ^{
            if (ps->starts > 0) { ps->starts--; g_start_count--; }
            if (g_start_count <= 0) { g_start_count = 0; stream_stop(); }
        });
        break;
    case QS_OP_SET_RATE: {
        unsigned hz = (unsigned)xpc_dictionary_get_int64(msg, "rate");
        dispatch_sync(g_devq, ^{ rc = set_rate(hz, err, errlen); });
        break;
    }
    case QS_OP_SYSEX: {
        size_t len = 0;
        const void *data = xpc_dictionary_get_data(msg, "data", &len);
        int64_t wait_ms = xpc_dictionary_get_int64(msg, "wait_ms");
        if (!data || len < 2 || len > 480) { rc = -1; snprintf(err, errlen, "bad sysex"); break; }
        uint8_t repbuf[512]; uint8_t *rep = repbuf; __block size_t rl = 0;
        dispatch_sync(g_devq, ^{
            if (!g_dev) dev_open();
            if (!g_dev) { rc = -1; snprintf(err, errlen, "QUAD-CAPTURE not connected"); return; }
            atomic_store(&g_reply_len, 0);
            int r = quad_send_sysex(g_dev, 1, data, len);
            if (r) { rc = -1; snprintf(err, errlen, "send: %s", libusb_error_name(r)); return; }
            for (int64_t t = 0; t < wait_ms && wait_ms <= 2000; t += 5) {
                if ((rl = atomic_load(&g_reply_len))) break;
                usleep(5000);
            }
            if (rl) memcpy(rep, g_reply, rl);
        });
        if (rl) xpc_dictionary_set_data(reply, "reply", rep, rl);
        break;
    }
    case QS_OP_SUBSCRIBE:
    case QS_OP_MIDI_SUBSCRIBE:
        dispatch_sync(g_subq, ^{ rc = sub_add(op == QS_OP_SUBSCRIBE ? g_subs : g_midi_subs, peer); });
        if (rc) snprintf(err, errlen, "too many subscribers");
        xpc_dictionary_set_bool(reply, "present", atomic_load(&g_shm->present));
        break;
    case QS_OP_STATUS:
        xpc_dictionary_set_bool(reply, "present", atomic_load(&g_shm->present));
        xpc_dictionary_set_bool(reply, "running", atomic_load(&g_shm->running));
        xpc_dictionary_set_int64(reply, "rate", atomic_load(&g_shm->sample_rate));
        xpc_dictionary_set_int64(reply, "in_ch", atomic_load(&g_shm->in_channels));
        xpc_dictionary_set_int64(reply, "out_ch", atomic_load(&g_shm->out_channels));
        xpc_dictionary_set_int64(reply, "xruns", atomic_load(&g_shm->xruns));
        xpc_dictionary_set_int64(reply, "usb_errors", atomic_load(&g_shm->usb_errors));
        break;
    default:
        rc = -1; snprintf(err, errlen, "unknown op %lld", op);
    }
    if (rc) reply_err(reply, err);
    else xpc_dictionary_set_bool(reply, "ok", true);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
}

static void on_peer(xpc_connection_t peer) {
    struct peer_state *ps = calloc(1, sizeof *ps);
    xpc_connection_set_event_handler(peer, ^(xpc_object_t ev) {
        if (xpc_get_type(ev) == XPC_TYPE_DICTIONARY) { handle_msg(peer, ps, ev); return; }
        if (ev == XPC_ERROR_CONNECTION_INVALID) {
            dispatch_sync(g_subq, ^{
                for (int i = 0; i < MAX_SUBS; i++) {
                    if (g_subs[i] == peer) g_subs[i] = NULL;
                    if (g_midi_subs[i] == peer) g_midi_subs[i] = NULL;
                }
            });
            // Client went away (e.g. coreaudiod restarted): drop its stream requests.
            int n = ps->starts;
            free(ps);
            if (n) dispatch_async(g_devq, ^{
                g_start_count -= n;
                if (g_start_count <= 0) { g_start_count = 0; stream_stop(); }
            });
        }
    });
    xpc_connection_resume(peer);
}

/* ---------------------------------------------------------------- main */

int main(void) {
    LOG = os_log_create("com.quadsilicon.daemon", "daemon");
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    g_ticks_per_sec = 1e9 * tb.denom / tb.numer;

    size_t page = (size_t)getpagesize();
    g_shm_size = (sizeof(struct qs_shm) + page - 1) & ~(page - 1);
    g_shm = mmap(NULL, g_shm_size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    if (g_shm == MAP_FAILED) { os_log_error(LOG, "mmap failed"); return 1; }
    memset(g_shm, 0, g_shm_size);
    g_shm->magic = QS_SHM_MAGIC;
    g_shm->version = QS_SHM_VERSION;
    g_shm->ring_frames = QS_RING_FRAMES;
    atomic_store(&g_shm->sample_rate, 44100);
    atomic_store(&g_shm->in_channels, QS_MAX_IN_CH);
    atomic_store(&g_shm->out_channels, QS_MAX_OUT_CH);
    g_shmem = xpc_shmem_create(g_shm, g_shm_size);

    g_devq = dispatch_queue_create("com.quadsilicon.dev", DISPATCH_QUEUE_SERIAL);
    g_subq = dispatch_queue_create("com.quadsilicon.subscribers", DISPATCH_QUEUE_SERIAL);

    if (libusb_init_context(&g_ctx, NULL, 0)) { os_log_error(LOG, "libusb init failed"); return 1; }
    pthread_t th;
    pthread_create(&th, NULL, event_thread, NULL);
    if (libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG)) {
        libusb_hotplug_register_callback(g_ctx, LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED | LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT,
                                         LIBUSB_HOTPLUG_ENUMERATE, QUAD_VID, QUAD_PID, LIBUSB_HOTPLUG_MATCH_ANY,
                                         hotplug_cb, NULL, NULL);
    } else {
        dispatch_async(g_devq, ^{ dev_open(); });
    }

    xpc_connection_t listener = xpc_connection_create_mach_service(
        QS_MACH_SERVICE, dispatch_queue_create("com.quadsilicon.xpc", DISPATCH_QUEUE_CONCURRENT),
        XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t ev) {
        if (xpc_get_type(ev) == XPC_TYPE_CONNECTION) on_peer((xpc_connection_t)ev);
    });
    xpc_connection_resume(listener);
    os_log(LOG, "quadsilicond ready");
    dispatch_main();
}
