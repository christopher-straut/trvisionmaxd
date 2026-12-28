# trvisionmaxd: Thermalright Peerless Assassin 120 Vision Max LCD daemon
#
# Targets:
#
#   make            build the trvisionmaxd binary and its video decoder
#   make test       build and run the unit tests, check that the version
#                   numbers agree, and test the release script (no
#                   hardware needed)
#   make run        build and run the daemon (Ctrl-C to stop)
#   make clean      remove build artifacts
#
# Dependencies (Debian):
#   libusb-1.0-0-dev  raw USB bulk transfers
#   libjpeg-dev       in-memory JPEG encoding (and background.jpg decoding)
#   libfreetype-dev   TTF/OTF text rendering
#   libfontconfig-dev finding fonts by name, wherever they are installed
#   libavcodec-dev libavformat-dev libavutil-dev libswscale-dev
#                     decoding background videos (only the video decoder,
#                     trvisionmaxd-video.so, links these)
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
# include dir on Debian; -ldl is for dlopen(), which loads NVIDIA's library
# and the video decoder.
#
# ffmpeg's libraries bring in more than a hundred others, about 10 MB of
# memory, and only a theme with a video background needs them. So only the
# video decoder links them, and the program loads the decoder when a video
# opens (see src/video.c).
CFLAGS  ?= -O2 -g
# On amd64 the program is built for x86-64-v3: AVX2 and what came with it,
# which Intel's Core processors have since 2013 and AMD's Ryzen from the
# start. The splice is 10 to 15 percent faster that way. src/cpu.c stops
# the program with a message on an older processor. `make ARCH_FLAGS=`
# builds for any amd64 processor.
ifneq ($(filter x86_64%,$(shell $(CC) -dumpmachine)),)
ARCH_FLAGS ?= -march=x86-64-v3
endif
override CFLAGS += $(ARCH_FLAGS) -std=c11 -D_DEFAULT_SOURCE -Wall -Wextra -Werror \
                   -I/usr/include/freetype2
LDLIBS     := -lusb-1.0 -ljpeg -lfreetype -lfontconfig -ldl -lm
VIDEO_LIBS := -lavformat -lavcodec -lswscale -lavutil -lm

# The version lives in the top entry of debian/changelog
# ("trvisionmaxd (1.0.0) trixie"), so one edit updates both --version and
# the .deb. `make test` checks that the manual pages and the package file
# names in the README carry the changelog version. The grep finds the
# first run of digits and dots, which is "1.0.0". The package is native
# (debian/source/format), so the version has no Debian revision. The
# pattern avoids ")" on purpose: inside $(shell ...), a ")" would end the
# make function early.
VERSION := $(shell head -1 debian/changelog | grep -o '[0-9][0-9.]*' | head -1)
override CPPFLAGS += -DVERSION='"$(VERSION)"'

# Keep the public binary name; sources live in src/.
SRC    := src
TARGET := trvisionmaxd
# The video decoder: the one source file that uses ffmpeg, as a shared
# object the program loads from its own folder or /usr/lib/trvisionmaxd.
DECODER     := trvisionmaxd-video.so
DECODER_SRC := $(SRC)/video_decode.c

# Modules (one translation unit each). frame.c is pure geometry.
CPU      := $(SRC)/cpu.c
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

ALL := $(CPU) $(FRAME) $(JPEG) $(USB) $(FIELDS) $(FONT) $(THEME) $(RENDER) $(VIDEO) $(MAIN)

.PHONY: all test run clean

all: $(TARGET) $(DECODER)

# debian/changelog is a prerequisite because the version comes from there:
# a new changelog entry must rebuild the binary, or --version keeps
# printing the old version.
$(TARGET): $(ALL) $(wildcard $(SRC)/*.h) debian/changelog
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $(ALL) $(LDLIBS)

$(DECODER): $(DECODER_SRC) $(wildcard $(SRC)/*.h)
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -shared $(LDFLAGS) -o $@ $(DECODER_SRC) $(VIDEO_LIBS)

# The unit tests link every module except main.c (theme, fields, render,
# font, JPEG, frame helpers); nothing on their paths touches USB hardware.
# They link the video decoder in directly (TRVM_VIDEO_BUILTIN) so the tests
# run from any folder.
TEST_SRCS := $(filter-out $(MAIN),$(ALL)) $(DECODER_SRC) $(TEST)

# After the unit tests, the program itself runs on a packaged video theme,
# to check that the program finds and loads its decoder. The unit tests
# can't check that, with the decoder linked in. (--preview needs no cooler,
# and the picture goes to /dev/null.)
#
# The last steps check the version in the manual pages and the README
# against debian/changelog, and run the script of the CI's release job with
# a stand-in for gh (.github/scripts/draft-release-test.sh).
test: all $(TEST_SRCS) $(wildcard $(SRC)/*.h)
	$(CC) $(CPPFLAGS) -DTRVM_VIDEO_BUILTIN $(CFLAGS) $(LDFLAGS) -o test_frame $(TEST_SRCS) $(LDLIBS) $(VIDEO_LIBS)
	./test_frame
	./$(TARGET) --theme themes/plasma --preview /dev/null
	@for page in man/trvisionmaxd.1 man/trvisionmaxd-theme.5; do \
	  grep -q '"trvisionmaxd $(VERSION)"' $$page || \
	    { echo "$$page does not match debian/changelog ($(VERSION))"; exit 1; }; \
	done
	@for name in $$(grep -oE 'trvisionmaxd_[0-9][0-9.]*_amd64\.deb' README.md | sort -u); do \
	  [ "$$name" = "trvisionmaxd_$(VERSION)_amd64.deb" ] || \
	    { echo "$$name in the README does not match debian/changelog ($(VERSION))"; exit 1; }; \
	done
	@grep -q 'to upgrade to version $(VERSION):' README.md || \
	  { echo "the upgrade example in the README does not match debian/changelog ($(VERSION))"; exit 1; }
	sh .github/scripts/draft-release-test.sh

run: all
	./$(TARGET)

clean:
	rm -f $(TARGET) $(DECODER) test_frame
