#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
# Install QuadSilicon (run as root from the repo root after `make`).
set -eu
SUPPORT="/Library/Application Support/QuadSilicon"
PLIST=/Library/LaunchDaemons/com.quadsilicon.daemon.plist
HAL=/Library/Audio/Plug-Ins/HAL/QuadSilicon.driver
MIDI="/Library/Audio/MIDI Drivers/QuadSilicon MIDI.plugin"

launchctl bootout system "$PLIST" 2>/dev/null || true
mkdir -p "$SUPPORT"
install -m 755 build/quadsilicond "$SUPPORT/quadsilicond"
install -m 755 build/quadctl /usr/local/bin/quadctl 2>/dev/null || { mkdir -p /usr/local/bin; install -m 755 build/quadctl /usr/local/bin/quadctl; }
install -m 644 packaging/com.quadsilicon.daemon.plist "$PLIST"
chown root:wheel "$PLIST"
rm -rf "$HAL"
cp -R build/QuadSilicon.driver "$HAL"
chown -R root:wheel "$HAL"
rm -rf "$MIDI"
mkdir -p "/Library/Audio/MIDI Drivers"
cp -R "build/QuadSilicon MIDI.plugin" "$MIDI"
chown -R root:wheel "$MIDI"
rm -rf /Applications/QuadSilicon.app
cp -R build/QuadSilicon.app /Applications/QuadSilicon.app
launchctl bootstrap system "$PLIST"
# Reload Core Audio so it picks up the plug-in.
killall coreaudiod 2>/dev/null || true
# Restart the MIDI server so it loads the MIDI driver (it relaunches on demand).
killall MIDIServer 2>/dev/null || true
echo "QuadSilicon installed. Logs: log stream --predicate 'subsystem BEGINSWITH \"com.quadsilicon\"'"
