# QuadSilicon driver

User-space driver for the Roland QUAD-CAPTURE (UA-55) on Apple Silicon. No kernel
extension: a root helper daemon drives the USB device through libusb, and a Core Audio
HAL plug-in exposes it to apps.

**Status: USB streaming works on hardware** (bring-up steps 1–4 below, 2026-11-24): descriptors,
sample-rate switching, capture and playback at 44.1/48/96/192 kHz, verified with a looped-back
tone. The SysEx/mixer path and the Core Audio plug-in are not tested on hardware yet.

## Components

```
 apps ── Core Audio (coreaudiod)
            └── QuadSilicon.driver        HAL plug-in, /Library/Audio/Plug-Ins/HAL
                   │  XPC: attach / start / stop / set rate
                   │  shared memory: float rings + clock anchor (src/common/qs_shm.h)
            quadsilicond                  LaunchDaemon, mach service com.quadsilicon.daemon
                   └── libquad ── libusb ── QUAD-CAPTURE (0582:012f)
 quadctl ──────────┤ (direct libusb, or via the daemon when it owns the device)
 QuadSilicon.app ──┘ control panel, same two paths
```

| Path | What |
|---|---|
| `src/libquad/` | USB layer: descriptors, sample-rate vendor request, isochronous streaming with implicit feedback, SysEx on MIDI cable 1 |
| `src/daemon/quadsilicond.c` | Daemon: hot-plug, real-time USB event thread, int32 <-> float conversion, clock filter, XPC service |
| `src/driver/` | HAL plug-in (AudioServerPlugIn) |
| `src/quadctl/quadctl.c` | CLI: probe, rate, direct record/tone test, raw SysEx, mixer parameters |
| `src/panel/` | Control panel app (SwiftUI) and its C control layer `qsctl` |
| `src/common/qs_shm.h` | Shared-memory layout and XPC protocol |
| `packaging/` | LaunchDaemon plist, install/uninstall scripts |

## Build and install

```bash
brew install libusb
make            # build/quadctl, build/quadsilicond, build/QuadSilicon.driver, build/QuadSilicon.app (ad-hoc signed)
make panel      # build and open the control panel
make test       # offline libquad and panel-encoding tests
make install    # sudo: daemon, plug-in, /usr/local/bin/quadctl, /Applications/QuadSilicon.app, restarts coreaudiod
make uninstall
```

Logs: `log stream --predicate 'subsystem BEGINSWITH "com.quadsilicon"'`.

## Control panel

`QuadSilicon.app` is the control panel: per input a preamp (sensitivity in dB,
lo-cut, phase) and compressor (on/off, gate, threshold, ratio, attack, release, make-up gain,
with a live transfer curve), stereo link, the three Input Mixer faders (named as in the owner's manual: INPUT 1, INPUT 2, COAX(3/4)), level meters, the
sample rate and an Auto-Sens button in the toolbar. Settings (⌘,) holds the coaxial digital
input (auto/off) and output source, auto-sens mode and margin, firmware versions, "Read
Settings from Device" and "Initialize…" (factory reset, with confirmation). Values are shown in the units of the owner's manual
(tables in `src/panel/Params.swift`).

- **Connection**: through the daemon when it runs (the panel then works while apps stream
  audio), otherwise it opens the device directly over USB and keeps it open. In that case the
  daemon can't claim the device until the panel quits. Through the daemon, the panel
  subscribes (`QS_OP_SUBSCRIBE`) and the daemon forwards every SysEx the device sends.
- **State**: on connect the panel reads the parameter block (RQ1, retried once a second, 3
  times) and shows the device's settings. Single-parameter DT1s from the
  device (auto-sens results, presumably front-panel changes) update it live; a report for a
  control written in the last 0.5 s is ignored so a knob being dragged doesn't jump back. If
  the device doesn't answer, a banner says the panel shows the settings last saved on this
  Mac, with "Try Again" and "Apply to Device" (⇧⌘S, sends everything as one parameter-block write, the only way to give Input 1 and 2 different mixer levels). ⌘R reads again. Each
  control sends its own DT1 as it moves; knob drags are coalesced to one write per 25 ms.
- **Meters**: preamp in, compressor out and gain reduction per input, mix output L/R, with
  clip lights held 1.5 s (−2 dBFS for preamp/compressor, 0 dBFS for the mix). The preamp level is also a dot on the compressor curve. The panel enables metering
  and re-sends the enable when no meter message arrived for 0.6 s; it switches metering off
  when it quits. Can be hidden in Settings.
- **Messages**: the toolbar's message log shows every SysEx sent and received except meter
  data, and "Read Settings" sends the RQ1 again.
- **Controls**: drag knobs up/down (Option for fine steps), double-click to reset; faders
  double-click to 0 dB. All controls work with VoiceOver.
- **Debug**: `QS_SNAPSHOT=/tmp/panel.png` (plus `QS_SNAPSHOT_DARK=1`, `QS_SNAPSHOT_LOG=1`,
  `QS_SNAPSHOT_ABOUT=1` or `QS_SNAPSHOT_SETTINGS=1`) captures the window to a PNG after 2 s.
  `QS_DEMO=1` runs without a device: a synthetic parameter block and meter messages go through
  the real parser, and writes only go to the message log.
- **Branding**: Sweele logo (from sweele.be) in the window corner and the About window, no
  Roland marks. `src/panel/Resources/` holds the logo and a dark-mode copy with white lettering.

On hardware (direct USB): connecting, reading the device's settings and the meters work;
the firmware shows as 1.04 (012E). The device echoes each write back, which the panel's
0.5 s ignore window absorbs. Not yet exercised on hardware: the panel's writes (only two
addresses were written, with `quadctl`), auto-sens, Initialize, and the daemon path. Rate
changes the panel makes are logged in the message log.

## How streaming works

- **Endpoints and format** (confirmed by `quadctl probe`, [captures/probe.txt](../captures/probe.txt)):
  playback interface 0, isochronous OUT `0x05`; capture interface 1, isochronous IN `0x85`
  (asynchronous); 24-bit audio in 32-bit little-endian slots. Each altsetting carries a
  UAC1-style format descriptor with one rate, and libquad takes altsetting, channel count
  and max packet size from it:

  | Alt | Rate | Play / cap channels | Play / cap bytes per microframe |
  |---|---|---|---|
  | 1 | 44.1 kHz | 4 / 6 | 112 / 168 |
  | 2 | 48 kHz | 4 / 6 | 112 / 168 |
  | 3 | 96 kHz | 4 / 6 | 208 / 312 |
  | 4 | 192 kHz | 2 / 2 | 200 / 200 |

  Interface 2 is MIDI (alt 0 bulk `0x06`/`0x86`). Interfaces 3 and 4 each have an 8-byte
  interrupt IN endpoint (`0x82`, `0x81`); one is probably the status record.
- **Capture channels**: 1–2 are the analog inputs, 3–4 the coaxial digital input (digital
  silence without a source), 5–6 the device's own output mix looped back (playback 1/2 plus
  direct monitoring). A −12 dBFS tone played on outputs 1/2 returns at exactly −12.0 dBFS on
  5/6, which confirms the 24-bit audio is left-justified in its 32-bit slot.
- **Implicit feedback**: playback is started first, with nominal packet sizes. Each received
  capture packet's frame count is queued and reused for the next playback packet, so
  playback follows the device clock exactly.
- **Sample rate**: vendor request `40 03 0008 0000` with `40 rr rr rr`, polled with
  `C0 03 0001 0000` until the device reports the new rate. Streaming stops around the change.
- **Timeline**: device sample time is the capture frame counter. The daemon writes captured
  frames into `in_ring[t mod 16384]` and publishes a filtered (sample time, host time) anchor
  after every capture transfer. The plug-in derives Core Audio zero time stamps from it.
- **Playback alignment**: once capture runs, the daemon locks the playback packet counter to
  the capture counter, so the frame it sends now is read from `out_ring` at the current
  capture position. Output latency is the plug-in's output safety offset plus the USB queue
  (8 transfers × 16 packets = 16 ms by default).
- **Isochronous scheduling on macOS**: libusb schedules each transfer 4 bus frames (ms) ahead,
  or right after the previous one on that endpoint if that is later. macOS rejects a transfer
  whose frame is too close with `kIOReturnIsoTooOld` (`LIBUSB_ERROR_OTHER`), so a few ms of
  delay in the event loop used to kill the stream. libquad now retries the submit (libusb has
  already moved on to a later frame), counts it as a dropout, and fills a skipped capture
  transfer with silence so the capture frame counter stays on the device clock. The event
  loop runs with real-time priority (`quad_thread_realtime`). Measured over 2 minutes:
  8 × 8 packets had 4 dropouts, 8 × 16 had none.
- **Output volume**: the device has no USB volume control (OUTPUT is an analog knob), so the
  plug-in has a software volume and mute on the output: macOS's volume slider and keys work.
  It scales all 4 playback channels before they go into `out_ring`, ramping over one IO
  buffer to avoid zipper noise. Curve dB = −64 × (1 − s)², s = slider position 0–1 (half
  is −16 dB, 0 is silence; `src/driver/qs_volume.h`). Values are kept with
  `WriteToStorage` and restored when coreaudiod starts. At full volume samples pass through
  unchanged.
- **Mixer/DSP**: Roland DT1/RQ1 SysEx on USB-MIDI cable 1 of the MIDI interface (2).

## Tunables (environment of quadsilicond or quadctl)

| Variable | Default | Effect |
|---|---|---|
| `QS_XFERS` | 8 | isochronous transfers in flight per direction |
| `QS_PKTS` | 16 | packets per transfer (8 packets = 1 ms) |
| `QS_PLAY_ALT`, `QS_CAP_ALT` | from descriptors, else 1 | altsettings |
| `QS_PLAY_CH`, `QS_CAP_CH` | 4/6 (≤96 kHz), 2/2 above | 32-bit slots per frame |

For the daemon, add them under `EnvironmentVariables` in
`/Library/LaunchDaemons/com.quadsilicon.daemon.plist`.

## Bring-up checklist

Do these in order with the device connected and the daemon **not** running
(`sudo launchctl bootout system /Library/LaunchDaemons/com.quadsilicon.daemon.plist`),
so `quadctl` can open the device directly.

1. `build/quadctl probe` — save the output to `captures/probe.txt`. Check:
   interfaces 0/1 have an alt 1 with iso endpoints `0x05`/`0x85`; what interfaces 3 and 4
   are (the status-record endpoint is probably one of them); the reported rate.
   If opening fails with `LIBUSB_ERROR_ACCESS`, another driver holds an interface.
2. `build/quadctl rate 48000`, then `build/quadctl rate` — the sample-rate request works.
3. `build/quadctl stream -s 5 -o /tmp/in.wav` with something plugged into input 1 —
   prints packet counts and per-channel peaks. Expect ~5 s of frames and a non-silent
   channel 1. If peaks are ~48 dB too low, the samples are right-justified 24-bit
   (adjust the conversion in the daemon).
4. `build/quadctl stream -s 5 -t 440` — 440 Hz on outputs 1/2 at −12 dBFS.
5. `build/quadctl dump` — the device answers the RQ1 with the parameter block.
   `build/quadctl listen -m 3` enables the meters and prints what the device sends.
6. `make install`, then pick "QUAD-CAPTURE" in Audio MIDI Setup and play/record.
   `quadctl status` shows the daemon's view, xruns and USB errors.

Results of the first run are in `captures/`: `probe.txt`, `stream-record.txt`,
`stream-tone.txt` and the recorded WAVs. `quadctl stream` reports dropouts at the end; if
they appear, raise `QS_PKTS` or `QS_XFERS` (more latency, more margin).

## Known gaps

- The device supports 44.1, 48, 96 and 192 kHz only (one altsetting per rate, no 88.2/176.4).
  192 kHz is 2 in / 2 out; the plug-in only offers 44.1, 48 and 96 kHz.
- The CoreMIDI driver (`QuadSilicon MIDI.plugin`, MIDI jacks via the daemon on cable 0) is not yet tested on hardware.
- Most control-panel writes, the panel's Auto-Sens button and Initialize are untested on
  hardware. Front-panel SENS knobs and AUTO-SENS do report to the panel.
- Hardware-only, not visible to software: MONO, MIX and OUTPUT (front; the Mac's volume is a
  separate software stage before it), PHANTOM, Hi-Z and
  GROUND LIFT (rear). The panel's Input Mixer faders feed the direct mixer; the MIX knob then
  balances them against computer playback.
- The "allstat" status record (sample-rate/lock status) is not read; its endpoint is unknown.
- Safety offsets and latency figures in the plug-in are first guesses to tune on hardware;
  the reported output latency does not yet include the 16 ms USB queue.
- A stream error in the daemon (all resubmit retries failed, or a transfer error) is handled as
  device loss.
- XPC service accepts any local client.
- Hot-plug only flips the device's "alive" state; the device stays in the list when unplugged.
  Before the plug-in first reaches the daemon it reports the device as alive.
- No volume/mute controls in Core Audio.
