// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// QuadSilicon MIDI: CoreMIDI driver (version 2 MIDIDriverInterface) for the QUAD-CAPTURE's
// 5-pin MIDI IN/OUT jacks.
//
// The USB device belongs to quadsilicond, so this driver never touches USB. It connects to the
// daemon's mach service, subscribes to the MIDI port (USB-MIDI cable 0) and exchanges USB-MIDI
// event packets with it (src/common/qs_shm.h, QS_OP_MIDI_*). The device shows up as
// "QUAD-CAPTURE" with one entity, one source (MIDI IN) and one destination (MIDI OUT); it is
// marked offline while the daemon is unreachable or the QUAD-CAPTURE is unplugged.
//
// Threads: CoreMIDI calls Start/Stop on the server's main run loop and Send on its I/O thread.
// Everything that touches the XPC connection or the encoder runs on g.q (serial); changes to
// CoreMIDI objects go back to the main run loop.
#include "../common/qs_shm.h"
#include "../common/usbmidi.h"

#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreMIDI/CoreMIDI.h>
#include <CoreMIDI/MIDIDriver.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <xpc/xpc.h>

#define FACTORY_UUID CFUUIDGetConstantUUIDWithBytes(NULL, 0x51, 0x56, 0xC3, 0x54, 0xAB, 0x6A, 0x4D, 0x2C, \
                                                    0x8E, 0xFB, 0x18, 0xD9, 0x58, 0x4F, 0x31, 0x8B)
#define RECONNECT_S 2

typedef struct {
    MIDIDriverInterface *iface;   // must be first: a MIDIDriverRef points here
    UInt32 refs;
    CFUUIDRef factory;
} Driver;

static struct {
    os_log_t log;
    dispatch_queue_t q;
    CFRunLoopRef main;
    MIDIDeviceRef device;
    MIDIEndpointRef source, dest;
    xpc_connection_t conn;        // g.q only
    int running;                  // g.q only
    struct usbmidi_enc enc;       // Send thread only (CoreMIDI calls Send serially)
} g;

/* ---------------------------------------------------------------- CoreMIDI objects */

static void set_online(int online) {
    CFRunLoopPerformBlock(g.main, kCFRunLoopCommonModes, ^{
        if (g.device) MIDIObjectSetIntegerProperty(g.device, kMIDIPropertyOffline, online ? 0 : 1);
    });
    CFRunLoopWakeUp(g.main);
}

static void received(const uint8_t *pk, size_t len, uint64_t time) {
    uint8_t bytes[1024];
    size_t n = usbmidi_decode(pk, len, QS_MIDI_CABLE, bytes, sizeof bytes);
    if (!n || !g.source) return;
    // One MIDIPacket: USB-MIDI packets carry whole messages (SysEx may continue in the next).
    Byte buf[sizeof(MIDIPacketList) + sizeof bytes];
    MIDIPacketList *pl = (MIDIPacketList *)buf;
    MIDIPacket *p = MIDIPacketListInit(pl);
    p = MIDIPacketListAdd(pl, sizeof buf, p, time, n, bytes);
    if (p) MIDIReceived(g.source, pl);
}

/* ---------------------------------------------------------------- daemon connection (g.q) */

static void connect_daemon(void);

static void schedule_reconnect(void) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RECONNECT_S * NSEC_PER_SEC), g.q, ^{
        if (g.running && !g.conn) connect_daemon();
    });
}

static void subscribe(xpc_connection_t conn) {
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(msg, "op", QS_OP_MIDI_SUBSCRIBE);
    xpc_connection_send_message_with_reply(conn, msg, g.q, ^(xpc_object_t reply) {
        if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) return;   // error: the handler retries
        if (!xpc_dictionary_get_bool(reply, "ok")) {
            const char *e = xpc_dictionary_get_string(reply, "err");
            os_log_error(g.log, "subscribe refused: %{public}s", e ? e : "?");
            return;
        }
        set_online(xpc_dictionary_get_bool(reply, "present"));
    });
    xpc_release(msg);
}

static void connect_daemon(void) {
    xpc_connection_t conn = xpc_connection_create_mach_service(QS_MACH_SERVICE, g.q, 0);
    if (!conn) { schedule_reconnect(); return; }
    xpc_connection_set_event_handler(conn, ^(xpc_object_t ev) {
        if (xpc_get_type(ev) == XPC_TYPE_DICTIONARY) {
            int64_t op = xpc_dictionary_get_int64(ev, "op");
            if (op == QS_EV_MIDI) {
                size_t len = 0;
                const uint8_t *pk = xpc_dictionary_get_data(ev, "packets", &len);
                if (pk) received(pk, len, xpc_dictionary_get_uint64(ev, "time"));
            } else if (op == QS_EV_PRESENCE) {
                set_online(xpc_dictionary_get_bool(ev, "present"));
            }
            return;
        }
        if (conn != g.conn) return;   // a connection we already dropped
        set_online(0);
        if (ev == XPC_ERROR_CONNECTION_INTERRUPTED) {
            // Daemon restarted: the connection reconnects by itself on the next message.
            os_log(g.log, "daemon connection interrupted; resubscribing");
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, RECONNECT_S * NSEC_PER_SEC), g.q, ^{
                if (g.conn == conn) subscribe(conn);
            });
        } else {
            os_log(g.log, "daemon unreachable; retrying");
            xpc_connection_cancel(conn);
            xpc_release(conn);
            g.conn = NULL;
            if (g.running) schedule_reconnect();
        }
    });
    g.conn = conn;
    xpc_connection_resume(conn);
    subscribe(conn);
}

/* ---------------------------------------------------------------- MIDIDriverInterface */

static OSStatus FindDevices(MIDIDriverRef self, MIDIDeviceListRef devList) { return noErr; }   // v1 only

static OSStatus Start(MIDIDriverRef self, MIDIDeviceListRef devList) {
    g.main = CFRunLoopGetCurrent();
    // Reuse the device this driver created before (CoreMIDI keeps it in the MIDI setup).
    MIDIEntityRef ent = 0;
    for (ItemCount i = 0; i < MIDIDeviceListGetNumberOfDevices(devList) && !ent; i++) {
        MIDIDeviceRef d = MIDIDeviceListGetDevice(devList, i);
        if (MIDIDeviceGetNumberOfEntities(d) > 0) { g.device = d; ent = MIDIDeviceGetEntity(d, 0); }
    }
    if (!ent) {
        OSStatus r = MIDIDeviceCreate(self, CFSTR("QUAD-CAPTURE"), CFSTR("QuadSilicon"), CFSTR("QUAD-CAPTURE"), &g.device);
        if (r == noErr) r = MIDIDeviceAddEntity(g.device, CFSTR("QUAD-CAPTURE MIDI"), false, 1, 1, &ent);
        if (r == noErr) r = MIDISetupAddDevice(g.device);
        if (r != noErr) { os_log_error(g.log, "device setup failed: %d", (int)r); return r; }
    }
    g.source = MIDIEntityGetSource(ent, 0);
    g.dest = MIDIEntityGetDestination(ent, 0);
    MIDIEndpointSetRefCons(g.dest, self, NULL);
    MIDIObjectSetIntegerProperty(g.device, kMIDIPropertyOffline, 1);
    memset(&g.enc, 0, sizeof g.enc);
    dispatch_async(g.q, ^{
        g.running = 1;
        if (!g.conn) connect_daemon();
    });
    os_log(g.log, "started");
    return noErr;
}

static OSStatus Stop(MIDIDriverRef self) {
    dispatch_sync(g.q, ^{
        g.running = 0;
        if (g.conn) { xpc_connection_cancel(g.conn); xpc_release(g.conn); g.conn = NULL; }
    });
    return noErr;
}

static OSStatus Configure(MIDIDriverRef self, MIDIDeviceRef device) { return noErr; }

// Hand packets to the daemon, at the packet's timestamp if it lies in the future.
static void send_packets(const uint8_t *pk, size_t len, MIDITimeStamp when) {
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(msg, "op", QS_OP_MIDI_SEND);
    xpc_dictionary_set_data(msg, "packets", pk, len);
    void (^go)(void) = ^{
        if (g.conn) xpc_connection_send_message(g.conn, msg);
        xpc_release(msg);   // plain C: the block does not retain msg
    };
    uint64_t now = mach_absolute_time();
    if (when > now) {
        static mach_timebase_info_data_t tb;
        if (!tb.denom) mach_timebase_info(&tb);
        uint64_t ns = (when - now) * tb.numer / tb.denom;
        if (ns > 1000000) { dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)ns), g.q, go); return; }
    }
    dispatch_async(g.q, go);
}

static OSStatus Send(MIDIDriverRef self, const MIDIPacketList *pl, void *ref1, void *ref2) {
    const MIDIPacket *p = &pl->packet[0];
    for (UInt32 i = 0; i < pl->numPackets; i++, p = MIDIPacketNext(p)) {
        uint8_t out[QS_MIDI_MAX_SEND];
        size_t o = 0;
        for (UInt16 k = 0; k < p->length; k++) {
            o += usbmidi_encode_byte(&g.enc, QS_MIDI_CABLE, p->data[k], out + o);
            if (o + 4 > sizeof out) { send_packets(out, o, p->timeStamp); o = 0; }
        }
        if (o) send_packets(out, o, p->timeStamp);
    }
    return noErr;
}

static OSStatus EnableSource(MIDIDriverRef self, MIDIEndpointRef src, Boolean enabled) { return noErr; }
static OSStatus Flush(MIDIDriverRef self, MIDIEndpointRef dest, void *ref1, void *ref2) { return noErr; }
static OSStatus Monitor(MIDIDriverRef self, MIDIEndpointRef dest, const MIDIPacketList *pl) { return noErr; }

/* ---------------------------------------------------------------- COM plumbing */

static HRESULT QueryInterface(void *self, REFIID iid, LPVOID *ppv) {
    CFUUIDRef want = CFUUIDCreateFromUUIDBytes(NULL, iid);
    int ok = CFEqual(want, IUnknownUUID) || CFEqual(want, kMIDIDriverInterface2ID);
    CFRelease(want);
    if (!ok) { *ppv = NULL; return E_NOINTERFACE; }
    ((Driver *)self)->refs++;
    *ppv = self;
    return S_OK;
}

static ULONG AddRef(void *self) { return ++((Driver *)self)->refs; }

static ULONG Release(void *self) {
    Driver *d = self;
    if (--d->refs) return d->refs;
    CFPlugInRemoveInstanceForFactory(d->factory);
    CFRelease(d->factory);
    free(d);
    return 0;
}

static MIDIDriverInterface g_iface = {
    NULL, QueryInterface, AddRef, Release,
    FindDevices, Start, Stop, Configure, Send, EnableSource, Flush, Monitor,
    NULL, NULL,   // SendPackets, MonitorEvents: version 3 only
};

void *QuadMIDI_Create(CFAllocatorRef alloc, CFUUIDRef type);
void *QuadMIDI_Create(CFAllocatorRef alloc, CFUUIDRef type) {
    if (!CFEqual(type, kMIDIDriverTypeID)) return NULL;
    if (!g.q) {
        g.log = os_log_create("com.quadsilicon.midi", "driver");
        g.q = dispatch_queue_create("com.quadsilicon.midi", DISPATCH_QUEUE_SERIAL);
    }
    Driver *d = calloc(1, sizeof *d);
    d->iface = &g_iface;
    d->refs = 1;
    d->factory = CFRetain(FACTORY_UUID);
    CFPlugInAddInstanceForFactory(d->factory);
    return d;
}
