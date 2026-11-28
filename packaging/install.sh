#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
# Install QuadSilicon system-wide (run as root after `make`). Works from a source checkout
# and from a Homebrew install (`sudo quadsilicon-install`), finding the build next to this script.
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"
[ "$(id -u)" -eq 0 ] || { echo "Run as root: sudo $0" >&2; exit 1; }
[ -d "$BUILD/QuadSilicon.driver" ] || { echo "No build found in $BUILD; run make first." >&2; exit 1; }
SUPPORT="/Library/Application Support/QuadSilicon"
PLIST=/Library/LaunchDaemons/com.quadsilicon.daemon.plist
HAL=/Library/Audio/Plug-Ins/HAL/QuadSilicon.driver
MIDI="/Library/Audio/MIDI Drivers/QuadSilicon MIDI.plugin"

launchctl bootout system "$PLIST" 2>/dev/null || true
mkdir -p "$SUPPORT"
install -m 755 "$BUILD/quadsilicond" "$SUPPORT/quadsilicond"
# Homebrew puts quadctl on the PATH itself; a source build installs it to /usr/local/bin.
if [ -f "$BUILD/quadctl" ]; then mkdir -p /usr/local/bin; install -m 755 "$BUILD/quadctl" /usr/local/bin/quadctl; fi
install -m 644 "$ROOT/packaging/com.quadsilicon.daemon.plist" "$PLIST"
chown root:wheel "$PLIST"
rm -rf "$HAL"
cp -R "$BUILD/QuadSilicon.driver" "$HAL"
chown -R root:wheel "$HAL"
rm -rf "$MIDI"
mkdir -p "/Library/Audio/MIDI Drivers"
cp -R "$BUILD/QuadSilicon MIDI.plugin" "$MIDI"
chown -R root:wheel "$MIDI"
rm -rf /Applications/QuadSilicon.app
cp -R "$BUILD/QuadSilicon.app" /Applications/QuadSilicon.app
launchctl bootstrap system "$PLIST"
# Reload Core Audio so it picks up the plug-in.
killall coreaudiod 2>/dev/null || true
# Restart the MIDI server so it loads the MIDI driver (it relaunches on demand).
killall MIDIServer 2>/dev/null || true
echo "QuadSilicon installed. Logs: log stream --predicate 'subsystem BEGINSWITH \"com.quadsilicon\"'"
