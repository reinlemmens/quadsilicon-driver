// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// quadctl: command-line tool for the QUAD-CAPTURE.
//
// Talks to the device directly through libquad when nothing else holds it. When
// quadsilicond owns the device, rate/mixer/status commands go through its XPC service.
#include "../libquad/quad.h"
#include "../common/qs_shm.h"

#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <xpc/xpc.h>

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }

static void usage(void) {
    fprintf(stderr,
        "usage: quadctl <command> [args]\n"
        "  probe                       dump descriptors, endpoints, rate, layouts\n"
        "  status                      device / daemon status\n"
        "  rate [HZ]                   get or set the sample rate\n"
        "  stream [-r HZ] [-s SEC] [-o FILE.wav] [-t FREQ]\n"
        "                              stream directly: record capture to WAV (int32),\n"
        "                              optionally play a sine of FREQ Hz on outputs 1/2\n"
        "  sysex HEX..                 send raw SysEx on MIDI cable 1 (e.g. F0 41 .. F7)\n"
        "  dump                        RQ1 the full parameter block and print the reply\n"
        "  listen [-m] [SEC]           print SysEx the device sends (-m: enable meters)\n"
        "  set PARAM [CH] VALUE        DT1 one mixer/preamp parameter, PARAM one of:\n"
        "      locut phase sens comp gate attack release threshold ratio gain (per CH 0/1)\n"
        "      link outsel din meter asensmode asensmargin   (no CH)\n"
        "      vol IDX VALUE           (IDX 0..2, VALUE 0..1024)\n");
}

/* ---------------------------------------------------------------- daemon client */

static xpc_object_t daemon_call(xpc_object_t msg) {
    xpc_connection_t c = xpc_connection_create_mach_service(QS_MACH_SERVICE, NULL, 0);
    xpc_connection_set_event_handler(c, ^(xpc_object_t e) { (void)e; });
    xpc_connection_resume(c);
    xpc_object_t r = xpc_connection_send_message_with_reply_sync(c, msg);
    xpc_connection_cancel(c);
    if (xpc_get_type(r) != XPC_TYPE_DICTIONARY) return NULL;
    return r;
}

static int daemon_ok(xpc_object_t r, const char *what) {
    if (!r) { fprintf(stderr, "%s: daemon not reachable\n", what); return 0; }
    if (!xpc_dictionary_get_bool(r, "ok")) {
        const char *e = xpc_dictionary_get_string(r, "err");
        fprintf(stderr, "%s: %s\n", what, e ? e : "failed");
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- device access */

static quad_dev *open_direct(int quiet) {
    quad_dev *d = NULL;
    int r = quad_open(NULL, &d);
    if (r) {
        if (!quiet) fprintf(stderr, "cannot open QUAD-CAPTURE directly: %s\n", libusb_error_name(r));
        return NULL;
    }
    return d;
}

static void print_hex(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++) printf("%02X ", p[i]);
    printf("\n");
}

struct reply_ctx { struct quad_sysex_acc acc; uint8_t msg[512]; size_t len; int count, meters, quiet_meters; };
// Print every SysEx the device sends on cable 1; keep the first one as "the reply".
static void on_midi(void *ud, const uint8_t *pk, size_t len) {
    struct reply_ctx *rc = ud;
    uint8_t m[512];
    // quad_sysex_feed returns at most one message per call: feed one packet at a time.
    for (size_t i = 0; i + 4 <= len; i += 4) {
        size_t n = quad_sysex_feed(&rc->acc, 1, pk + i, 4, m, sizeof m);
        if (!n) continue;
        int meter = n == 29 && m[7] == 0x00 && m[8] == 0x0A && m[9] == 0x00 && m[10] == 0x01;
        rc->count++;
        if (meter && rc->quiet_meters) rc->meters++;
        if (!(meter && rc->quiet_meters) || rc->meters % 50 == 1) { printf("<- "); print_hex(m, n); fflush(stdout); }
        if (!rc->len) { memcpy(rc->msg, m, n); rc->len = n; }
    }
}

// Send SysEx and wait wait_ms for messages on cable 1; *rlen = the first one (0 = none).
// Returns -1 on error, 1 in direct mode (every message already printed), 0 via the daemon.
static int send_sysex(const uint8_t *msg, size_t len, int wait_ms, uint8_t *reply, size_t cap, size_t *rlen) {
    *rlen = 0;
    quad_dev *d = open_direct(1);
    if (d) {
        struct reply_ctx rc = {0};
        struct quad_callbacks cb = {.midi = on_midi, .ud = &rc};
        quad_midi_start(d, &cb);
        int r = quad_send_sysex(d, 1, msg, len);
        if (r) { fprintf(stderr, "send: %s\n", libusb_error_name(r)); quad_close(d); return -1; }
        // Wait the whole window: replies can be preceded by other messages.
        for (int t = 0; t < wait_ms; t += 10) quad_handle_events(d, 10);
        if (rc.len) { *rlen = rc.len < cap ? rc.len : cap; memcpy(reply, rc.msg, *rlen); }
        quad_close(d);
        return 1;   // direct mode: messages were printed as they arrived
    }
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(m, "op", QS_OP_SYSEX);
    xpc_dictionary_set_data(m, "data", msg, len);
    xpc_dictionary_set_int64(m, "wait_ms", wait_ms);
    xpc_object_t r = daemon_call(m);
    if (!daemon_ok(r, "sysex")) return -1;
    size_t n = 0;
    const void *p = xpc_dictionary_get_data(r, "reply", &n);
    if (p && n) { *rlen = n < cap ? n : cap; memcpy(reply, p, *rlen); }
    return 0;
}

/* ---------------------------------------------------------------- commands */

static int cmd_probe(void) {
    quad_dev *d = open_direct(0);
    if (!d) return 1;
    quad_dump_descriptors(d, stdout);
    unsigned hz; uint8_t st;
    int r = quad_get_rate(d, &hz, &st);
    if (r) printf("rate: %s\n", libusb_error_name(r));
    else printf("rate: %u Hz, status 0x%02x\n", hz, st);
    static const unsigned rates[] = {44100, 48000, 88200, 96000, 176400, 192000};
    for (size_t i = 0; i < sizeof rates / sizeof *rates; i++) {
        struct quad_stream_info in;
        int lr = quad_stream_layout(d, rates[i], &in);
        if (lr == 0)
            printf("layout %6u: play alt %u %u ch %u B, cap alt %u %u ch %u B, %u packets/s\n", rates[i],
                   in.play_alt, in.play_ch, in.play_maxpkt, in.cap_alt, in.cap_ch, in.cap_maxpkt,
                   in.packets_per_sec);
        else
            printf("layout %6u: %s\n", rates[i], libusb_error_name(lr));
    }
    quad_close(d);
    return 0;
}

static int cmd_status(void) {
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(m, "op", QS_OP_STATUS);
    xpc_object_t r = daemon_call(m);
    if (r && xpc_dictionary_get_bool(r, "ok")) {
        printf("daemon: running\n  device present: %s\n  streaming: %s\n  rate: %lld Hz\n"
               "  channels: %lld in / %lld out\n  xruns: %lld  usb errors: %lld\n",
               xpc_dictionary_get_bool(r, "present") ? "yes" : "no",
               xpc_dictionary_get_bool(r, "running") ? "yes" : "no",
               xpc_dictionary_get_int64(r, "rate"), xpc_dictionary_get_int64(r, "in_ch"),
               xpc_dictionary_get_int64(r, "out_ch"), xpc_dictionary_get_int64(r, "xruns"),
               xpc_dictionary_get_int64(r, "usb_errors"));
        return 0;
    }
    printf("daemon: not reachable\n");
    quad_dev *d = open_direct(0);
    if (!d) return 1;
    unsigned hz; uint8_t st;
    if (quad_get_rate(d, &hz, &st) == 0) printf("device: present, %u Hz (status 0x%02x)\n", hz, st);
    quad_close(d);
    return 0;
}

static int cmd_rate(int argc, char **argv) {
    quad_dev *d = open_direct(1);
    if (argc < 1) {
        if (d) {
            unsigned hz; uint8_t st;
            int r = quad_get_rate(d, &hz, &st);
            quad_close(d);
            if (r) { fprintf(stderr, "rate: %s\n", libusb_error_name(r)); return 1; }
            printf("%u\n", hz);
            return 0;
        }
        return cmd_status();
    }
    unsigned hz = (unsigned)strtoul(argv[0], NULL, 10);
    if (d) {
        int r = quad_set_rate(d, hz);
        quad_close(d);
        if (r) { fprintf(stderr, "set rate: %s\n", libusb_error_name(r)); return 1; }
        return 0;
    }
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(m, "op", QS_OP_SET_RATE);
    xpc_dictionary_set_int64(m, "rate", hz);
    return daemon_ok(daemon_call(m), "set rate") ? 0 : 1;
}

/* stream: record + optional tone */

struct stream_ctx {
    FILE *wav;
    uint64_t frames_written;
    unsigned cap_ch;
    double phase, step;
    int tone;
    uint64_t cap_packets, play_packets;
    int32_t peak[8];
    int failed;
    unsigned drop_play, drop_cap;
};

static void on_dropout(void *ud, int capture) {
    struct stream_ctx *c = ud;
    if (capture) c->drop_cap++; else c->drop_play++;
}

static void wav_header(FILE *f, unsigned rate, unsigned ch, uint64_t frames) {
    uint32_t data = (uint32_t)(frames * ch * 4);
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    uint32_t v = 36 + data; memcpy(h + 4, &v, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    v = 16; memcpy(h + 16, &v, 4);
    uint16_t s = 1; memcpy(h + 20, &s, 2);          // PCM
    s = (uint16_t)ch; memcpy(h + 22, &s, 2);
    memcpy(h + 24, &rate, 4);
    v = rate * ch * 4; memcpy(h + 28, &v, 4);
    s = (uint16_t)(ch * 4); memcpy(h + 32, &s, 2);
    s = 32; memcpy(h + 34, &s, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data, 4);
    fseek(f, 0, SEEK_SET);
    fwrite(h, 1, 44, f);
}

static void on_capture(void *ud, const int32_t *fr, unsigned n, unsigned ch, uint64_t st, uint64_t ht) {
    (void)st; (void)ht;
    struct stream_ctx *c = ud;
    c->cap_packets++;
    for (unsigned i = 0; i < n * ch; i++) {
        int32_t a = fr[i] < 0 ? -(fr[i] + 1) : fr[i];
        if (a > c->peak[i % ch]) c->peak[i % ch] = a;
    }
    if (c->wav) fwrite(fr, 4, n * ch, c->wav);
    c->frames_written += n;
}

static void on_playback(void *ud, int32_t *fr, unsigned n, unsigned ch, uint64_t st) {
    (void)st;
    struct stream_ctx *c = ud;
    c->play_packets++;
    for (unsigned i = 0; i < n; i++) {
        int32_t v = 0;
        if (c->tone) { v = (int32_t)(sin(c->phase) * 0.25 * 2147483647.0); c->phase += c->step; }
        for (unsigned k = 0; k < ch; k++) fr[i * ch + k] = k < 2 ? v : 0;
    }
    if (c->phase > 2 * M_PI) c->phase -= 2 * M_PI;
}

static void on_error(void *ud, int err) {
    struct stream_ctx *c = ud;
    fprintf(stderr, "stream error: %s\n", libusb_error_name(err));
    c->failed = 1;
}

static int cmd_stream(int argc, char **argv) {
    unsigned rate = 0; double secs = 5; const char *out = NULL; double tone = 0;
    int o;
    optind = 1;
    while ((o = getopt(argc + 1, argv - 1, "r:s:o:t:")) != -1) {
        switch (o) {
        case 'r': rate = (unsigned)atoi(optarg); break;
        case 's': secs = atof(optarg); break;
        case 'o': out = optarg; break;
        case 't': tone = atof(optarg); break;
        default: usage(); return 2;
        }
    }
    quad_dev *d = open_direct(0);
    if (!d) return 1;
    int r;
    if (rate) {
        if ((r = quad_set_rate(d, rate))) { fprintf(stderr, "set rate: %s\n", libusb_error_name(r)); quad_close(d); return 1; }
    } else {
        uint8_t st;
        if ((r = quad_get_rate(d, &rate, &st))) { fprintf(stderr, "get rate: %s\n", libusb_error_name(r)); quad_close(d); return 1; }
    }
    struct stream_ctx c = {0};
    struct quad_stream_info info;
    quad_stream_layout(d, rate, &info);
    c.cap_ch = info.cap_ch;
    c.tone = tone > 0;
    c.step = 2 * M_PI * tone / rate;
    if (out) {
        c.wav = fopen(out, "wb");
        if (!c.wav) { perror(out); quad_close(d); return 1; }
        wav_header(c.wav, rate, info.cap_ch, 0);
    }
    struct quad_callbacks cb = {.capture = on_capture, .playback = on_playback, .error = on_error,
                                .dropout = on_dropout, .ud = &c};
    signal(SIGINT, on_sig);
    if (quad_thread_realtime() != 0) fprintf(stderr, "warning: no real-time priority for the USB event loop\n");
    if ((r = quad_stream_start(d, rate, &cb))) {
        fprintf(stderr, "stream start: %s\n", libusb_error_name(r));
        quad_close(d);
        return 1;
    }
    const struct quad_stream_info *si = quad_stream_current(d);
    fprintf(stderr, "streaming %u Hz: play alt %u %u ch (max %u B), cap alt %u %u ch (max %u B), %u pkt/s\n",
            si->rate, si->play_alt, si->play_ch, si->play_maxpkt, si->cap_alt, si->cap_ch, si->cap_maxpkt,
            si->packets_per_sec);
    uint64_t target = (uint64_t)(secs * rate);
    while (!g_stop && !c.failed && c.frames_written < target) {
        quad_handle_events(d, 100);
        if (!c.cap_packets && c.play_packets > si->packets_per_sec) {
            fprintf(stderr, "no capture data after 1 s of playback\n");
            break;
        }
    }
    quad_stream_stop(d);
    if (*quad_stream_fail_detail(d)) fprintf(stderr, "  %s\n", quad_stream_fail_detail(d));
    quad_close(d);
    if (c.wav) { wav_header(c.wav, rate, c.cap_ch, c.frames_written); fclose(c.wav); }
    double secs_got = (double)c.frames_written / rate;
    fprintf(stderr, "captured %llu frames (%.2f s) in %llu packets, played %llu packets\n",
            (unsigned long long)c.frames_written, secs_got, (unsigned long long)c.cap_packets,
            (unsigned long long)c.play_packets);
    if (c.drop_play || c.drop_cap)
        fprintf(stderr, "dropouts: %u playback, %u capture transfers rescheduled late\n", c.drop_play, c.drop_cap);
    for (unsigned k = 0; k < c.cap_ch; k++)
        fprintf(stderr, "  in %u peak %.1f dBFS\n", k + 1,
                c.peak[k] ? 20 * log10(c.peak[k] / 2147483648.0) : -INFINITY);
    return c.frames_written ? 0 : 1;
}

static int parse_hex(int argc, char **argv, uint8_t *out, size_t cap) {
    size_t n = 0;
    for (int i = 0; i < argc; i++) {
        for (char *p = argv[i]; *p;) {
            while (*p == ' ' || *p == ',') p++;
            if (!*p) break;
            char *e;
            unsigned long v = strtoul(p, &e, 16);
            if (e == p || v > 0xFF || n >= cap) return -1;
            out[n++] = (uint8_t)v;
            p = e;
        }
    }
    return (int)n;
}

static int send_and_print(const uint8_t *m, size_t n, int wait_ms) {
    printf("-> "); print_hex(m, n);
    uint8_t rep[512]; size_t rl;
    int r = send_sysex(m, n, wait_ms, rep, sizeof rep, &rl);
    if (r < 0) return 1;
    if (r == 0 && rl) { printf("<- "); print_hex(rep, rl); }   // daemon: its one reply
    if (!rl && wait_ms) printf("(no reply within %d ms)\n", wait_ms);
    return 0;
}

static int cmd_sysex(int argc, char **argv) {
    uint8_t m[512];
    int n = parse_hex(argc, argv, m, sizeof m);
    if (n < 2 || m[0] != 0xF0 || m[n - 1] != 0xF7) { fprintf(stderr, "need F0 .. F7\n"); return 2; }
    return send_and_print(m, n, 300);
}

static int cmd_dump(void) {
    const uint8_t addr[4] = {0x01, 0x00, 0x00, 0x00};
    uint8_t m[32];
    size_t n = quad_build_rq1(m, addr, 0x3B);
    return send_and_print(m, n, 1500);
}

// Print every SysEx the device sends for SEC seconds; -m also enables the level meters
// (meter messages are then counted, not printed).
static int cmd_listen(int argc, char **argv) {
    int meters = argc > 0 && !strcmp(argv[0], "-m");
    double sec = argc > meters ? atof(argv[meters]) : 10;
    quad_dev *d = open_direct(1);
    if (!d) { fprintf(stderr, "listen needs direct USB access (stop the daemon)\n"); return 1; }
    struct reply_ctx rc = {.quiet_meters = meters};
    struct quad_callbacks cb = {.midi = on_midi, .ud = &rc};
    quad_midi_start(d, &cb);
    if (meters) {
        uint8_t m[32]; const uint8_t a[4] = {0x00, 0x0A, 0x00, 0x00}, on = 1;
        size_t n = quad_build_dt1(m, a, &on, 1);
        printf("-> "); print_hex(m, n);
        quad_send_sysex(d, 1, m, n);
    }
    printf("listening %.0f s…\n", sec);
    for (int t = 0; t < sec * 1000; t += 10) quad_handle_events(d, 10);
    if (meters) {
        uint8_t m[32]; const uint8_t a[4] = {0x00, 0x0A, 0x00, 0x00}, off = 0;
        size_t n = quad_build_dt1(m, a, &off, 1);
        quad_send_sysex(d, 1, m, n);
        for (int t = 0; t < 100; t += 10) quad_handle_events(d, 10);
    }
    printf("%d messages (%d meter)\n", rc.count, rc.meters);
    quad_close(d);
    return 0;
}

struct param { const char *name; uint8_t a1, a3; int per_ch; };
static const struct param params[] = {
    {"locut", 0x05, 0x01, 1}, {"phase", 0x05, 0x02, 1}, {"sens", 0x05, 0x04, 1},
    {"link", 0x05, 0x05, 0},  {"comp", 0x05, 0x06, 1},  {"gate", 0x05, 0x07, 1},
    {"attack", 0x05, 0x08, 1}, {"release", 0x05, 0x09, 1}, {"threshold", 0x05, 0x0A, 1},
    {"ratio", 0x05, 0x0B, 1}, {"gain", 0x05, 0x0C, 1},
};

static int cmd_set(int argc, char **argv) {
    if (argc < 2) { usage(); return 2; }
    uint8_t addr[4] = {0}, data[8], m[64];
    size_t dn = 1;
    const char *p = argv[0];
    if (!strcasecmp(p, "vol")) {
        if (argc < 3) { usage(); return 2; }
        unsigned idx = (unsigned)atoi(argv[1]), v = (unsigned)atoi(argv[2]);
        if (idx > 2 || v > 0xFFFFFF) { fprintf(stderr, "vol IDX 0..2 VALUE: linear gain 0..0x7FFFFF, 0x200000 = 0 dB\n"); return 2; }
        addr[1] = 0x06; addr[2] = (uint8_t)idx; addr[3] = 0x08;
        for (int i = 0; i < 6; i++) data[i] = (v >> (20 - 4 * i)) & 0xF;   // 6 nibbles, high first
        dn = 6;
    } else if (!strcasecmp(p, "outsel") || !strcasecmp(p, "din") || !strcasecmp(p, "meter") ||
               !strcasecmp(p, "asensmode") || !strcasecmp(p, "asensmargin")) {
        if (!strcasecmp(p, "outsel")) { addr[1] = 0x03; }
        else if (!strcasecmp(p, "din")) { addr[1] = 0x02; addr[3] = 0x04; }
        else if (!strcasecmp(p, "meter")) { addr[1] = 0x0A; }
        else if (!strcasecmp(p, "asensmode")) { addr[1] = 0x02; addr[2] = 0x01; addr[3] = 0x00; }
        else { addr[1] = 0x02; addr[2] = 0x01; addr[3] = 0x01; }
        data[0] = (uint8_t)atoi(argv[1]) & 0x7F;
    } else {
        const struct param *pp = NULL;
        for (size_t i = 0; i < sizeof params / sizeof *params; i++)
            if (!strcasecmp(p, params[i].name)) pp = &params[i];
        if (!pp) { fprintf(stderr, "unknown parameter %s\n", p); return 2; }
        unsigned ch = 0; const char *val = argv[1];
        if (pp->per_ch) {
            if (argc < 3) { fprintf(stderr, "%s needs CH (0/1) and VALUE\n", p); return 2; }
            ch = (unsigned)atoi(argv[1]); val = argv[2];
            if (ch > 1) { fprintf(stderr, "CH must be 0 or 1\n"); return 2; }
        }
        addr[1] = pp->a1; addr[2] = (uint8_t)ch; addr[3] = pp->a3;
        data[0] = (uint8_t)atoi(val) & 0x7F;
    }
    size_t n = quad_build_dt1(m, addr, data, dn);
    return send_and_print(m, n, 0);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(); return 2; }
    const char *c = argv[1];
    argc -= 2; argv += 2;
    if (!strcmp(c, "probe")) return cmd_probe();
    if (!strcmp(c, "status")) return cmd_status();
    if (!strcmp(c, "rate")) return cmd_rate(argc, argv);
    if (!strcmp(c, "stream")) return cmd_stream(argc, argv);
    if (!strcmp(c, "sysex")) return cmd_sysex(argc, argv);
    if (!strcmp(c, "dump")) return cmd_dump();
    if (!strcmp(c, "listen")) return cmd_listen(argc, argv);
    if (!strcmp(c, "set")) return cmd_set(argc, argv);
    usage();
    return 2;
}
