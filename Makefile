# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Sweele bv
# QuadSilicon build. Requires Xcode Command Line Tools and Homebrew libusb (static lib is linked in).
LIBUSB_PREFIX ?= $(shell brew --prefix libusb 2>/dev/null || echo /opt/homebrew/opt/libusb)
ARCH    ?= arm64
# Static libusb from Homebrew targets the host OS; match it to avoid linker warnings.
MACOS_MIN ?= $(shell sw_vers -productVersion | cut -d. -f1).0
ifneq ($(shell test $(firstword $(subst ., ,$(MACOS_MIN))) -ge 14 && echo ok),ok)
$(error QuadSilicon needs macOS 14 (Sonoma) or newer, MACOS_MIN is $(MACOS_MIN))
endif
CC      := clang
CFLAGS  := -arch $(ARCH) -mmacosx-version-min=$(MACOS_MIN) -O2 -g -Wall -Wextra -Wno-unused-parameter \
           -I$(LIBUSB_PREFIX)/include/libusb-1.0
LIBUSB  := $(LIBUSB_PREFIX)/lib/libusb-1.0.a -framework IOKit -framework CoreFoundation -framework Security
B       := build

DRIVER  := $(B)/QuadSilicon.driver
MIDIDRV := $(B)/QuadSilicon\ MIDI.plugin
MIDIDRV_PATH := $(B)/QuadSilicon MIDI.plugin
PANEL   := $(B)/QuadSilicon.app
LIBQUAD := src/libquad/quad.c src/libquad/quad.h
PANEL_SWIFT := $(wildcard src/panel/*.swift)

all: $(B)/quadctl $(B)/quadsilicond $(DRIVER) $(MIDIDRV) $(PANEL)

$(B):
	mkdir -p $(B)

$(B)/quadctl: src/quadctl/quadctl.c $(LIBQUAD) src/common/qs_shm.h | $(B)
	$(CC) $(CFLAGS) -o $@ src/quadctl/quadctl.c src/libquad/quad.c $(LIBUSB)
	codesign -f -s - $@

$(B)/quadsilicond: src/daemon/quadsilicond.c $(LIBQUAD) src/common/qs_shm.h src/common/usbmidi.h | $(B)
	$(CC) $(CFLAGS) -o $@ src/daemon/quadsilicond.c src/libquad/quad.c $(LIBUSB)
	codesign -f -s - $@

$(DRIVER): src/driver/QuadSilicon.c src/driver/qs_volume.h src/driver/Info.plist src/common/qs_shm.h | $(B)
	rm -rf $@
	mkdir -p $@/Contents/MacOS $@/Contents/Resources
	cp src/driver/Info.plist $@/Contents/Info.plist
	$(CC) $(CFLAGS) -bundle -o $@/Contents/MacOS/QuadSilicon src/driver/QuadSilicon.c \
	    -framework CoreFoundation -framework CoreAudio
	codesign -f -s - $@

# CoreMIDI driver for the 5-pin MIDI jacks (talks to quadsilicond, not to USB).
$(MIDIDRV): src/mididriver/QuadMIDI.c src/mididriver/Info.plist src/common/qs_shm.h src/common/usbmidi.h | $(B)
	rm -rf "$(MIDIDRV_PATH)"
	mkdir -p "$(MIDIDRV_PATH)/Contents/MacOS"
	cp src/mididriver/Info.plist "$(MIDIDRV_PATH)/Contents/Info.plist"
	$(CC) $(CFLAGS) -bundle -o "$(MIDIDRV_PATH)/Contents/MacOS/QuadMIDI" src/mididriver/QuadMIDI.c \
	    -framework CoreFoundation -framework CoreMIDI
	codesign -f -s - "$(MIDIDRV_PATH)"

# Control panel app (SwiftUI). The C control layer (qsctl + libquad) is linked in statically.
$(B)/panel-c.o: src/panel/qsctl.c src/panel/qsctl.h $(LIBQUAD) src/common/qs_shm.h | $(B)
	$(CC) $(CFLAGS) -c -o $(B)/qsctl.o src/panel/qsctl.c
	$(CC) $(CFLAGS) -c -o $(B)/quad.o src/libquad/quad.c
	ld -r -arch $(ARCH) -o $@ $(B)/qsctl.o $(B)/quad.o

$(PANEL): $(PANEL_SWIFT) $(B)/panel-c.o src/panel/Info.plist src/panel/module.modulemap $(wildcard src/panel/Resources/*)
	rm -rf $@
	mkdir -p $@/Contents/MacOS $@/Contents/Resources
	cp src/panel/Info.plist $@/Contents/Info.plist
	cp src/panel/Resources/* $@/Contents/Resources/
	swiftc -O -swift-version 5 -parse-as-library -target $(ARCH)-apple-macos$(MACOS_MIN) \
	    -Xcc -fmodule-map-file=src/panel/module.modulemap -I src/panel \
	    -o $@/Contents/MacOS/QuadSilicon $(PANEL_SWIFT) $(B)/panel-c.o $(LIBUSB)
	codesign -f -s - $@

panel: $(PANEL)
	open $(PANEL)

install: all
	sudo packaging/install.sh

uninstall:
	sudo packaging/uninstall.sh

clean:
	rm -rf $(B)

.PHONY: all install uninstall clean panel

test: $(B)/panel-c.o | $(B)
	mkdir -p $(B)/conformance
	$(CC) $(CFLAGS) -O0 -o $(B)/test_libquad tests/test_libquad.c src/libquad/quad.c $(LIBUSB)
	$(B)/test_libquad && echo "libquad tests passed"
	$(CC) $(CFLAGS) -O0 -o $(B)/test_volume tests/test_volume.c
	$(B)/test_volume && echo "volume tests passed"
	swiftc -swift-version 5 -parse-as-library -target $(ARCH)-apple-macos$(MACOS_MIN) \
	    -Xcc -fmodule-map-file=src/panel/module.modulemap -I src/panel \
	    -o $(B)/test_panel tests/test_panel.swift src/panel/Params.swift src/panel/Incoming.swift src/panel/Device.swift \
	    $(B)/panel-c.o $(LIBUSB)
	QS_SPEC=tests/conformance/spec.json QS_GOLDEN=$(B)/conformance/quadsilicon-panel.golden.json $(B)/test_panel
	python3 tests/test_conformance.py
	python3 tools/conformance/compare.py golden $(B)/conformance/quadsilicon-panel.golden.json \
	    --name quadsilicon-panel --outgoing-only --results $(B)/conformance/quadsilicon-panel.json
.PHONY: test

# Parity matrix: our encoder plus every Windows capture session copied into captures/.
conformance: test
	python3 tools/conformance/compare.py matrix $(B)/conformance/quadsilicon-panel.json \
	    $(wildcard captures/*/results.json) -o $(B)/conformance/parity.md
.PHONY: conformance
