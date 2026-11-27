// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// libquad implementation. See quad.h.
#include "quad.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define XFERS_DEFAULT    8   /* isochronous transfers in flight per direction */
#define PKTS_DEFAULT     16  /* packets per transfer (2 ms at 8000 packets/s); 8x16 ran 2 min without a dropout, 8x8 had 4 */
#define RESUBMIT_TRIES   4   /* libusb moves its frame pointer on each failed try */
#define MAX_XFERS        16
#define FB_QUEUE         1024

struct quad_dev {
    libusb_context *ctx;
    libusb_device_handle *h;
    int own_ctx;
    int claimed[5];

    uint8_t ep_play, ep_cap, ep_midi_in, ep_midi_out;
    uint16_t midi_in_maxpkt;
    int high_speed;

    // streaming
    struct quad_callbacks cb;
    struct quad_stream_info info;
    atomic_int streaming;
    atomic_int stopping;
    char fail_detail[160];
    atomic_int active;            // transfers owned by libusb
    int nxfers, npkts;
    struct libusb_transfer *play_x[MAX_XFERS], *cap_x[MAX_XFERS];
    unsigned play_bpf, cap_bpf;   // bytes per frame
    uint64_t play_frames, cap_frames;
    unsigned nominal_rem, nominal_acc;
    unsigned nominal_base;
    uint16_t fbq[FB_QUEUE];
    unsigned fbq_head, fbq_tail;
    int32_t *scratch;             // capture conversion buffer

    // MIDI in
    struct libusb_transfer *midi_x;
    atomic_int midi_running;
    struct quad_callbacks midi_cb;
};

/* ---------------------------------------------------------------- open/close */

static void find_endpoints(quad_dev *d) {
    libusb_device *dev = libusb_get_device(d->h);
    struct libusb_config_descriptor *cfg;
    d->high_speed = libusb_get_device_speed(dev) >= LIBUSB_SPEED_HIGH;
    if (libusb_get_active_config_descriptor(dev, &cfg) != 0) return;
    for (int i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface *itf = &cfg->interface[i];
        for (int a = 0; a < itf->num_altsetting; a++) {
            const struct libusb_interface_descriptor *alt = &itf->altsetting[a];
            for (int e = 0; e < alt->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                int type = ep->bmAttributes & 3;
                int in = ep->bEndpointAddress & 0x80;
                if (alt->bInterfaceNumber == QUAD_IFACE_PLAY && type == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS && !in)
                    d->ep_play = ep->bEndpointAddress;
                if (alt->bInterfaceNumber == QUAD_IFACE_CAP && type == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS && in)
                    d->ep_cap = ep->bEndpointAddress;
                if (alt->bInterfaceNumber == QUAD_IFACE_MIDI && type == LIBUSB_TRANSFER_TYPE_BULK) {
                    if (in) { d->ep_midi_in = ep->bEndpointAddress; d->midi_in_maxpkt = ep->wMaxPacketSize & 0x7ff; }
                    else d->ep_midi_out = ep->bEndpointAddress;
                }
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    // Fall back to the device's fixed endpoints.
    if (!d->ep_play) d->ep_play = 0x05;
    if (!d->ep_cap) d->ep_cap = 0x85;
}

int quad_open(libusb_context *ctx, quad_dev **out) {
    quad_dev *d = calloc(1, sizeof *d);
    if (!d) return LIBUSB_ERROR_NO_MEM;
    int r;
    if (!ctx) {
        if ((r = libusb_init_context(&ctx, NULL, 0)) != 0) { free(d); return r; }
        d->own_ctx = 1;
    }
    d->ctx = ctx;
    d->h = libusb_open_device_with_vid_pid(ctx, QUAD_VID, QUAD_PID);
    if (!d->h) { r = LIBUSB_ERROR_NO_DEVICE; goto fail; }

    int cfgv = 0;
    libusb_get_configuration(d->h, &cfgv);
    if (cfgv != 1 && (r = libusb_set_configuration(d->h, 1)) != 0) goto fail;

    for (int i = 0; i <= QUAD_IFACE_MIDI; i++) {
        r = libusb_claim_interface(d->h, i);
        if (r == 0) d->claimed[i] = 1;
        else if (i != QUAD_IFACE_MIDI) goto fail;
        else fprintf(stderr, "libquad: cannot claim MIDI interface: %s\n", libusb_error_name(r));
    }
    find_endpoints(d);
    *out = d;
    return 0;
fail:
    quad_close(d);
    return r;
}

void quad_close(quad_dev *d) {
    if (!d) return;
    quad_stream_stop(d);
    quad_midi_stop(d);
    if (d->h) {
        for (int i = 0; i < 5; i++) if (d->claimed[i]) {
            if (i <= QUAD_IFACE_CAP) libusb_set_interface_alt_setting(d->h, i, 0);
            libusb_release_interface(d->h, i);
        }
        libusb_close(d->h);
    }
    if (d->own_ctx) libusb_exit(d->ctx);
    free(d->scratch);
    free(d);
}

libusb_device_handle *quad_handle(quad_dev *d) { return d->h; }

/* ---------------------------------------------------------------- descriptors */

static void hexdump(FILE *f, const unsigned char *p, int n) {
    for (int i = 0; i < n; i++) fprintf(f, "%02x%s", p[i], (i + 1) % 16 ? " " : "\n        ");
    fprintf(f, "\n");
}

void quad_dump_descriptors(quad_dev *d, FILE *f) {
    libusb_device *dev = libusb_get_device(d->h);
    struct libusb_device_descriptor dd;
    libusb_get_device_descriptor(dev, &dd);
    fprintf(f, "device %04x:%04x bcdUSB %x class %02x speed %d configs %d\n",
            dd.idVendor, dd.idProduct, dd.bcdUSB, dd.bDeviceClass,
            libusb_get_device_speed(dev), dd.bNumConfigurations);
    struct libusb_config_descriptor *cfg;
    if (libusb_get_active_config_descriptor(dev, &cfg) != 0) { fprintf(f, "no active config\n"); return; }
    fprintf(f, "config %d: %d interfaces\n", cfg->bConfigurationValue, cfg->bNumInterfaces);
    if (cfg->extra_length) { fprintf(f, "  config extra: "); hexdump(f, cfg->extra, cfg->extra_length); }
    for (int i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface *itf = &cfg->interface[i];
        for (int a = 0; a < itf->num_altsetting; a++) {
            const struct libusb_interface_descriptor *alt = &itf->altsetting[a];
            fprintf(f, "  iface %d alt %d class %02x/%02x/%02x eps %d\n", alt->bInterfaceNumber,
                    alt->bAlternateSetting, alt->bInterfaceClass, alt->bInterfaceSubClass,
                    alt->bInterfaceProtocol, alt->bNumEndpoints);
            if (alt->extra_length) { fprintf(f, "    extra: "); hexdump(f, alt->extra, alt->extra_length); }
            for (int e = 0; e < alt->bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &alt->endpoint[e];
                static const char *types[] = {"control", "iso", "bulk", "interrupt"};
                fprintf(f, "    ep 0x%02x %s attr 0x%02x maxpkt 0x%04x interval %d", ep->bEndpointAddress,
                        types[ep->bmAttributes & 3], ep->bmAttributes, ep->wMaxPacketSize, ep->bInterval);
                if ((ep->bmAttributes & 3) == 1)
                    fprintf(f, " (%u bytes/interval)",
                            (ep->wMaxPacketSize & 0x7ff) * (1 + ((ep->wMaxPacketSize >> 11) & 3)));
                fprintf(f, "\n");
                if (ep->extra_length) { fprintf(f, "      extra: "); hexdump(f, ep->extra, ep->extra_length); }
            }
        }
    }
    libusb_free_config_descriptor(cfg);
}

/* ---------------------------------------------------------------- sample rate */

int quad_get_rate(quad_dev *d, unsigned *hz, uint8_t *status) {
    uint8_t b[4] = {0};
    int r = libusb_control_transfer(d->h, 0xC0, 0x03, 0x0001, 0x0000, b, 4, 1000);
    if (r < 0) return r;
    if (r < 4) return LIBUSB_ERROR_IO;
    if (hz) *hz = b[0] | (b[1] << 8) | (b[2] << 16);
    if (status) *status = b[3];
    return 0;
}

int quad_set_rate(quad_dev *d, unsigned hz) {
    if (!quad_rate_supported(d, hz)) return LIBUSB_ERROR_NOT_SUPPORTED;
    uint8_t b[4] = {0x40, hz & 0xff, (hz >> 8) & 0xff, (hz >> 16) & 0xff};
    int r = libusb_control_transfer(d->h, 0x40, 0x03, 0x0008, 0x0000, b, 4, 1000);
    if (r < 0) return r;
    for (int i = 0; i < 40; i++) {
        unsigned cur; uint8_t st;
        if ((r = quad_get_rate(d, &cur, &st)) != 0) return r;
        if (st & 0x02) return LIBUSB_ERROR_IO;
        if (!(st & 0x01) && cur == hz) return 0;
        usleep(200000);
    }
    return LIBUSB_ERROR_TIMEOUT;
}

/* ---------------------------------------------------------------- layout */

// Look for a UAC1-style FORMAT_TYPE descriptor (0x24/0x02) in an altsetting's extra bytes.
static int alt_format(const struct libusb_interface_descriptor *alt, unsigned hz,
                      unsigned *ch, unsigned *subframe, int *has_rates) {
    const unsigned char *p = alt->extra;
    int n = alt->extra_length;
    *has_rates = 0;
    while (n >= 2 && p[0] >= 2 && p[0] <= n) {
        if (p[1] == 0x24 && p[0] >= 8 && p[2] == 0x02 && p[3] == 0x01) {
            *ch = p[4]; *subframe = p[5];
            int nf = p[7];
            *has_rates = 1;
            if (nf == 0 && p[0] >= 14) {
                unsigned lo = p[8] | p[9] << 8 | p[10] << 16, hi = p[11] | p[12] << 8 | p[13] << 16;
                return hz >= lo && hz <= hi;
            }
            for (int i = 0; i < nf && 8 + 3 * i + 2 < p[0]; i++) {
                unsigned f = p[8 + 3 * i] | p[9 + 3 * i] << 8 | p[10 + 3 * i] << 16;
                if (f == hz) return 1;
            }
            return 0;
        }
        n -= p[0]; p += p[0];
    }
    return 0;
}

// Altsetting of `iface` whose format descriptor lists `hz`. Returns the altsetting, 0 when the
// descriptors list rates but none matches (rate not supported), or 1 when they list no rates.
static unsigned pick_alt(quad_dev *d, int iface, unsigned hz, unsigned *ch) {
    struct libusb_config_descriptor *cfg;
    unsigned alt_found = 1;
    int any_rates = 0;
    if (libusb_get_active_config_descriptor(libusb_get_device(d->h), &cfg) != 0) return 1;
    if (iface < cfg->bNumInterfaces) {
        const struct libusb_interface *itf = &cfg->interface[iface];
        for (int a = 0; a < itf->num_altsetting; a++) {
            unsigned c, sf; int has;
            int match = alt_format(&itf->altsetting[a], hz, &c, &sf, &has);
            any_rates |= has;
            if (match && sf == 4) {
                alt_found = itf->altsetting[a].bAlternateSetting;
                *ch = c;
                any_rates = 0;
                break;
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return any_rates ? 0 : alt_found;
}

// bInterval and max bytes per service interval of endpoint `epaddr` in altsetting `alt`
// (libusb_get_max_iso_packet_size only looks at the first altsetting with that endpoint).
static void ep_desc(quad_dev *d, int iface, unsigned alt, uint8_t epaddr, int *interval, unsigned *maxpkt) {
    struct libusb_config_descriptor *cfg;
    *interval = 1; *maxpkt = 0;
    if (libusb_get_active_config_descriptor(libusb_get_device(d->h), &cfg) != 0) return;
    if (iface < cfg->bNumInterfaces) {
        const struct libusb_interface *itf = &cfg->interface[iface];
        for (int a = 0; a < itf->num_altsetting; a++) {
            if (itf->altsetting[a].bAlternateSetting != alt) continue;
            for (int e = 0; e < itf->altsetting[a].bNumEndpoints; e++) {
                const struct libusb_endpoint_descriptor *ep = &itf->altsetting[a].endpoint[e];
                if (ep->bEndpointAddress != epaddr) continue;
                *interval = ep->bInterval ? ep->bInterval : 1;
                *maxpkt = (ep->wMaxPacketSize & 0x7ff) * (1 + ((ep->wMaxPacketSize >> 11) & 3));
            }
        }
    }
    libusb_free_config_descriptor(cfg);
}

int quad_rate_supported(quad_dev *d, unsigned hz) {
    unsigned ch;
    return pick_alt(d, QUAD_IFACE_PLAY, hz, &ch) != 0 && pick_alt(d, QUAD_IFACE_CAP, hz, &ch) != 0;
}

int quad_stream_layout(quad_dev *d, unsigned hz, struct quad_stream_info *info) {
    memset(info, 0, sizeof *info);
    info->rate = hz;
    // <= 96 kHz -> 4 playback / 6 capture slots, else 2 / 2.
    // The device's format descriptors agree and take precedence.
    info->play_ch = hz <= 96000 ? 4 : 2;
    info->cap_ch  = hz <= 96000 ? 6 : 2;
    info->play_alt = pick_alt(d, QUAD_IFACE_PLAY, hz, &info->play_ch);
    info->cap_alt  = pick_alt(d, QUAD_IFACE_CAP, hz, &info->cap_ch);
    if (getenv("QS_PLAY_ALT")) info->play_alt = atoi(getenv("QS_PLAY_ALT"));
    if (getenv("QS_CAP_ALT"))  info->cap_alt  = atoi(getenv("QS_CAP_ALT"));
    if (getenv("QS_PLAY_CH"))  info->play_ch  = atoi(getenv("QS_PLAY_CH"));
    if (getenv("QS_CAP_CH"))   info->cap_ch   = atoi(getenv("QS_CAP_CH"));
    if (!info->play_alt || !info->cap_alt) return LIBUSB_ERROR_NOT_SUPPORTED;
    int iv, civ;
    ep_desc(d, QUAD_IFACE_PLAY, info->play_alt, d->ep_play, &iv, &info->play_maxpkt);
    ep_desc(d, QUAD_IFACE_CAP, info->cap_alt, d->ep_cap, &civ, &info->cap_maxpkt);
    info->packets_per_sec = d->high_speed ? 8000u >> (iv - 1) : 1000u;
    if (!info->play_maxpkt || !info->cap_maxpkt) return LIBUSB_ERROR_NOT_FOUND;
    if (info->play_ch > 8 || info->cap_ch > 8 || !info->play_ch || !info->cap_ch) return LIBUSB_ERROR_INVALID_PARAM;
    return 0;
}

/* ---------------------------------------------------------------- streaming */

static unsigned next_nominal(quad_dev *d) {
    unsigned n = d->nominal_base;
    d->nominal_acc += d->nominal_rem;
    if (d->nominal_acc >= d->info.packets_per_sec) { d->nominal_acc -= d->info.packets_per_sec; n++; }
    return n;
}

static void fill_play(quad_dev *d, struct libusb_transfer *x) {
    unsigned maxf = d->info.play_maxpkt / d->play_bpf;
    unsigned char *p = x->buffer;
    for (int i = 0; i < x->num_iso_packets; i++) {
        unsigned n;
        if (d->fbq_head != d->fbq_tail) { n = d->fbq[d->fbq_tail]; d->fbq_tail = (d->fbq_tail + 1) % FB_QUEUE; }
        else n = next_nominal(d);
        if (n > maxf) n = maxf;
        if (d->cb.playback && n) d->cb.playback(d->cb.ud, (int32_t *)p, n, d->info.play_ch, d->play_frames);
        else memset(p, 0, n * d->play_bpf);
        d->play_frames += n;
        x->iso_packet_desc[i].length = n * d->play_bpf;
        p += n * d->play_bpf;
    }
    x->length = (int)(p - x->buffer);
}

static const char *xfer_status_name(int st) {
    static const char *n[] = {"completed", "error", "timed out", "cancelled", "stall", "no device", "overflow"};
    return st >= 0 && st < 7 ? n[st] : "?";
}

static void stream_failed(quad_dev *d, int err) {
    if (!atomic_exchange(&d->stopping, 1) && d->cb.error) d->cb.error(d->cb.ud, err);
}

// Record why the stream stopped (first failure only), then stop it.
static void xfer_failed(quad_dev *d, struct libusb_transfer *x, const char *dir, int submit_err) {
    if (!atomic_load(&d->stopping)) {
        int bad = -1, bad_st = 0;
        for (int i = 0; i < x->num_iso_packets; i++)
            if (x->iso_packet_desc[i].status != LIBUSB_TRANSFER_COMPLETED) { bad = i; bad_st = x->iso_packet_desc[i].status; break; }
        if (submit_err)
            snprintf(d->fail_detail, sizeof d->fail_detail, "%s resubmit failed: %s (play %llu / cap %llu frames)",
                     dir, libusb_error_name(submit_err), (unsigned long long)d->play_frames, (unsigned long long)d->cap_frames);
        else
            snprintf(d->fail_detail, sizeof d->fail_detail, "%s transfer %s, first bad packet %d (%s) (play %llu / cap %llu frames)",
                     dir, xfer_status_name(x->status), bad, bad >= 0 ? xfer_status_name(bad_st) : "-",
                     (unsigned long long)d->play_frames, (unsigned long long)d->cap_frames);
    }
    stream_failed(d, submit_err ? submit_err : LIBUSB_ERROR_IO);
}

const char *quad_stream_fail_detail(quad_dev *d) { return d->fail_detail; }

// Resubmit a streaming transfer. On macOS an isochronous submit fails with kIOReturnIsoTooOld
// (LIBUSB_ERROR_OTHER) when the event thread was late: libusb schedules 4 frames ahead or
// right after the previous transfer, and advances its per-endpoint frame pointer even when the
// submit fails, so trying again lands on a later frame. The skipped slot is a dropout.
static int resubmit(quad_dev *d, struct libusb_transfer *x, int *dropped) {
    int r = 0;
    *dropped = 0;
    for (int i = 0; i < RESUBMIT_TRIES; i++) {
        r = libusb_submit_transfer(x);
        if (r == 0 || r == LIBUSB_ERROR_NO_DEVICE) break;
        *dropped = 1;
    }
    return r;
}

// Deliver `n` frames of silence on the capture timeline (for a skipped capture transfer).
static void cap_gap(quad_dev *d, unsigned n, uint64_t now) {
    unsigned chunk = d->info.cap_maxpkt / d->cap_bpf;
    memset(d->scratch, 0, (size_t)chunk * d->cap_bpf);
    while (n) {
        unsigned k = n < chunk ? n : chunk;
        if (d->cb.capture) d->cb.capture(d->cb.ud, d->scratch, k, d->info.cap_ch, d->cap_frames, now);
        d->cap_frames += k;
        n -= k;
    }
}

int quad_thread_realtime(void) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ns_to_abs = (double)tb.denom / tb.numer;
    thread_time_constraint_policy_data_t p = {
        .period = (uint32_t)(1000000 * ns_to_abs),      // 1 ms
        .computation = (uint32_t)(150000 * ns_to_abs),  // 0.15 ms
        .constraint = (uint32_t)(500000 * ns_to_abs),   // 0.5 ms
        .preemptible = 1,
    };
    kern_return_t kr = thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY,
                                         (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    return kr == KERN_SUCCESS ? 0 : LIBUSB_ERROR_OTHER;
}

static void LIBUSB_CALL play_cb(struct libusb_transfer *x) {
    quad_dev *d = x->user_data;
    if (x->status != LIBUSB_TRANSFER_COMPLETED || atomic_load(&d->stopping)) {
        if (x->status == LIBUSB_TRANSFER_NO_DEVICE || x->status == LIBUSB_TRANSFER_ERROR) xfer_failed(d, x, "playback", 0);
        atomic_fetch_sub(&d->active, 1);
        return;
    }
    fill_play(d, x);
    int dropped;
    int sr = resubmit(d, x, &dropped);
    if (dropped && d->cb.dropout) d->cb.dropout(d->cb.ud, 0);
    if (sr != 0) { atomic_fetch_sub(&d->active, 1); xfer_failed(d, x, "playback", sr); }
}

static void LIBUSB_CALL cap_cb(struct libusb_transfer *x) {
    quad_dev *d = x->user_data;
    if (x->status != LIBUSB_TRANSFER_COMPLETED || atomic_load(&d->stopping)) {
        if (x->status == LIBUSB_TRANSFER_NO_DEVICE || x->status == LIBUSB_TRANSFER_ERROR) xfer_failed(d, x, "capture", 0);
        atomic_fetch_sub(&d->active, 1);
        return;
    }
    uint64_t now = mach_absolute_time();
    for (int i = 0; i < x->num_iso_packets; i++) {
        struct libusb_iso_packet_descriptor *pd = &x->iso_packet_desc[i];
        unsigned n = pd->status == LIBUSB_TRANSFER_COMPLETED ? pd->actual_length / d->cap_bpf : 0;
        unsigned next = (d->fbq_head + 1) % FB_QUEUE;
        if (next != d->fbq_tail) { d->fbq[d->fbq_head] = (uint16_t)n; d->fbq_head = next; }
        if (n && d->cb.capture) {
            const unsigned char *src = libusb_get_iso_packet_buffer(x, i);
            memcpy(d->scratch, src, n * d->cap_bpf);   // packet buffers may be unaligned
            d->cb.capture(d->cb.ud, d->scratch, n, d->info.cap_ch, d->cap_frames, now);
        }
        d->cap_frames += n;
    }
    int dropped;
    int sr = resubmit(d, x, &dropped);
    if (dropped) {
        // The device produced a transfer's worth of frames nobody received: keep the capture
        // frame counter on the device clock by filling the gap with silence.
        cap_gap(d, (unsigned)((uint64_t)d->info.rate * x->num_iso_packets / d->info.packets_per_sec), now);
        if (d->cb.dropout) d->cb.dropout(d->cb.ud, 1);
    }
    if (d->cb.cap_done) d->cb.cap_done(d->cb.ud, d->cap_frames, now);
    if (sr != 0) { atomic_fetch_sub(&d->active, 1); xfer_failed(d, x, "capture", sr); }
}

static void free_xfers(quad_dev *d) {
    for (int i = 0; i < MAX_XFERS; i++) {
        if (d->play_x[i]) { free(d->play_x[i]->buffer); libusb_free_transfer(d->play_x[i]); d->play_x[i] = NULL; }
        if (d->cap_x[i])  { free(d->cap_x[i]->buffer);  libusb_free_transfer(d->cap_x[i]);  d->cap_x[i]  = NULL; }
    }
}

int quad_stream_start(quad_dev *d, unsigned hz, const struct quad_callbacks *cb) {
    if (atomic_load(&d->streaming)) return LIBUSB_ERROR_BUSY;
    int r = quad_stream_layout(d, hz, &d->info);
    if (r) return r;
    d->cb = *cb;
    d->nxfers = getenv("QS_XFERS") ? atoi(getenv("QS_XFERS")) : XFERS_DEFAULT;
    d->npkts  = getenv("QS_PKTS")  ? atoi(getenv("QS_PKTS"))  : PKTS_DEFAULT;
    if (d->nxfers < 2 || d->nxfers > MAX_XFERS) d->nxfers = XFERS_DEFAULT;
    if (d->npkts < 1 || d->npkts > 64) d->npkts = PKTS_DEFAULT;
    d->play_bpf = d->info.play_ch * 4;
    d->cap_bpf  = d->info.cap_ch * 4;
    d->play_frames = d->cap_frames = 0;
    d->fbq_head = d->fbq_tail = 0;
    d->nominal_base = hz / d->info.packets_per_sec;
    d->nominal_rem  = hz % d->info.packets_per_sec;
    d->nominal_acc  = 0;
    atomic_store(&d->stopping, 0);
    d->fail_detail[0] = 0;

    // Reset both interfaces to alt 0, then select the streaming alt; playback first.
    libusb_set_interface_alt_setting(d->h, QUAD_IFACE_PLAY, 0);
    libusb_set_interface_alt_setting(d->h, QUAD_IFACE_CAP, 0);
    if ((r = libusb_set_interface_alt_setting(d->h, QUAD_IFACE_PLAY, d->info.play_alt)) != 0) return r;
    if ((r = libusb_set_interface_alt_setting(d->h, QUAD_IFACE_CAP, d->info.cap_alt)) != 0) goto fail_alt;

    // Max packet sizes of the selected altsettings (from quad_stream_layout).
    int mp = (int)d->info.play_maxpkt;
    int mc = (int)d->info.cap_maxpkt;
    free(d->scratch);
    d->scratch = malloc(mc + 16);

    for (int i = 0; i < d->nxfers; i++) {
        d->play_x[i] = libusb_alloc_transfer(d->npkts);
        d->cap_x[i]  = libusb_alloc_transfer(d->npkts);
        if (!d->play_x[i] || !d->cap_x[i]) { r = LIBUSB_ERROR_NO_MEM; goto fail_x; }
        libusb_fill_iso_transfer(d->play_x[i], d->h, d->ep_play, calloc(d->npkts, mp), mp * d->npkts,
                                 d->npkts, play_cb, d, 0);
        libusb_fill_iso_transfer(d->cap_x[i], d->h, d->ep_cap, calloc(d->npkts, mc), mc * d->npkts,
                                 d->npkts, cap_cb, d, 0);
        libusb_set_iso_packet_lengths(d->cap_x[i], mc);
        if (!d->play_x[i]->buffer || !d->cap_x[i]->buffer) { r = LIBUSB_ERROR_NO_MEM; goto fail_x; }
    }
    // Playback first: the device clocks playback from the capture stream (implicit feedback).
    for (int i = 0; i < d->nxfers; i++) {
        fill_play(d, d->play_x[i]);
        if ((r = libusb_submit_transfer(d->play_x[i])) != 0) goto fail_submit;
        atomic_fetch_add(&d->active, 1);
    }
    for (int i = 0; i < d->nxfers; i++) {
        if ((r = libusb_submit_transfer(d->cap_x[i])) != 0) goto fail_submit;
        atomic_fetch_add(&d->active, 1);
    }
    atomic_store(&d->streaming, 1);
    if (d->ep_midi_in && !atomic_load(&d->midi_running) && cb->midi) quad_midi_start(d, cb);
    return 0;

fail_submit:
    atomic_store(&d->streaming, 1);
    quad_stream_stop(d);
    return r;
fail_x:
    free_xfers(d);
fail_alt:
    libusb_set_interface_alt_setting(d->h, QUAD_IFACE_PLAY, 0);
    libusb_set_interface_alt_setting(d->h, QUAD_IFACE_CAP, 0);
    return r;
}

void quad_stream_stop(quad_dev *d) {
    if (!atomic_load(&d->streaming)) return;
    atomic_store(&d->stopping, 1);
    for (int i = 0; i < d->nxfers; i++) {
        if (d->play_x[i]) libusb_cancel_transfer(d->play_x[i]);
        if (d->cap_x[i])  libusb_cancel_transfer(d->cap_x[i]);
    }
    for (int i = 0; i < 300 && atomic_load(&d->active) > 0; i++) {
        struct timeval tv = {0, 10000};
        libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);
    }
    free_xfers(d);
    libusb_set_interface_alt_setting(d->h, QUAD_IFACE_CAP, 0);
    libusb_set_interface_alt_setting(d->h, QUAD_IFACE_PLAY, 0);
    atomic_store(&d->active, 0);
    atomic_store(&d->streaming, 0);
}

int quad_streaming(quad_dev *d) { return atomic_load(&d->streaming); }
const struct quad_stream_info *quad_stream_current(quad_dev *d) { return &d->info; }

int quad_handle_events(quad_dev *d, int timeout_ms) {
    struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    return libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);
}

/* ---------------------------------------------------------------- MIDI */

static void LIBUSB_CALL midi_cb(struct libusb_transfer *x) {
    quad_dev *d = x->user_data;
    if (x->status == LIBUSB_TRANSFER_COMPLETED && x->actual_length && d->midi_cb.midi)
        d->midi_cb.midi(d->midi_cb.ud, x->buffer, x->actual_length);
    if ((x->status == LIBUSB_TRANSFER_COMPLETED || x->status == LIBUSB_TRANSFER_TIMED_OUT) &&
        atomic_load(&d->midi_running) && libusb_submit_transfer(x) == 0)
        return;
    atomic_store(&d->midi_running, 0);
}

int quad_midi_start(quad_dev *d, const struct quad_callbacks *cb) {
    if (!d->ep_midi_in || !d->claimed[QUAD_IFACE_MIDI]) return LIBUSB_ERROR_NOT_SUPPORTED;
    if (atomic_load(&d->midi_running)) return 0;
    d->midi_cb = *cb;
    if (!d->midi_x) {
        d->midi_x = libusb_alloc_transfer(0);
        unsigned len = d->midi_in_maxpkt ? d->midi_in_maxpkt : 64;
        libusb_fill_bulk_transfer(d->midi_x, d->h, d->ep_midi_in, malloc(len), len, midi_cb, d, 0);
    }
    atomic_store(&d->midi_running, 1);
    int r = libusb_submit_transfer(d->midi_x);
    if (r) atomic_store(&d->midi_running, 0);
    return r;
}

void quad_midi_stop(quad_dev *d) {
    if (!d->midi_x) return;
    if (atomic_load(&d->midi_running)) {
        atomic_store(&d->midi_running, 0);
        libusb_cancel_transfer(d->midi_x);
        for (int i = 0; i < 100; i++) {
            struct timeval tv = {0, 10000};
            libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);
            if (!atomic_load(&d->midi_running)) break;
        }
    }
    free(d->midi_x->buffer);
    libusb_free_transfer(d->midi_x);
    d->midi_x = NULL;
}

size_t quad_pack_sysex(uint8_t *pk, size_t cap, unsigned cable, const uint8_t *msg, size_t len) {
    size_t o = 0;
    for (size_t i = 0; i < len && o + 4 <= cap;) {
        size_t left = len - i, n;
        uint8_t cin;
        if (left > 3) { cin = 0x4; n = 3; }
        else { n = left; cin = (uint8_t)(0x4 + n); }   // 5: 1 byte, 6: 2 bytes, 7: 3 bytes (end)
        pk[o] = (uint8_t)((cable & 0xF) << 4 | cin);
        pk[o + 1] = msg[i];
        pk[o + 2] = n > 1 ? msg[i + 1] : 0;
        pk[o + 3] = n > 2 ? msg[i + 2] : 0;
        o += 4; i += n;
    }
    return o;
}

int quad_send_sysex(quad_dev *d, unsigned cable, const uint8_t *msg, size_t len) {
    if (!d->ep_midi_out || !d->claimed[QUAD_IFACE_MIDI]) return LIBUSB_ERROR_NOT_SUPPORTED;
    if (len < 2 || msg[0] != 0xF0 || msg[len - 1] != 0xF7) return LIBUSB_ERROR_INVALID_PARAM;
    uint8_t pk[1024];
    size_t o = quad_pack_sysex(pk, sizeof pk, cable, msg, len);
    int done = 0;
    int r = libusb_bulk_transfer(d->h, d->ep_midi_out, pk, (int)o, &done, 1000);
    return r ? r : (done == (int)o ? 0 : LIBUSB_ERROR_IO);
}

int quad_send_midi(quad_dev *d, const uint8_t *pk, size_t len) {
    if (!d->ep_midi_out || !d->claimed[QUAD_IFACE_MIDI]) return LIBUSB_ERROR_NOT_SUPPORTED;
    if (!len || len % 4) return LIBUSB_ERROR_INVALID_PARAM;
    int done = 0;
    int r = libusb_bulk_transfer(d->h, d->ep_midi_out, (uint8_t *)pk, (int)len, &done, 1000);
    return r ? r : (done == (int)len ? 0 : LIBUSB_ERROR_IO);
}

size_t quad_sysex_feed(struct quad_sysex_acc *acc, unsigned cable, const uint8_t *pkts,
                       size_t len, uint8_t *msg, size_t cap) {
    static const uint8_t cin_len[16] = {0, 0, 2, 3, 3, 1, 2, 3, 3, 3, 3, 3, 2, 2, 3, 1};
    size_t done = 0;
    for (size_t i = 0; i + 4 <= len; i += 4) {
        const uint8_t *p = pkts + i;
        if ((p[0] >> 4) != cable) continue;
        unsigned cin = p[0] & 0xF;
        if (cin < 0x4 || cin > 0x7) continue;
        for (unsigned k = 0; k < cin_len[cin]; k++) {
            uint8_t b = p[1 + k];
            if (b == 0xF0) acc->len = 0;
            if (acc->len < sizeof acc->buf) acc->buf[acc->len++] = b;
            if (b == 0xF7) {
                done = acc->len < cap ? acc->len : cap;
                memcpy(msg, acc->buf, done);
                acc->len = 0;
            }
        }
    }
    return done;
}

static uint8_t roland_sum(const uint8_t *p, size_t n) {
    unsigned s = 0;
    for (size_t i = 0; i < n; i++) s += p[i];
    return (uint8_t)((128 - s % 128) % 128);
}

size_t quad_build_dt1(uint8_t *out, const uint8_t addr[4], const uint8_t *data, size_t n) {
    static const uint8_t hdr[] = {0xF0, 0x41, 0x10, 0x00, 0x00, 0x56, 0x12};
    size_t o = sizeof hdr;
    memcpy(out, hdr, o);
    memcpy(out + o, addr, 4);
    memcpy(out + o + 4, data, n);
    out[o + 4 + n] = roland_sum(out + o, 4 + n);
    out[o + 5 + n] = 0xF7;
    return o + 6 + n;
}

size_t quad_build_rq1(uint8_t *out, const uint8_t addr[4], uint32_t size) {
    static const uint8_t hdr[] = {0xF0, 0x41, 0x10, 0x00, 0x00, 0x56, 0x11};
    size_t o = sizeof hdr;
    memcpy(out, hdr, o);
    memcpy(out + o, addr, 4);
    // Roland sizes are four 7-bit groups.
    out[o + 4] = (size >> 21) & 0x7F; out[o + 5] = (size >> 14) & 0x7F;
    out[o + 6] = (size >> 7) & 0x7F;  out[o + 7] = size & 0x7F;
    out[o + 8] = roland_sum(out + o, 8);
    out[o + 9] = 0xF7;
    return o + 10;
}
