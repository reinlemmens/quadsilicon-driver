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

Needs macOS 14 (Sonoma) or newer on Apple Silicon.

### With Homebrew

```bash
brew install reinlemmens/tap/quadsilicon
sudo quadsilicon-install
```

Homebrew installs a prebuilt version on macOS 15 and 26. On macOS 14 it builds from source,
which needs the Xcode Command Line Tools (`xcode-select --install`).

`sudo quadsilicon-install` then puts the Core Audio plug-in, MIDI driver, helper daemon and
`QuadSilicon.app` in place; Homebrew cannot do that step itself because it needs root.
After a `brew upgrade quadsilicon`, run it again. To remove: `sudo quadsilicon-uninstall`, then `brew uninstall quadsilicon`.

### From source

Needs the Xcode Command Line Tools (`xcode-select --install`).

```bash
brew install libusb
make && make test
build/quadctl probe          # with the device connected
make install                 # asks for your password
```

The hardware bring-up checklist is in [docs/driver.md](docs/driver.md). There is no
standalone download (.pkg) yet: that needs an Apple-notarized build, and an unnotarized
download is blocked by Gatekeeper. Homebrew's prebuilt versions are not affected.

## License

Apache License 2.0, see [LICENSE](LICENSE). Copyright 2026 Sweele bv.

QuadSilicon is an independent project, not affiliated with, endorsed by or supported by Roland
Corporation. Roland and QUAD-CAPTURE are trademarks of Roland Corporation, used here only to
identify compatible hardware.
