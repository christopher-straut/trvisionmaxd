# trvisionmaxd: Thermalright Peerless Assassin 120 Vision Max LCD daemon
#
# Targets:
#
#   make            build the trvisionmaxd binary
#   make test       build and run the unit tests (no hardware needed)
#   make run        build and run the daemon (Ctrl-C to stop)
#   make clean      remove build artifacts
#
# Dependencies (Debian):
#   libusb-1.0-0-dev  raw USB bulk transfers
#   libjpeg-dev       in-memory JPEG encoding (and background.jpg decoding)
#   libfreetype-dev   TTF/OTF text rendering
#   libfontconfig-dev finding fonts by name, wherever they are installed
#   libavcodec-dev libavformat-dev libavutil-dev libswscale-dev
#                     background video engine
# See README.md.

CC      ?= gcc
# Build flags: CFLAGS / CPPFLAGS / LDFLAGS from the environment (e.g. the
# hardening flags dpkg-buildflags exports during a package build) are
# kept, and the flags this code needs are appended with `override` so a
# command-line or environment value can't drop them. Libraries go in
# LDLIBS (after the objects, where the linker needs them).
#
# _DEFAULT_SOURCE exposes the POSIX bits (usleep, sigaction, ...) that a bare
# -std=c11 would otherwise hide. freetype headers live in a non-default
# include dir on Debian; -ldl is for the dlopen()-based NVIDIA NVML probe.
CFLAGS  ?= -O2 -g
override CFLAGS += -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror \
                   -I/usr/include/freetype2
LDLIBS  := -lusb-1.0 -ljpeg -lfreetype -lfontconfig -ldl \
           -lavformat -lavcodec -lswscale -lavutil -lm

# The version lives only in the top entry of debian/changelog
# ("trvisionmaxd (1.0.0) trixie"), so one edit updates both --version and
# the .deb. The grep finds the first run of digits and dots, which is
# "1.0.0". The package is native (debian/source/format), so the version
# has no Debian revision. The pattern avoids ")" on purpose: inside
# $(shell ...), a ")" would end the make function early.
VERSION := $(shell head -1 debian/changelog | grep -o '[0-9][0-9.]*' | head -1)
override CPPFLAGS += -DVERSION='"$(VERSION)"'

# Keep the public binary name; sources live in src/.
SRC    := src
TARGET := trvisionmaxd

# Modules (one translation unit each). frame.c is pure geometry.
FRAME    := $(SRC)/frame.c
JPEG     := $(SRC)/jpeg.c
USB      := $(SRC)/usb_lcd.c
FIELDS   := $(SRC)/fields.c
FONT     := $(SRC)/font.c
THEME    := $(SRC)/theme.c
RENDER   := $(SRC)/render.c
VIDEO    := $(SRC)/video.c
MAIN     := $(SRC)/main.c
TEST     := $(SRC)/test_frame.c

ALL := $(FRAME) $(JPEG) $(USB) $(FIELDS) $(FONT) $(THEME) $(RENDER) $(VIDEO) $(MAIN)

.PHONY: all test run clean

all: $(TARGET)

# debian/changelog is a prerequisite because the version comes from there:
# a new changelog entry must rebuild the binary, or --version keeps
# printing the old version.
$(TARGET): $(ALL) $(wildcard $(SRC)/*.h) debian/changelog
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(ALL) $(LDLIBS)

# The unit tests link every module except main.c (theme, fields, render,
# font, JPEG, frame helpers); nothing on their paths touches USB hardware.
TEST_SRCS := $(filter-out $(MAIN),$(ALL)) $(TEST)

test: $(TEST_SRCS) $(wildcard $(SRC)/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o test_frame $(TEST_SRCS) $(LDLIBS)
	./test_frame

run: $(TARGET)
	./$(TARGET)

clean:
	rm -f $(TARGET) test_frame
