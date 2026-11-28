#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
set -eu
[ "$(id -u)" -eq 0 ] || { echo "Run as root: sudo $0" >&2; exit 1; }
PLIST=/Library/LaunchDaemons/com.quadsilicon.daemon.plist
launchctl bootout system "$PLIST" 2>/dev/null || true
rm -f "$PLIST" /usr/local/bin/quadctl
rm -rf "/Library/Application Support/QuadSilicon" /Library/Audio/Plug-Ins/HAL/QuadSilicon.driver \
       /Applications/QuadSilicon.app "/Library/Audio/MIDI Drivers/QuadSilicon MIDI.plugin"
killall coreaudiod 2>/dev/null || true
killall MIDIServer 2>/dev/null || true
echo "QuadSilicon removed."
