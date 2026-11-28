# QuadSilicon

User-space macOS driver for the **Roland QUAD-CAPTURE (UA-55, USB `0582:012f`)** on Apple
Silicon Macs. Roland's official macOS driver is an Intel-only kernel extension and does not
run on Apple Silicon; QuadSilicon makes the interface usable again without a kernel extension.

> **Status: alpha.** USB streaming and the control panel work on hardware. The Core Audio
> plug-in with its helper daemon, and most individual panel controls, are not yet tested on
> hardware. Expect rough edges.

## Compatibility

| | |
|---|---|
| Device | Roland QUAD-CAPTURE (UA-55) |
| Macs | Apple Silicon (arm64) |
| Sample rates | 44.1, 48, 96 and 192 kHz (192 kHz is 2 in / 2 out) |
| Audio | 4 outputs, 6 inputs (analog 1–2, coaxial 3–4, loopback 5–6) at up to 96 kHz |
| Control | preamp, compressor, input mixer, auto-sens, meters, digital I/O settings |

## How it works

- **Helper daemon** (`quadsilicond`): claims the device via libusb and runs the isochronous
  audio streams. Playback is clocked from the capture stream (implicit feedback).
- **Core Audio HAL plug-in** (AudioServerPlugIn): exposes a "QUAD-CAPTURE" device to apps and
  exchanges audio with the daemon through a shared-memory ring buffer.
- **CoreMIDI driver**: exposes the 5-pin MIDI IN/OUT jacks.
- **Control panel** (`QuadSilicon.app`): the device's preamp, compressor and mixer settings
  with live level meters.

## Install

Needs macOS 14 (Sonoma) or newer on Apple Silicon, and the Xcode Command Line Tools
(`xcode-select --install`).

### With Homebrew

```bash
brew install reinlemmens/tap/quadsilicon
sudo quadsilicon-install
```

Homebrew builds QuadSilicon on your Mac. `sudo quadsilicon-install` then puts the Core Audio
plug-in, MIDI driver, helper daemon and `QuadSilicon.app` in place; Homebrew cannot do that
step itself because it needs root. After a `brew upgrade quadsilicon`, run it again.
To remove: `sudo quadsilicon-uninstall`, then `brew uninstall quadsilicon`.

### From source

```bash
brew install libusb
make && make test
build/quadctl probe          # with the device connected
make install                 # asks for your password
```

The hardware bring-up checklist is in [docs/driver.md](docs/driver.md). There is no prebuilt
download yet: builds are ad-hoc signed, which only works on the Mac that built them.

## License

Apache License 2.0, see [LICENSE](LICENSE). Copyright 2026 Sweele bv.

QuadSilicon is an independent project, not affiliated with, endorsed by or supported by Roland
Corporation. Roland and QUAD-CAPTURE are trademarks of Roland Corporation, used here only to
identify compatible hardware.
