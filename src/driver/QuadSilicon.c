// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Sweele bv
// QuadSilicon.c - Core Audio AudioServerPlugIn (HAL driver) for the Roland QUAD-CAPTURE.
//
// Architecture
// ------------
// The USB device is owned by quadsilicond, a root LaunchDaemon. This plug-in never touches
// USB. It runs inside coreaudiod's (sandboxed) driver host and talks to the daemon over XPC
// (mach service QS_MACH_SERVICE, listed in Info.plist under AudioServerPlugIn_MachServices so
// the sandbox allows the lookup). On QS_OP_ATTACH the daemon hands over one xpc_shmem region
// (struct qs_shm, see src/common/qs_shm.h) that holds:
//   - device state (present, running, sample_rate, generation, ...),
//   - a seqlock-protected clock anchor mapping device sample time <-> mach_absolute_time(),
//   - an input ring (6 ch) and an output ring (4 ch) of interleaved float32, both indexed by
//     device sample time modulo QS_RING_FRAMES.
//
// The object tree is the NullAudio shape without a box:
//   plug-in (kAudioObjectPlugInObject) -> device -> { input stream, output stream,
//                                                     output volume, output mute }
// The volume and mute controls are software: the device has no USB volume (its OUTPUT knob is
// analog), so DoIOOperation scales playback before it goes into the output ring. Their values
// are kept in the host's storage (WriteToStorage), so they survive restarts of coreaudiod.
//
// Timing: GetZeroTimeStamp derives period boundaries (period = QS_ZTS_PERIOD = ring size)
// from the daemon's clock anchor, so the sample times the HAL passes to DoIOOperation are in
// the daemon's frame-counter timeline and can be used directly as ring indices. The seed is
// the shm generation, which the daemon bumps whenever the clock restarts.
//
// Threads:
//   - HAL property/config threads: lock-free reads of atomics; connection management and
//     StartIO/StopIO are serialized by g_lock (XPC round trips happen only here).
//   - HAL IO thread: GetZeroTimeStamp / DoIOOperation. No locks, allocation, XPC or logging.
//     The shm mapping is only replaced while no IO is running, so the IO thread can use it
//     without synchronization beyond an atomic pointer load.
//   - g_queue (serial): XPC event handler + a 1 Hz poll timer that (re)attaches to the daemon,
//     watches shm->present (hot-plug) and shm->sample_rate (rate changes made via quadctl)
//     and notifies the HAL.

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <xpc/xpc.h>

#include "../common/qs_shm.h"
#include "qs_volume.h"

// ---------------------------------------------------------------------------------------------
// Tunables. Latency and safety offsets are FIRST GUESSES, to be tuned on real hardware.
// ---------------------------------------------------------------------------------------------
#define QS_INPUT_SAFETY_OFFSET   96u   // frames
#define QS_OUTPUT_SAFETY_OFFSET  192u  // frames
#define QS_INPUT_LATENCY         48u   // frames
#define QS_OUTPUT_LATENCY        48u   // frames

#define QS_RING_GUARD            2048u // frames of the ring treated as "being rewritten"
#define QS_XPC_TIMEOUT_S         2.0   // ATTACH / STOP / generic
#define QS_START_TIMEOUT_S       4.0   // daemon replies after first capture packet (~1 s)
#define QS_SET_RATE_TIMEOUT_S    6.0
#define QS_POLL_INTERVAL_NS      (1ull * NSEC_PER_SEC)
#define QS_ATTACH_BACKOFF_MAX_S  30u
#define QS_RATE_QUIET_NS         (2ull * NSEC_PER_SEC) // ignore shm rate mismatch after we set it

#define QS_DEVICE_NAME           "QUAD-CAPTURE"
#define QS_MANUFACTURER          "QuadSilicon"
#define QS_DEVICE_UID            "QuadSilicon_QUAD-CAPTURE"
#define QS_MODEL_UID             "QuadSilicon_UA-55"
#define QS_DEFAULT_RATE          44100u

#define QS_UNUSED(x) (void)(x)

// Cookie passed to RequestDeviceConfigurationChange when the rate change originated from the
// daemon (e.g. quadctl): the device is already at the new rate, don't send QS_OP_SET_RATE.
#define QS_CHANGE_EXTERNAL ((void *)(uintptr_t)1)

enum {
    kObjectID_PlugIn       = kAudioObjectPlugInObject,
    kObjectID_Device       = 2,
    kObjectID_Stream_Input = 3,
    kObjectID_Stream_Output = 4,
    kObjectID_Volume_Output = 5,
    kObjectID_Mute_Output   = 6,
};

#define QS_STORAGE_VOLUME CFSTR("output volume")
#define QS_STORAGE_MUTE   CFSTR("output mute")

static const UInt32 kSupportedRates[] = { 44100, 48000, 96000 };   // 192 kHz is 2-channel, not offered
#define QS_NUM_RATES ((UInt32)(sizeof(kSupportedRates) / sizeof(kSupportedRates[0])))

// ---------------------------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------------------------
static AudioServerPlugInHostRef g_host;
static _Atomic UInt32           g_plugin_refcount = 0;
static os_log_t                 g_log;

static pthread_mutex_t          g_lock = PTHREAD_MUTEX_INITIALIZER; // connection + IO start/stop
static dispatch_queue_t         g_queue;
static dispatch_source_t        g_timer;

// Connection (g_conn and g_shm_size are protected by g_lock).
static xpc_connection_t         g_conn;
static _Atomic uint64_t         g_conn_epoch;
static _Atomic bool             g_conn_broken;
static _Atomic bool             g_attached;     // connection healthy and shm mapped/validated
static struct qs_shm *_Atomic   g_shm;          // stays mapped after a disconnect until remap
static size_t                   g_shm_size;

// Device state.
static _Atomic UInt32           g_rate_hz = QS_DEFAULT_RATE; // what the HAL has been told
static _Atomic UInt32           g_pending_rate;               // outstanding config change
static _Atomic uint64_t         g_rate_quiet_until;           // mach time
static _Atomic UInt32           g_io_count;
static _Atomic bool             g_stream_in_active = true;
static _Atomic bool             g_stream_out_active = true;

// Software output volume (scalar 0..1) and mute. Written by the HAL property threads, read by
// the IO thread. g_io_gain is the gain the last WriteMix ended at (IO thread only).
static _Atomic float            g_volume = 1.0f;
static _Atomic bool             g_mute;
static float                    g_io_gain = 1.0f;

// Synthetic clock (used only until the daemon's anchor is valid).
static _Atomic uint64_t         g_synth_anchor;
static _Atomic UInt32           g_synth_gen;
static double                   g_ticks_per_sec;  // mach ticks per second (set in Initialize)
static double                   g_ticks_per_ns;

// Owned by g_queue.
static bool                     g_last_alive = true;
static uint64_t                 g_next_attach_attempt; // mach time
static unsigned                 g_attach_backoff_s = 1;
static bool                     g_logged_attach_failure;
static uint32_t                 g_last_xruns, g_last_usb_errors;

// ---------------------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------------------
static bool qs_rate_supported(UInt32 r) {
    for (UInt32 i = 0; i < QS_NUM_RATES; i++)
        if (kSupportedRates[i] == r) return true;
    return false;
}

static bool qs_rate_supported_f(Float64 r) {
    if (!(r > 0.0) || r > 1e6) return false;
    UInt32 ri = (UInt32)llround(r);
    return fabs(r - (Float64)ri) < 0.5 && qs_rate_supported(ri);
}

static void qs_fill_asbd(AudioStreamBasicDescription *d, UInt32 ch, Float64 rate) {
    d->mSampleRate       = rate;
    d->mFormatID         = kAudioFormatLinearPCM;
    d->mFormatFlags      = kAudioFormatFlagsNativeFloatPacked;
    d->mBytesPerPacket   = (UInt32)sizeof(Float32) * ch;
    d->mFramesPerPacket  = 1;
    d->mBytesPerFrame    = (UInt32)sizeof(Float32) * ch;
    d->mChannelsPerFrame = ch;
    d->mBitsPerChannel   = 32;
    d->mReserved         = 0;
}

static uint64_t qs_ns_to_ticks(uint64_t ns) { return (uint64_t)((double)ns * g_ticks_per_ns); }

// Alive policy:
//  - never attached (no mapping yet, daemon not reachable): report alive so the device is
//    listed and selectable from boot; StartIO will fail until the daemon is reachable.
//  - attached: alive iff the daemon reports the hardware present.
//  - connection lost after having been attached: not alive (until re-attached), so the HAL
//    stops IO on it and we can remap the new daemon's shared memory.
static bool qs_alive(void) {
    struct qs_shm *s = atomic_load(&g_shm);
    if (!s) return true;
    if (!atomic_load(&g_attached)) return false;
    return atomic_load(&s->present) != 0;
}

static void qs_notify(AudioObjectID obj, AudioObjectPropertySelector sel) {
    if (!g_host) return;
    AudioObjectPropertyAddress a = { sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
    g_host->PropertiesChanged(g_host, obj, 1, &a);
}

// ---------------------------------------------------------------------------------------------
// Software volume
// ---------------------------------------------------------------------------------------------
static void qs_volume_load(void) {
    if (!g_host) return;
    CFPropertyListRef v = NULL;
    if (g_host->CopyFromStorage(g_host, QS_STORAGE_VOLUME, &v) == 0 && v) {
        float f;
        if (CFGetTypeID(v) == CFNumberGetTypeID() && CFNumberGetValue((CFNumberRef)v, kCFNumberFloatType, &f))
            atomic_store(&g_volume, qs_vol_clamp_scalar(f));
        CFRelease(v);
    }
    v = NULL;
    if (g_host->CopyFromStorage(g_host, QS_STORAGE_MUTE, &v) == 0 && v) {
        if (CFGetTypeID(v) == CFBooleanGetTypeID()) atomic_store(&g_mute, CFBooleanGetValue((CFBooleanRef)v));
        CFRelease(v);
    }
    g_io_gain = qs_vol_gain(atomic_load(&g_volume), atomic_load(&g_mute));
    os_log(g_log, "output volume %.1f dB%{public}s", qs_vol_scalar_to_db(atomic_load(&g_volume)),
           atomic_load(&g_mute) ? " (muted)" : "");
}

// Persists the current values off the caller's thread (the HAL's property thread).
static void qs_volume_save(void) {
    AudioServerPlugInHostRef host = g_host;
    if (!host) return;
    dispatch_async(g_queue, ^{
        float f = atomic_load(&g_volume);
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberFloatType, &f);
        if (n) {
            host->WriteToStorage(host, QS_STORAGE_VOLUME, n);
            CFRelease(n);
        }
        host->WriteToStorage(host, QS_STORAGE_MUTE, atomic_load(&g_mute) ? kCFBooleanTrue : kCFBooleanFalse);
    });
}

// Sets the volume scalar; notifies and persists if it changed.
static void qs_volume_set(float s) {
    s = qs_vol_clamp_scalar(s);
    if (atomic_exchange(&g_volume, s) == s) return;
    if (g_host) {
        AudioObjectPropertyAddress a[2] = {
            { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
            { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
        };
        g_host->PropertiesChanged(g_host, kObjectID_Volume_Output, 2, a);
    }
    qs_volume_save();
}

static void qs_mute_set(bool m) {
    if (atomic_exchange(&g_mute, m) == m) return;
    qs_notify(kObjectID_Mute_Output, kAudioBooleanControlPropertyValue);
    qs_volume_save();
}

// Ask the HAL to schedule a nominal-rate change. Always asynchronous: the Host may call back
// into PerformDeviceConfigurationChange, and we must not be holding locks then.
static void qs_request_rate_change(UInt32 rate, void *cookie) {
    atomic_store(&g_pending_rate, rate);
    AudioServerPlugInHostRef host = g_host;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        host->RequestDeviceConfigurationChange(host, kObjectID_Device, rate, cookie);
    });
}

// ---------------------------------------------------------------------------------------------
// XPC
// ---------------------------------------------------------------------------------------------
struct qs_call {
    _Atomic int          refs;
    dispatch_semaphore_t sem;
    xpc_object_t         reply;
};

static void qs_call_unref(struct qs_call *c) {
    if (atomic_fetch_sub(&c->refs, 1) == 1) {
        if (c->reply) xpc_release(c->reply);
        dispatch_release(c->sem);
        free(c);
    }
}

// Synchronous request/reply with a timeout (xpc_connection_send_message_with_reply_sync has
// none, and a hung daemon must not wedge coreaudiod). Returns a retained dictionary or NULL.
static xpc_object_t qs_xpc_call(xpc_connection_t conn, xpc_object_t msg, double timeout_s) {
    struct qs_call *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    atomic_init(&c->refs, 2);
    c->sem = dispatch_semaphore_create(0);

    xpc_connection_send_message_with_reply(conn, msg,
        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(xpc_object_t r) {
            c->reply = xpc_retain(r);
            dispatch_semaphore_signal(c->sem);
            qs_call_unref(c);
        });

    xpc_object_t out = NULL;
    long w = dispatch_semaphore_wait(c->sem,
                 dispatch_time(DISPATCH_TIME_NOW, (int64_t)(timeout_s * (double)NSEC_PER_SEC)));
    if (w == 0) {
        out = c->reply;
        c->reply = NULL;
    } else {
        os_log_error(g_log, "XPC request timed out after %.1f s", timeout_s);
    }
    qs_call_unref(c);

    if (out && xpc_get_type(out) != XPC_TYPE_DICTIONARY) {
        if (xpc_get_type(out) == XPC_TYPE_ERROR) {
            const char *d = xpc_dictionary_get_string(out, XPC_ERROR_KEY_DESCRIPTION);
            os_log_error(g_log, "XPC error: %{public}s", d ? d : "?");
        }
        xpc_release(out);
        out = NULL;
    }
    return out;
}

// Sends {op, [rate]} and returns true if the reply says ok. Caller holds g_lock.
static bool qs_simple_op_locked(int64_t op, int64_t rate, double timeout_s) {
    if (!g_conn) return false;
    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(msg, "op", op);
    if (op == QS_OP_SET_RATE) xpc_dictionary_set_int64(msg, "rate", rate);
    xpc_object_t reply = qs_xpc_call(g_conn, msg, timeout_s);
    xpc_release(msg);
    if (!reply) return false;
    bool ok = xpc_dictionary_get_bool(reply, "ok");
    if (!ok) {
        const char *e = xpc_dictionary_get_string(reply, "err");
        os_log_error(g_log, "daemon op %lld failed: %{public}s", (long long)op, e ? e : "(no error string)");
    }
    xpc_release(reply);
    return ok;
}

static void qs_conn_drop_locked(void) {
    atomic_store(&g_attached, false);
    if (g_conn) {
        atomic_fetch_add(&g_conn_epoch, 1); // silence the old connection's event handler
        xpc_connection_cancel(g_conn);
        xpc_release(g_conn);
        g_conn = NULL;
    }
}

// Establishes the connection and maps the daemon's shared memory. Caller holds g_lock.
static bool qs_attach_locked(void) {
    if (g_conn && atomic_load(&g_attached) && !atomic_load(&g_conn_broken)) return true;

    struct qs_shm *old = atomic_load(&g_shm);
    if (old && atomic_load(&g_io_count) > 0) {
        // The IO thread may be using the old mapping; remap only once IO has stopped.
        return false;
    }

    qs_conn_drop_locked();

    uint64_t epoch = atomic_fetch_add(&g_conn_epoch, 1) + 1;
    atomic_store(&g_conn_broken, false);

    xpc_connection_t conn = xpc_connection_create_mach_service(QS_MACH_SERVICE, g_queue, 0);
    if (!conn) return false;
    xpc_connection_set_event_handler(conn, ^(xpc_object_t ev) {
        if (xpc_get_type(ev) != XPC_TYPE_ERROR) return; // no daemon-initiated messages yet
        if (atomic_load(&g_conn_epoch) != epoch) return; // stale connection
        atomic_store(&g_conn_broken, true);
        atomic_store(&g_attached, false);
        os_log(g_log, "daemon connection %{public}s",
               ev == XPC_ERROR_CONNECTION_INTERRUPTED ? "interrupted" : "invalidated");
    });
    xpc_connection_resume(conn);
    g_conn = conn;

    xpc_object_t msg = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(msg, "op", QS_OP_ATTACH);
    xpc_object_t reply = qs_xpc_call(conn, msg, QS_XPC_TIMEOUT_S);
    xpc_release(msg);
    if (!reply) goto fail;

    if (!xpc_dictionary_get_bool(reply, "ok")) {
        const char *e = xpc_dictionary_get_string(reply, "err");
        os_log_error(g_log, "attach refused: %{public}s", e ? e : "(no error string)");
        goto fail_reply;
    }
    xpc_object_t shmobj = xpc_dictionary_get_value(reply, "shm");
    if (!shmobj || xpc_get_type(shmobj) != XPC_TYPE_SHMEM) {
        os_log_error(g_log, "attach reply has no shm");
        goto fail_reply;
    }
    void *addr = NULL;
    size_t sz = xpc_shmem_map(shmobj, &addr);
    if (sz == 0 || !addr) {
        os_log_error(g_log, "xpc_shmem_map failed");
        goto fail_reply;
    }
    struct qs_shm *s = (struct qs_shm *)addr;
    if (sz < sizeof(struct qs_shm) || s->magic != QS_SHM_MAGIC || s->version != QS_SHM_VERSION ||
        s->ring_frames != QS_RING_FRAMES) {
        os_log_error(g_log, "bad shm: size %zu (want >= %zu) magic 0x%08x version %u ring %u",
                     sz, sizeof(struct qs_shm), s->magic, s->version, s->ring_frames);
        munmap(addr, sz);
        goto fail_reply;
    }
    xpc_release(reply);

    if (old) {
        atomic_store(&g_shm, NULL);
        munmap(old, g_shm_size);
    }
    g_shm_size = sz;
    atomic_store_explicit(&g_shm, s, memory_order_release);
    atomic_store(&g_attached, true);
    os_log(g_log, "attached to daemon: present=%u rate=%u gen=%u",
           atomic_load(&s->present), atomic_load(&s->sample_rate), atomic_load(&s->generation));
    return true;

fail_reply:
    xpc_release(reply);
fail:
    qs_conn_drop_locked();
    return false;
}

static void qs_attach_attempt_locked(void) {
    bool ok = qs_attach_locked();
    if (ok) {
        g_attach_backoff_s = 1;
        g_logged_attach_failure = false;
    } else {
        if (!g_logged_attach_failure) {
            os_log(g_log, "daemon not reachable (%s); will retry", QS_MACH_SERVICE);
            g_logged_attach_failure = true;
        }
        g_next_attach_attempt = mach_absolute_time() + qs_ns_to_ticks((uint64_t)g_attach_backoff_s * NSEC_PER_SEC);
        g_attach_backoff_s = g_attach_backoff_s * 2 > QS_ATTACH_BACKOFF_MAX_S ? QS_ATTACH_BACKOFF_MAX_S : g_attach_backoff_s * 2;
    }
}

// 1 Hz poll on g_queue.
static void qs_poll(void *ctx) {
    QS_UNUSED(ctx);

    bool need = !atomic_load(&g_attached) || atomic_load(&g_conn_broken);
    if (need && mach_absolute_time() >= g_next_attach_attempt) {
        pthread_mutex_lock(&g_lock);
        if (!atomic_load(&g_attached) || atomic_load(&g_conn_broken)) qs_attach_attempt_locked();
        pthread_mutex_unlock(&g_lock);
    }

    bool alive = qs_alive();
    if (alive != g_last_alive) {
        g_last_alive = alive;
        os_log(g_log, "device is %{public}s", alive ? "alive" : "dead");
        qs_notify(kObjectID_Device, kAudioDevicePropertyDeviceIsAlive);
    }

    struct qs_shm *s = atomic_load(&g_shm);
    if (s && atomic_load(&g_attached) && atomic_load(&s->present)) {
        UInt32 r = atomic_load(&s->sample_rate);
        if (qs_rate_supported(r) && r != atomic_load(&g_rate_hz) && atomic_load(&g_pending_rate) == 0 &&
            mach_absolute_time() >= atomic_load(&g_rate_quiet_until)) {
            os_log(g_log, "daemon rate changed externally: %u -> %u", atomic_load(&g_rate_hz), r);
            qs_request_rate_change(r, QS_CHANGE_EXTERNAL);
        }

        uint32_t x = atomic_load(&s->xruns), u = atomic_load(&s->usb_errors);
        if (x != g_last_xruns || u != g_last_usb_errors) {
            os_log_debug(g_log, "xruns=%u usb_errors=%u", x, u);
            g_last_xruns = x;
            g_last_usb_errors = u;
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Forward declarations (vtable)
// ---------------------------------------------------------------------------------------------
static HRESULT  QS_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG    QS_AddRef(void *inDriver);
static ULONG    QS_Release(void *inDriver);
static OSStatus QS_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus QS_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                                const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
static OSStatus QS_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus QS_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                   const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus QS_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                      const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus QS_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                    UInt64 inChangeAction, void *inChangeInfo);
static OSStatus QS_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                  UInt64 inChangeAction, void *inChangeInfo);
static Boolean  QS_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                               const AudioObjectPropertyAddress *inAddress);
static OSStatus QS_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                      const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
static OSStatus QS_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                       const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
                                       const void *inQualifierData, UInt32 *outDataSize);
static OSStatus QS_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                   const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
                                   const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
static OSStatus QS_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                   const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
                                   const void *inQualifierData, UInt32 inDataSize, const void *inData);
static OSStatus QS_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus QS_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus QS_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                    Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
static OSStatus QS_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                     UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
static OSStatus QS_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                    UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus QS_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID,
                                 UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                 const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus QS_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                  UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gInterface = {
    ._reserved                        = NULL,
    .QueryInterface                   = QS_QueryInterface,
    .AddRef                           = QS_AddRef,
    .Release                          = QS_Release,
    .Initialize                       = QS_Initialize,
    .CreateDevice                     = QS_CreateDevice,
    .DestroyDevice                    = QS_DestroyDevice,
    .AddDeviceClient                  = QS_AddDeviceClient,
    .RemoveDeviceClient               = QS_RemoveDeviceClient,
    .PerformDeviceConfigurationChange = QS_PerformDeviceConfigurationChange,
    .AbortDeviceConfigurationChange   = QS_AbortDeviceConfigurationChange,
    .HasProperty                      = QS_HasProperty,
    .IsPropertySettable               = QS_IsPropertySettable,
    .GetPropertyDataSize              = QS_GetPropertyDataSize,
    .GetPropertyData                  = QS_GetPropertyData,
    .SetPropertyData                  = QS_SetPropertyData,
    .StartIO                          = QS_StartIO,
    .StopIO                           = QS_StopIO,
    .GetZeroTimeStamp                 = QS_GetZeroTimeStamp,
    .WillDoIOOperation                = QS_WillDoIOOperation,
    .BeginIOOperation                 = QS_BeginIOOperation,
    .DoIOOperation                    = QS_DoIOOperation,
    .EndIOOperation                   = QS_EndIOOperation,
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef        gDriverRef    = &gInterfacePtr;

// ---------------------------------------------------------------------------------------------
// Factory and IUnknown
// ---------------------------------------------------------------------------------------------
__attribute__((visibility("default")))
void *QuadSilicon_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID);

void *QuadSilicon_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    QS_UNUSED(inAllocator);
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) return gDriverRef;
    return NULL;
}

static HRESULT QS_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    if (inDriver != gDriverRef || !outInterface) return kAudioHardwareBadObjectError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (!req) return kAudioHardwareIllegalOperationError;
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
        atomic_fetch_add(&g_plugin_refcount, 1);
        *outInterface = gDriverRef;
        r = S_OK;
    }
    CFRelease(req);
    return r;
}

static ULONG QS_AddRef(void *inDriver) {
    if (inDriver != gDriverRef) return 0;
    return atomic_fetch_add(&g_plugin_refcount, 1) + 1;
}

static ULONG QS_Release(void *inDriver) {
    if (inDriver != gDriverRef) return 0;
    UInt32 cur = atomic_load(&g_plugin_refcount);
    while (cur > 0 && !atomic_compare_exchange_weak(&g_plugin_refcount, &cur, cur - 1)) {}
    return cur > 0 ? cur - 1 : 0;
}

// ---------------------------------------------------------------------------------------------
// Basic operations
// ---------------------------------------------------------------------------------------------
static OSStatus QS_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    g_host = inHost;
    g_log = os_log_create("com.quadsilicon.driver", "plugin");

    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    g_ticks_per_ns  = (double)tb.denom / (double)tb.numer;
    g_ticks_per_sec = g_ticks_per_ns * 1e9;

    g_queue = dispatch_queue_create("com.quadsilicon.driver", DISPATCH_QUEUE_SERIAL);
    qs_volume_load();
    g_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_queue);
    // First poll shortly after load: attaches asynchronously, never blocks Initialize.
    dispatch_source_set_timer(g_timer, dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC),
                              QS_POLL_INTERVAL_NS, 100 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler_f(g_timer, qs_poll);
    dispatch_resume(g_timer);

    os_log(g_log, "QuadSilicon plug-in initialized");
    return 0;
}

static OSStatus QS_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                                const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID) {
    QS_UNUSED(inDescription); QS_UNUSED(inClientInfo); QS_UNUSED(outDeviceObjectID);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus QS_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    QS_UNUSED(inDeviceObjectID);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus QS_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                   const AudioServerPlugInClientInfo *inClientInfo) {
    QS_UNUSED(inClientInfo);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    // Kick an attach attempt now (bypassing the poll back-off), without blocking the caller.
    if (!atomic_load(&g_attached)) {
        dispatch_async(g_queue, ^{
            pthread_mutex_lock(&g_lock);
            if (!atomic_load(&g_attached) || atomic_load(&g_conn_broken)) qs_attach_attempt_locked();
            pthread_mutex_unlock(&g_lock);
        });
    }
    return 0;
}

static OSStatus QS_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                      const AudioServerPlugInClientInfo *inClientInfo) {
    QS_UNUSED(inClientInfo);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return 0;
}

// The only configuration change is the nominal rate; inChangeAction carries the rate in Hz.
static OSStatus QS_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                    UInt64 inChangeAction, void *inChangeInfo) {
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (inChangeAction > UINT32_MAX || !qs_rate_supported((UInt32)inChangeAction)) {
        atomic_store(&g_pending_rate, 0);
        return kAudioHardwareBadDeviceError;
    }
    UInt32 rate = (UInt32)inChangeAction;

    if (inChangeInfo != QS_CHANGE_EXTERNAL) {
        pthread_mutex_lock(&g_lock);
        bool attached = qs_attach_locked();
        bool ok = true;
        if (attached) {
            ok = qs_simple_op_locked(QS_OP_SET_RATE, rate, QS_SET_RATE_TIMEOUT_S);
        } else {
            // Daemon unreachable: accept locally. Once attached, the poll adopts the daemon's
            // rate (the daemon is the source of truth).
            os_log(g_log, "rate %u set while daemon unreachable; local only", rate);
        }
        pthread_mutex_unlock(&g_lock);
        if (!ok) {
            atomic_store(&g_pending_rate, 0);
            return kAudioHardwareUnspecifiedError;
        }
        atomic_store(&g_rate_quiet_until, mach_absolute_time() + qs_ns_to_ticks(QS_RATE_QUIET_NS));
    }

    os_log(g_log, "nominal rate now %u Hz%{public}s", rate, inChangeInfo == QS_CHANGE_EXTERNAL ? " (external)" : "");
    atomic_store(&g_rate_hz, rate);
    atomic_store(&g_pending_rate, 0);
    return 0;
}

static OSStatus QS_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                                  UInt64 inChangeAction, void *inChangeInfo) {
    QS_UNUSED(inChangeAction); QS_UNUSED(inChangeInfo);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    atomic_store(&g_pending_rate, 0);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Properties: plug-in
// ---------------------------------------------------------------------------------------------
static Boolean PlugIn_HasProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyBoxList:
    case kAudioPlugInPropertyDeviceList:
    case kAudioPlugInPropertyTranslateUIDToDevice:
    case kAudioPlugInPropertyClockDeviceList:
    case kAudioPlugInPropertyResourceBundle:
        return true;
    }
    return false;
}

static OSStatus PlugIn_GetPropertyDataSize(const AudioObjectPropertyAddress *a, UInt32 *outDataSize) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:              *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:              *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyManufacturer:
    case kAudioPlugInPropertyResourceBundle:     *outDataSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:         *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioPlugInPropertyBoxList:
    case kAudioPlugInPropertyClockDeviceList:    *outDataSize = 0; return 0;
    case kAudioPlugInPropertyTranslateUIDToDevice: *outDataSize = sizeof(AudioObjectID); return 0;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus PlugIn_GetPropertyData(const AudioObjectPropertyAddress *a, UInt32 inQualifierDataSize,
                                       const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *(AudioClassID *)outData = kAudioObjectClassID;
        *outDataSize = sizeof(AudioClassID);
        return 0;
    case kAudioObjectPropertyClass:
        if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
        *(AudioClassID *)outData = kAudioPlugInClassID;
        *outDataSize = sizeof(AudioClassID);
        return 0;
    case kAudioObjectPropertyOwner:
        if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        *(AudioObjectID *)outData = kAudioObjectUnknown;
        *outDataSize = sizeof(AudioObjectID);
        return 0;
    case kAudioObjectPropertyManufacturer:
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *(CFStringRef *)outData = CFSTR(QS_MANUFACTURER);
        *outDataSize = sizeof(CFStringRef);
        return 0;
    case kAudioPlugInPropertyResourceBundle:
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        *(CFStringRef *)outData = CFSTR("");
        *outDataSize = sizeof(CFStringRef);
        return 0;
    case kAudioObjectPropertyOwnedObjects:
    case kAudioPlugInPropertyDeviceList:
        // Arrays: return as many items as fit.
        if (inDataSize >= sizeof(AudioObjectID)) {
            *(AudioObjectID *)outData = kObjectID_Device;
            *outDataSize = sizeof(AudioObjectID);
        } else {
            *outDataSize = 0;
        }
        return 0;
    case kAudioPlugInPropertyBoxList:
    case kAudioPlugInPropertyClockDeviceList:
        *outDataSize = 0;
        return 0;
    case kAudioPlugInPropertyTranslateUIDToDevice: {
        if (inQualifierDataSize != sizeof(CFStringRef) || !inQualifierData) return kAudioHardwareBadPropertySizeError;
        if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
        CFStringRef uid = *(const CFStringRef *)inQualifierData;
        AudioObjectID result = kAudioObjectUnknown;
        if (uid && CFGetTypeID(uid) == CFStringGetTypeID() &&
            CFStringCompare(uid, CFSTR(QS_DEVICE_UID), 0) == kCFCompareEqualTo)
            result = kObjectID_Device;
        *(AudioObjectID *)outData = result;
        *outDataSize = sizeof(AudioObjectID);
        return 0;
    }
    }
    return kAudioHardwareUnknownPropertyError;
}

// ---------------------------------------------------------------------------------------------
// Properties: device
// ---------------------------------------------------------------------------------------------
static UInt32 Device_ChannelsForScope(AudioObjectPropertyScope scope) {
    if (scope == kAudioObjectPropertyScopeInput) return QS_MAX_IN_CH;
    if (scope == kAudioObjectPropertyScopeOutput) return QS_MAX_OUT_CH;
    return 0;
}

static UInt32 Device_StreamCount(AudioObjectPropertyScope scope) {
    if (scope == kAudioObjectPropertyScopeGlobal) return 2;
    if (scope == kAudioObjectPropertyScopeInput || scope == kAudioObjectPropertyScopeOutput) return 1;
    return 0;
}

// Streams and controls the device owns in a scope (global: all of them).
static UInt32 Device_OwnedObjects(AudioObjectPropertyScope scope, AudioObjectID ids[4]) {
    UInt32 n = 0;
    bool g = scope == kAudioObjectPropertyScopeGlobal;
    if (g || scope == kAudioObjectPropertyScopeInput) ids[n++] = kObjectID_Stream_Input;
    if (g || scope == kAudioObjectPropertyScopeOutput) {
        ids[n++] = kObjectID_Stream_Output;
        ids[n++] = kObjectID_Volume_Output;
        ids[n++] = kObjectID_Mute_Output;
    }
    return n;
}

static UInt32 Device_LayoutChannels(AudioObjectPropertyScope scope) {
    return scope == kAudioObjectPropertyScopeInput ? QS_MAX_IN_CH : QS_MAX_OUT_CH;
}

static UInt32 Device_LayoutSize(UInt32 ch) {
    return (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + ch * sizeof(AudioChannelDescription));
}

static Boolean Device_HasProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyRelatedDevices:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertyStreams:
    case kAudioObjectPropertyControlList:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyNominalSampleRate:
    case kAudioDevicePropertyAvailableNominalSampleRates:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyZeroTimeStampPeriod:
    case kAudioDevicePropertyPreferredChannelsForStereo:
    case kAudioDevicePropertyPreferredChannelLayout:
        return true;
    case kAudioObjectPropertyElementName: {
        UInt32 n = Device_ChannelsForScope(a->mScope);
        return a->mElement >= 1 && a->mElement <= n;
    }
    }
    return false;
}

static OSStatus Device_GetPropertyDataSize(const AudioObjectPropertyAddress *a, UInt32 *outDataSize) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:                     *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:                     *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:                  *outDataSize = sizeof(CFStringRef); return 0;
    case kAudioObjectPropertyOwnedObjects: {
        AudioObjectID ids[4];
        *outDataSize = Device_OwnedObjects(a->mScope, ids) * (UInt32)sizeof(AudioObjectID);
        return 0;
    }
    case kAudioDevicePropertyStreams:                   *outDataSize = Device_StreamCount(a->mScope) * (UInt32)sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyRelatedDevices:            *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyTransportType:
    case kAudioDevicePropertyClockDomain:
    case kAudioDevicePropertyDeviceIsAlive:
    case kAudioDevicePropertyDeviceIsRunning:
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
    case kAudioDevicePropertyLatency:
    case kAudioDevicePropertySafetyOffset:
    case kAudioDevicePropertyIsHidden:
    case kAudioDevicePropertyZeroTimeStampPeriod:       *outDataSize = sizeof(UInt32); return 0;
    case kAudioObjectPropertyControlList:               *outDataSize = 2 * sizeof(AudioObjectID); return 0;
    case kAudioDevicePropertyNominalSampleRate:         *outDataSize = sizeof(Float64); return 0;
    case kAudioDevicePropertyAvailableNominalSampleRates: *outDataSize = QS_NUM_RATES * (UInt32)sizeof(AudioValueRange); return 0;
    case kAudioDevicePropertyPreferredChannelsForStereo: *outDataSize = 2 * sizeof(UInt32); return 0;
    case kAudioDevicePropertyPreferredChannelLayout:    *outDataSize = Device_LayoutSize(Device_LayoutChannels(a->mScope)); return 0;
    case kAudioObjectPropertyElementName:
        if (a->mElement < 1 || a->mElement > Device_ChannelsForScope(a->mScope)) return kAudioHardwareUnknownPropertyError;
        *outDataSize = sizeof(CFStringRef);
        return 0;
    }
    return kAudioHardwareUnknownPropertyError;
}

#define PUT_SCALAR(T, v) do { \
        if (inDataSize < sizeof(T)) return kAudioHardwareBadPropertySizeError; \
        *(T *)outData = (v); *outDataSize = sizeof(T); return 0; } while (0)

static OSStatus Device_GetPropertyData(const AudioObjectPropertyAddress *a, UInt32 inDataSize,
                                       UInt32 *outDataSize, void *outData) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:     PUT_SCALAR(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass:         PUT_SCALAR(AudioClassID, kAudioDeviceClassID);
    case kAudioObjectPropertyOwner:         PUT_SCALAR(AudioObjectID, kObjectID_PlugIn);
    case kAudioObjectPropertyName:          PUT_SCALAR(CFStringRef, CFSTR(QS_DEVICE_NAME));
    case kAudioObjectPropertyManufacturer:  PUT_SCALAR(CFStringRef, CFSTR(QS_MANUFACTURER));
    case kAudioDevicePropertyDeviceUID:     PUT_SCALAR(CFStringRef, CFSTR(QS_DEVICE_UID));
    case kAudioDevicePropertyModelUID:      PUT_SCALAR(CFStringRef, CFSTR(QS_MODEL_UID));
    case kAudioDevicePropertyTransportType: PUT_SCALAR(UInt32, kAudioDeviceTransportTypeUSB);
    case kAudioDevicePropertyClockDomain:   PUT_SCALAR(UInt32, 0);
    case kAudioDevicePropertyDeviceIsAlive: PUT_SCALAR(UInt32, qs_alive() ? 1 : 0);
    case kAudioDevicePropertyDeviceIsRunning: PUT_SCALAR(UInt32, atomic_load(&g_io_count) > 0 ? 1 : 0);
    case kAudioDevicePropertyDeviceCanBeDefaultDevice:       PUT_SCALAR(UInt32, 1);
    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: PUT_SCALAR(UInt32, 1);
    case kAudioDevicePropertyIsHidden:      PUT_SCALAR(UInt32, 0);
    case kAudioDevicePropertyZeroTimeStampPeriod: PUT_SCALAR(UInt32, QS_ZTS_PERIOD);
    case kAudioDevicePropertyNominalSampleRate: PUT_SCALAR(Float64, (Float64)atomic_load(&g_rate_hz));
    case kAudioDevicePropertyLatency: {
        UInt32 v = a->mScope == kAudioObjectPropertyScopeInput ? QS_INPUT_LATENCY :
                   a->mScope == kAudioObjectPropertyScopeOutput ? QS_OUTPUT_LATENCY : 0;
        PUT_SCALAR(UInt32, v);
    }
    case kAudioDevicePropertySafetyOffset: {
        UInt32 v = a->mScope == kAudioObjectPropertyScopeInput ? QS_INPUT_SAFETY_OFFSET :
                   a->mScope == kAudioObjectPropertyScopeOutput ? QS_OUTPUT_SAFETY_OFFSET : 0;
        PUT_SCALAR(UInt32, v);
    }
    case kAudioObjectPropertyOwnedObjects:
    case kAudioDevicePropertyStreams: {
        AudioObjectID ids[4];
        UInt32 n = 0;
        if (a->mSelector == kAudioObjectPropertyOwnedObjects) {
            n = Device_OwnedObjects(a->mScope, ids);
        } else {
            if (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeInput)
                ids[n++] = kObjectID_Stream_Input;
            if (a->mScope == kAudioObjectPropertyScopeGlobal || a->mScope == kAudioObjectPropertyScopeOutput)
                ids[n++] = kObjectID_Stream_Output;
        }
        UInt32 fit = inDataSize / (UInt32)sizeof(AudioObjectID);
        if (n > fit) n = fit;
        memcpy(outData, ids, n * sizeof(AudioObjectID));
        *outDataSize = n * (UInt32)sizeof(AudioObjectID);
        return 0;
    }
    case kAudioDevicePropertyRelatedDevices:
        if (inDataSize >= sizeof(AudioObjectID)) {
            *(AudioObjectID *)outData = kObjectID_Device;
            *outDataSize = sizeof(AudioObjectID);
        } else {
            *outDataSize = 0;
        }
        return 0;
    case kAudioObjectPropertyControlList: {
        AudioObjectID ids[2] = { kObjectID_Volume_Output, kObjectID_Mute_Output };
        UInt32 fit = inDataSize / (UInt32)sizeof(AudioObjectID);
        UInt32 n = fit < 2 ? fit : 2;
        memcpy(outData, ids, n * sizeof(AudioObjectID));
        *outDataSize = n * (UInt32)sizeof(AudioObjectID);
        return 0;
    }
    case kAudioDevicePropertyAvailableNominalSampleRates: {
        UInt32 fit = inDataSize / (UInt32)sizeof(AudioValueRange);
        UInt32 n = fit < QS_NUM_RATES ? fit : QS_NUM_RATES;
        AudioValueRange *r = (AudioValueRange *)outData;
        for (UInt32 i = 0; i < n; i++) {
            r[i].mMinimum = kSupportedRates[i];
            r[i].mMaximum = kSupportedRates[i];
        }
        *outDataSize = n * (UInt32)sizeof(AudioValueRange);
        return 0;
    }
    case kAudioDevicePropertyPreferredChannelsForStereo: {
        if (inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        UInt32 *c = (UInt32 *)outData;
        c[0] = 1;
        c[1] = 2;
        *outDataSize = 2 * sizeof(UInt32);
        return 0;
    }
    case kAudioDevicePropertyPreferredChannelLayout: {
        UInt32 ch = Device_LayoutChannels(a->mScope);
        UInt32 sz = Device_LayoutSize(ch);
        if (inDataSize < sz) return kAudioHardwareBadPropertySizeError;
        AudioChannelLayout *l = (AudioChannelLayout *)outData;
        l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
        l->mChannelBitmap = 0;
        l->mNumberChannelDescriptions = ch;
        for (UInt32 i = 0; i < ch; i++) {
            AudioChannelDescription *d = &l->mChannelDescriptions[i];
            d->mChannelLabel = i == 0 ? kAudioChannelLabel_Left :
                               i == 1 ? kAudioChannelLabel_Right : (kAudioChannelLabel_Discrete_0 + i);
            d->mChannelFlags = 0;
            d->mCoordinates[0] = d->mCoordinates[1] = d->mCoordinates[2] = 0;
        }
        *outDataSize = sz;
        return 0;
    }
    case kAudioObjectPropertyElementName: {
        UInt32 n = Device_ChannelsForScope(a->mScope);
        if (a->mElement < 1 || a->mElement > n) return kAudioHardwareUnknownPropertyError;
        if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
        // Caller releases the returned string.
        *(CFStringRef *)outData = CFStringCreateWithFormat(NULL, NULL,
            a->mScope == kAudioObjectPropertyScopeInput ? CFSTR("In %u") : CFSTR("Out %u"), (unsigned)a->mElement);
        *outDataSize = sizeof(CFStringRef);
        return 0;
    }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus Device_SetPropertyData(const AudioObjectPropertyAddress *a, UInt32 inDataSize, const void *inData) {
    switch (a->mSelector) {
    case kAudioDevicePropertyNominalSampleRate: {
        if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        Float64 r = *(const Float64 *)inData;
        if (!qs_rate_supported_f(r)) return kAudioHardwareIllegalOperationError;
        UInt32 ri = (UInt32)llround(r);
        if (ri != atomic_load(&g_rate_hz)) qs_request_rate_change(ri, NULL);
        return 0;
    }
    }
    return kAudioHardwareUnknownPropertyError;
}

// ---------------------------------------------------------------------------------------------
// Properties: streams
// ---------------------------------------------------------------------------------------------
static bool Stream_IsInput(AudioObjectID id) { return id == kObjectID_Stream_Input; }
static UInt32 Stream_Channels(AudioObjectID id) { return Stream_IsInput(id) ? QS_MAX_IN_CH : QS_MAX_OUT_CH; }

static Boolean Stream_HasProperty(const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioObjectPropertyName:
    case kAudioStreamPropertyIsActive:
    case kAudioStreamPropertyDirection:
    case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:
    case kAudioStreamPropertyLatency:
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        return true;
    }
    return false;
}

static OSStatus Stream_GetPropertyDataSize(const AudioObjectPropertyAddress *a, UInt32 *outDataSize) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:             *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:             *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyOwnedObjects:      *outDataSize = 0; return 0;
    case kAudioObjectPropertyName:              *outDataSize = sizeof(CFStringRef); return 0;
    case kAudioStreamPropertyIsActive:
    case kAudioStreamPropertyDirection:
    case kAudioStreamPropertyTerminalType:
    case kAudioStreamPropertyStartingChannel:
    case kAudioStreamPropertyLatency:           *outDataSize = sizeof(UInt32); return 0;
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:    *outDataSize = sizeof(AudioStreamBasicDescription); return 0;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        *outDataSize = QS_NUM_RATES * (UInt32)sizeof(AudioStreamRangedDescription);
        return 0;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus Stream_GetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 inDataSize,
                                       UInt32 *outDataSize, void *outData) {
    bool in = Stream_IsInput(id);
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:     PUT_SCALAR(AudioClassID, kAudioObjectClassID);
    case kAudioObjectPropertyClass:         PUT_SCALAR(AudioClassID, kAudioStreamClassID);
    case kAudioObjectPropertyOwner:         PUT_SCALAR(AudioObjectID, kObjectID_Device);
    case kAudioObjectPropertyName:          PUT_SCALAR(CFStringRef, in ? CFSTR("Input") : CFSTR("Output"));
    case kAudioStreamPropertyIsActive:
        PUT_SCALAR(UInt32, atomic_load(in ? &g_stream_in_active : &g_stream_out_active) ? 1 : 0);
    case kAudioStreamPropertyDirection:     PUT_SCALAR(UInt32, in ? 1 : 0);
    case kAudioStreamPropertyTerminalType:
        PUT_SCALAR(UInt32, in ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeLine);
    case kAudioStreamPropertyStartingChannel: PUT_SCALAR(UInt32, 1);
    case kAudioStreamPropertyLatency:       PUT_SCALAR(UInt32, 0);
    case kAudioObjectPropertyOwnedObjects:
        *outDataSize = 0;
        return 0;
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
        if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        qs_fill_asbd((AudioStreamBasicDescription *)outData, Stream_Channels(id), (Float64)atomic_load(&g_rate_hz));
        *outDataSize = sizeof(AudioStreamBasicDescription);
        return 0;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats: {
        UInt32 fit = inDataSize / (UInt32)sizeof(AudioStreamRangedDescription);
        UInt32 n = fit < QS_NUM_RATES ? fit : QS_NUM_RATES;
        AudioStreamRangedDescription *d = (AudioStreamRangedDescription *)outData;
        for (UInt32 i = 0; i < n; i++) {
            qs_fill_asbd(&d[i].mFormat, Stream_Channels(id), kSupportedRates[i]);
            d[i].mSampleRateRange.mMinimum = kSupportedRates[i];
            d[i].mSampleRateRange.mMaximum = kSupportedRates[i];
        }
        *outDataSize = n * (UInt32)sizeof(AudioStreamRangedDescription);
        return 0;
    }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus Stream_SetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 inDataSize,
                                       const void *inData) {
    switch (a->mSelector) {
    case kAudioStreamPropertyIsActive: {
        if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        atomic_store(Stream_IsInput(id) ? &g_stream_in_active : &g_stream_out_active, *(const UInt32 *)inData != 0);
        return 0;
    }
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat: {
        if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)inData;
        UInt32 ch = Stream_Channels(id);
        if (f->mFormatID != kAudioFormatLinearPCM || f->mFormatFlags != kAudioFormatFlagsNativeFloatPacked ||
            f->mBitsPerChannel != 32 || f->mChannelsPerFrame != ch || f->mFramesPerPacket != 1 ||
            f->mBytesPerFrame != ch * sizeof(Float32) || f->mBytesPerPacket != ch * sizeof(Float32))
            return kAudioDeviceUnsupportedFormatError;
        if (!qs_rate_supported_f(f->mSampleRate)) return kAudioDeviceUnsupportedFormatError;
        UInt32 ri = (UInt32)llround(f->mSampleRate);
        if (ri != atomic_load(&g_rate_hz)) qs_request_rate_change(ri, NULL);
        return 0;
    }
    }
    return kAudioHardwareUnknownPropertyError;
}

// ---------------------------------------------------------------------------------------------
// Properties: controls (output volume, output mute)
// ---------------------------------------------------------------------------------------------

static Boolean Control_HasProperty(AudioObjectID id, const AudioObjectPropertyAddress *a) {
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:
    case kAudioObjectPropertyOwner:
    case kAudioObjectPropertyOwnedObjects:
    case kAudioControlPropertyScope:
    case kAudioControlPropertyElement:
        return true;
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue:
    case kAudioLevelControlPropertyDecibelRange:
    case kAudioLevelControlPropertyConvertScalarToDecibels:
    case kAudioLevelControlPropertyConvertDecibelsToScalar:
        return id == kObjectID_Volume_Output;
    case kAudioBooleanControlPropertyValue:
        return id == kObjectID_Mute_Output;
    }
    return false;
}

static Boolean Control_IsSettable(const AudioObjectPropertyAddress *a) {
    return a->mSelector == kAudioLevelControlPropertyScalarValue ||
           a->mSelector == kAudioLevelControlPropertyDecibelValue ||
           a->mSelector == kAudioBooleanControlPropertyValue;
}

static OSStatus Control_GetPropertyDataSize(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 *outDataSize) {
    if (!Control_HasProperty(id, a)) return kAudioHardwareUnknownPropertyError;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
    case kAudioObjectPropertyClass:                          *outDataSize = sizeof(AudioClassID); return 0;
    case kAudioObjectPropertyOwner:                          *outDataSize = sizeof(AudioObjectID); return 0;
    case kAudioObjectPropertyOwnedObjects:                   *outDataSize = 0; return 0;
    case kAudioControlPropertyScope:                         *outDataSize = sizeof(AudioObjectPropertyScope); return 0;
    case kAudioControlPropertyElement:                       *outDataSize = sizeof(AudioObjectPropertyElement); return 0;
    case kAudioLevelControlPropertyScalarValue:
    case kAudioLevelControlPropertyDecibelValue:
    case kAudioLevelControlPropertyConvertScalarToDecibels:
    case kAudioLevelControlPropertyConvertDecibelsToScalar:  *outDataSize = sizeof(Float32); return 0;
    case kAudioLevelControlPropertyDecibelRange:             *outDataSize = sizeof(AudioValueRange); return 0;
    case kAudioBooleanControlPropertyValue:                  *outDataSize = sizeof(UInt32); return 0;
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus Control_GetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 inDataSize,
                                        UInt32 *outDataSize, void *outData) {
    if (!Control_HasProperty(id, a)) return kAudioHardwareUnknownPropertyError;
    bool vol = id == kObjectID_Volume_Output;
    switch (a->mSelector) {
    case kAudioObjectPropertyBaseClass:
        PUT_SCALAR(AudioClassID, vol ? kAudioLevelControlClassID : kAudioBooleanControlClassID);
    case kAudioObjectPropertyClass:
        PUT_SCALAR(AudioClassID, vol ? kAudioVolumeControlClassID : kAudioMuteControlClassID);
    case kAudioObjectPropertyOwner:         PUT_SCALAR(AudioObjectID, kObjectID_Device);
    case kAudioObjectPropertyOwnedObjects:
        *outDataSize = 0;
        return 0;
    case kAudioControlPropertyScope:        PUT_SCALAR(AudioObjectPropertyScope, kAudioObjectPropertyScopeOutput);
    case kAudioControlPropertyElement:      PUT_SCALAR(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
    case kAudioLevelControlPropertyScalarValue:
        PUT_SCALAR(Float32, atomic_load(&g_volume));
    case kAudioLevelControlPropertyDecibelValue:
        PUT_SCALAR(Float32, qs_vol_scalar_to_db(atomic_load(&g_volume)));
    case kAudioLevelControlPropertyDecibelRange: {
        AudioValueRange r = { QS_VOL_MIN_DB, QS_VOL_MAX_DB };
        PUT_SCALAR(AudioValueRange, r);
    }
    // The value to convert comes in through outData.
    case kAudioLevelControlPropertyConvertScalarToDecibels:
        if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        PUT_SCALAR(Float32, qs_vol_scalar_to_db(*(Float32 *)outData));
    case kAudioLevelControlPropertyConvertDecibelsToScalar:
        if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        PUT_SCALAR(Float32, qs_vol_db_to_scalar(*(Float32 *)outData));
    case kAudioBooleanControlPropertyValue:
        PUT_SCALAR(UInt32, atomic_load(&g_mute) ? 1 : 0);
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus Control_SetPropertyData(AudioObjectID id, const AudioObjectPropertyAddress *a, UInt32 inDataSize,
                                        const void *inData) {
    if (!Control_HasProperty(id, a)) return kAudioHardwareUnknownPropertyError;
    switch (a->mSelector) {
    case kAudioLevelControlPropertyScalarValue:
        if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        qs_volume_set(*(const Float32 *)inData);
        return 0;
    case kAudioLevelControlPropertyDecibelValue:
        if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        qs_volume_set(qs_vol_db_to_scalar(*(const Float32 *)inData));
        return 0;
    case kAudioBooleanControlPropertyValue:
        if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        qs_mute_set(*(const UInt32 *)inData != 0);
        return 0;
    }
    return kAudioHardwareUnsupportedOperationError;
}

// ---------------------------------------------------------------------------------------------
// Property dispatch
// ---------------------------------------------------------------------------------------------
static bool qs_is_stream(AudioObjectID id) { return id == kObjectID_Stream_Input || id == kObjectID_Stream_Output; }

static Boolean QS_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                              const AudioObjectPropertyAddress *inAddress) {
    QS_UNUSED(inClientProcessID);
    if (inDriver != gDriverRef || !inAddress) return false;
    switch (inObjectID) {
    case kObjectID_PlugIn:        return PlugIn_HasProperty(inAddress);
    case kObjectID_Device:        return Device_HasProperty(inAddress);
    case kObjectID_Stream_Input:
    case kObjectID_Stream_Output: return Stream_HasProperty(inAddress);
    case kObjectID_Volume_Output:
    case kObjectID_Mute_Output:   return Control_HasProperty(inObjectID, inAddress);
    }
    return false;
}

static OSStatus QS_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                      const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable) {
    QS_UNUSED(inClientProcessID);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (!inAddress || !outIsSettable) return kAudioHardwareIllegalOperationError;
    switch (inObjectID) {
    case kObjectID_PlugIn:
        if (!PlugIn_HasProperty(inAddress)) return kAudioHardwareUnknownPropertyError;
        *outIsSettable = false;
        return 0;
    case kObjectID_Device:
        if (!Device_HasProperty(inAddress)) return kAudioHardwareUnknownPropertyError;
        *outIsSettable = inAddress->mSelector == kAudioDevicePropertyNominalSampleRate;
        return 0;
    case kObjectID_Stream_Input:
    case kObjectID_Stream_Output:
        if (!Stream_HasProperty(inAddress)) return kAudioHardwareUnknownPropertyError;
        *outIsSettable = inAddress->mSelector == kAudioStreamPropertyIsActive ||
                         inAddress->mSelector == kAudioStreamPropertyVirtualFormat ||
                         inAddress->mSelector == kAudioStreamPropertyPhysicalFormat;
        return 0;
    case kObjectID_Volume_Output:
    case kObjectID_Mute_Output:
        if (!Control_HasProperty(inObjectID, inAddress)) return kAudioHardwareUnknownPropertyError;
        *outIsSettable = Control_IsSettable(inAddress);
        return 0;
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus QS_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                       const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
                                       const void *inQualifierData, UInt32 *outDataSize) {
    QS_UNUSED(inClientProcessID); QS_UNUSED(inQualifierDataSize); QS_UNUSED(inQualifierData);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (!inAddress || !outDataSize) return kAudioHardwareIllegalOperationError;
    switch (inObjectID) {
    case kObjectID_PlugIn: return PlugIn_GetPropertyDataSize(inAddress, outDataSize);
    case kObjectID_Device: return Device_GetPropertyDataSize(inAddress, outDataSize);
    case kObjectID_Stream_Input:
    case kObjectID_Stream_Output: return Stream_GetPropertyDataSize(inAddress, outDataSize);
    case kObjectID_Volume_Output:
    case kObjectID_Mute_Output:   return Control_GetPropertyDataSize(inObjectID, inAddress, outDataSize);
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus QS_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                   const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
                                   const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    QS_UNUSED(inClientProcessID);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (!inAddress || !outDataSize || (!outData && inDataSize > 0)) return kAudioHardwareIllegalOperationError;
    switch (inObjectID) {
    case kObjectID_PlugIn:
        return PlugIn_GetPropertyData(inAddress, inQualifierDataSize, inQualifierData, inDataSize, outDataSize, outData);
    case kObjectID_Device:
        return Device_GetPropertyData(inAddress, inDataSize, outDataSize, outData);
    case kObjectID_Stream_Input:
    case kObjectID_Stream_Output:
        return Stream_GetPropertyData(inObjectID, inAddress, inDataSize, outDataSize, outData);
    case kObjectID_Volume_Output:
    case kObjectID_Mute_Output:
        return Control_GetPropertyData(inObjectID, inAddress, inDataSize, outDataSize, outData);
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus QS_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                   const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize,
                                   const void *inQualifierData, UInt32 inDataSize, const void *inData) {
    QS_UNUSED(inClientProcessID); QS_UNUSED(inQualifierDataSize); QS_UNUSED(inQualifierData);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (!inAddress || (!inData && inDataSize > 0)) return kAudioHardwareIllegalOperationError;
    switch (inObjectID) {
    case kObjectID_PlugIn:
        return PlugIn_HasProperty(inAddress) ? kAudioHardwareUnsupportedOperationError : kAudioHardwareUnknownPropertyError;
    case kObjectID_Device:
        if (!Device_HasProperty(inAddress)) return kAudioHardwareUnknownPropertyError;
        if (inAddress->mSelector != kAudioDevicePropertyNominalSampleRate) return kAudioHardwareUnsupportedOperationError;
        return Device_SetPropertyData(inAddress, inDataSize, inData);
    case kObjectID_Stream_Input:
    case kObjectID_Stream_Output:
        if (!Stream_HasProperty(inAddress)) return kAudioHardwareUnknownPropertyError;
        {
            OSStatus e = Stream_SetPropertyData(inObjectID, inAddress, inDataSize, inData);
            return e == kAudioHardwareUnknownPropertyError ? kAudioHardwareUnsupportedOperationError : e;
        }
    case kObjectID_Volume_Output:
    case kObjectID_Mute_Output:
        return Control_SetPropertyData(inObjectID, inAddress, inDataSize, inData);
    }
    return kAudioHardwareBadObjectError;
}

// ---------------------------------------------------------------------------------------------
// IO
// ---------------------------------------------------------------------------------------------
static OSStatus QS_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    QS_UNUSED(inClientID);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;

    OSStatus err = 0;
    pthread_mutex_lock(&g_lock);
    if (atomic_load(&g_io_count) == 0) {
        if (!qs_attach_locked()) {
            os_log_error(g_log, "StartIO: daemon not reachable");
            err = kAudioHardwareNotRunningError;
        } else if (!qs_simple_op_locked(QS_OP_START, 0, QS_START_TIMEOUT_S)) {
            os_log_error(g_log, "StartIO: daemon failed to start streaming");
            err = kAudioHardwareNotRunningError;
        } else {
            atomic_store(&g_synth_anchor, mach_absolute_time());
            atomic_fetch_add(&g_synth_gen, 1);
            os_log(g_log, "IO started");
        }
    }
    if (!err) atomic_fetch_add(&g_io_count, 1);
    pthread_mutex_unlock(&g_lock);
    return err;
}

static OSStatus QS_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    QS_UNUSED(inClientID);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;

    OSStatus err = 0;
    pthread_mutex_lock(&g_lock);
    UInt32 n = atomic_load(&g_io_count);
    if (n == 0) {
        err = kAudioHardwareIllegalOperationError;
    } else {
        atomic_store(&g_io_count, n - 1);
        if (n == 1) {
            if (g_conn && atomic_load(&g_attached)) qs_simple_op_locked(QS_OP_STOP, 0, QS_XPC_TIMEOUT_S);
            os_log(g_log, "IO stopped");
        }
    }
    pthread_mutex_unlock(&g_lock);
    return err;
}

// Real-time: no locks, no allocation, no XPC, no logging.
static OSStatus QS_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                    Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    QS_UNUSED(inClientID);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;

    const double P = (double)QS_ZTS_PERIOD;
    struct qs_shm *s = atomic_load_explicit(&g_shm, memory_order_acquire);
    if (s && atomic_load_explicit(&s->running, memory_order_acquire)) {
        uint32_t gen = atomic_load_explicit(&s->generation, memory_order_acquire);
        double st, hpf;
        uint64_t ht;
        if (qs_clock_read(&s->clock, &st, &ht, &hpf) && hpf > 0.0 && st >= 0.0) {
            // Latest period boundary at or before the anchor.
            double k = floor(st / P);
            double back = (st - k * P) * hpf; // host ticks from boundary to anchor
            uint64_t backt = (uint64_t)llround(back);
            *outSampleTime = k * P;
            *outHostTime = ht > backt ? ht - backt : 0;
            *outSeed = (UInt64)gen + 1;
            return 0;
        }
    }

    // Synthetic clock from StartIO time and the nominal rate (no valid anchor yet).
    double ticks_per_period = g_ticks_per_sec / (double)atomic_load_explicit(&g_rate_hz, memory_order_relaxed) * P;
    uint64_t anchor = atomic_load_explicit(&g_synth_anchor, memory_order_relaxed);
    uint64_t now = mach_absolute_time();
    double n = now > anchor ? floor((double)(now - anchor) / ticks_per_period) : 0.0;
    *outSampleTime = n * P;
    *outHostTime = anchor + (uint64_t)(n * ticks_per_period);
    *outSeed = (1ull << 40) | (UInt64)atomic_load_explicit(&g_synth_gen, memory_order_relaxed);
    return 0;
}

static OSStatus QS_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                     UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace) {
    QS_UNUSED(inClientID);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    bool will = inOperationID == kAudioServerPlugInIOOperationReadInput ||
                inOperationID == kAudioServerPlugInIOOperationWriteMix;
    if (outWillDo) *outWillDo = will;
    if (outWillDoInPlace) *outWillDoInPlace = true;
    return 0;
}

static OSStatus QS_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                    UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    QS_UNUSED(inClientID); QS_UNUSED(inOperationID); QS_UNUSED(inIOBufferFrameSize); QS_UNUSED(inIOCycleInfo);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return 0;
}

static OSStatus QS_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID,
                                  UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    QS_UNUSED(inClientID); QS_UNUSED(inOperationID); QS_UNUSED(inIOBufferFrameSize); QS_UNUSED(inIOCycleInfo);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    return 0;
}

#define QS_RING_MASK ((uint64_t)QS_RING_FRAMES - 1)

// Copies device frames [a, b) from the input ring into dst (interleaved, QS_MAX_IN_CH).
static void qs_ring_read_in(const struct qs_shm *s, uint64_t a, uint64_t b, float *dst) {
    while (a < b) {
        uint64_t idx = a & QS_RING_MASK;
        uint64_t chunk = b - a;
        if (chunk > QS_RING_FRAMES - idx) chunk = QS_RING_FRAMES - idx;
        memcpy(dst, &s->in_ring[idx * QS_MAX_IN_CH], (size_t)chunk * QS_MAX_IN_CH * sizeof(float));
        dst += chunk * QS_MAX_IN_CH;
        a += chunk;
    }
}

// Copies src (interleaved, QS_MAX_OUT_CH) into the output ring at device frames [a, b), with
// the volume ramp g0 -> g1 over the n-frame IO buffer; src[0] is frame k0 of that buffer.
static void qs_ring_write_out(struct qs_shm *s, uint64_t a, uint64_t b, const float *src,
                              uint64_t k0, UInt32 n, float g0, float g1) {
    while (a < b) {
        uint64_t idx = a & QS_RING_MASK;
        uint64_t chunk = b - a;
        if (chunk > QS_RING_FRAMES - idx) chunk = QS_RING_FRAMES - idx;
        qs_vol_copy(&s->out_ring[idx * QS_MAX_OUT_CH], src, chunk, QS_MAX_OUT_CH, k0, n, g0, g1);
        src += chunk * QS_MAX_OUT_CH;
        k0 += chunk;
        a += chunk;
    }
}

static void qs_do_read_input(float *buf, UInt32 n, Float64 sampleTime) {
    const size_t fb = QS_MAX_IN_CH * sizeof(float);
    struct qs_shm *s = atomic_load_explicit(&g_shm, memory_order_acquire);
    if (!s || !(sampleTime >= 0.0)) {
        memset(buf, 0, n * fb);
        return;
    }
    uint64_t T = (uint64_t)sampleTime;
    uint64_t end = T + n;
    uint64_t w = atomic_load_explicit(&s->in_write_frame, memory_order_acquire);
    // Valid frames: [w - (ring - guard), w). Older slots may be overwritten by the daemon.
    uint64_t span = QS_RING_FRAMES - QS_RING_GUARD;
    uint64_t lo = w > span ? w - span : 0;
    uint64_t a = T > lo ? T : lo;
    uint64_t b = end < w ? end : w;
    if (a >= b) {
        memset(buf, 0, n * fb);
        return;
    }
    if (a > T) memset(buf, 0, (size_t)(a - T) * fb);
    qs_ring_read_in(s, a, b, buf + (a - T) * QS_MAX_IN_CH);
    if (b < end) memset(buf + (b - T) * QS_MAX_IN_CH, 0, (size_t)(end - b) * fb);
}

static void qs_do_write_mix(const float *buf, UInt32 n, Float64 sampleTime) {
    // Ramp from the gain the previous buffer ended at to the current setting.
    float g0 = g_io_gain;
    float g1 = qs_vol_gain(atomic_load_explicit(&g_volume, memory_order_relaxed),
                           atomic_load_explicit(&g_mute, memory_order_relaxed));
    g_io_gain = g1;

    struct qs_shm *s = atomic_load_explicit(&g_shm, memory_order_acquire);
    if (!s || !(sampleTime >= 0.0)) return;
    uint64_t T = (uint64_t)sampleTime;
    uint64_t end = T + n;
    // Only write frames the daemon has not consumed yet and that don't lap the reader.
    uint64_t r = atomic_load_explicit(&s->out_read_frame, memory_order_acquire);
    uint64_t hi = r + (QS_RING_FRAMES - QS_RING_GUARD);
    uint64_t a = T > r ? T : r;
    uint64_t b = end < hi ? end : hi;
    if (a >= b) return;
    qs_ring_write_out(s, a, b, buf + (a - T) * QS_MAX_OUT_CH, a - T, n, g0, g1);
    atomic_thread_fence(memory_order_release);
}

// Real-time: no locks, no allocation, no XPC, no logging.
static OSStatus QS_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID,
                                 UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                 const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer) {
    QS_UNUSED(inClientID); QS_UNUSED(ioSecondaryBuffer);
    if (inDriver != gDriverRef) return kAudioHardwareBadObjectError;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    if (!qs_is_stream(inStreamObjectID)) return kAudioHardwareBadObjectError;
    if (!ioMainBuffer || !inIOCycleInfo) return 0;

    if (inOperationID == kAudioServerPlugInIOOperationReadInput && inStreamObjectID == kObjectID_Stream_Input) {
        qs_do_read_input((float *)ioMainBuffer, inIOBufferFrameSize, inIOCycleInfo->mInputTime.mSampleTime);
    } else if (inOperationID == kAudioServerPlugInIOOperationWriteMix && inStreamObjectID == kObjectID_Stream_Output) {
        qs_do_write_mix((const float *)ioMainBuffer, inIOBufferFrameSize, inIOCycleInfo->mOutputTime.mSampleTime);
    }
    return 0;
}
