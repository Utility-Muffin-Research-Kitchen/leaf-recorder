# SPDX-License-Identifier: MIT
# make mlp1 | rgdsplus    build/<board>/leaf-recorder
# make test               the tests, no handheld needed
# make package            dist/leaf-recorder-<version>-<board>.zip for both boards
#
# All of it runs in xylem's toolchain image, so Docker is all you need. Inside
# that image (IN_IMAGE=1) make calls itself to do the work.
include versions.env
BOARDS := mlp1 rgdsplus
SRC := main options util files clock timeline h264 display screen encoder sound writer finish
PURE := options util files clock timeline h264 display writer finish
AV := avformat avcodec swresample avutil
WARN := -std=c11 -Wall -Wextra -Wshadow -Wstrict-prototypes -Werror -D_GNU_SOURCE

.PHONY: all test run-units run-recording package clean $(BOARDS)
.SECONDARY:
all: $(BOARDS)

ifndef IN_IMAGE
RUN := docker run --rm --tmpfs /small:size=3m -v "$(CURDIR)":/w -w /w -e IN_IMAGE=1 $(TOOLCHAIN_IMAGE) make --no-print-directory -Otarget -j8

$(BOARDS) test package:
	@$(RUN) $@
else

build/ffmpeg-%/stamp: versions.env scripts/build-ffmpeg.sh
	scripts/build-ffmpeg.sh $*
	touch $@

# Both boards have the same processor and the same system libraries, so there is
# one build; each board gets its own copy, as its release has its own zip.
PC := $(CROSS_COMPILE)pkg-config
DEPS := libdrm gbm egl glesv2 libpulse
CROSS_CFLAGS = -O2 -g -mcpu=cortex-a55 $(WARN) -DVERSION='"$(VERSION)"' \
	-isystem build/ffmpeg-xylem/include $(shell pkg-config --cflags $(DEPS))
CROSS_LDFLAGS = -Lbuild/ffmpeg-xylem/lib $(AV:%=-l%) $(shell pkg-config --libs $(DEPS)) \
	-lpthread -lm -Wl,--as-needed,--gc-sections

build/xylem/%.o: src/%.c $(wildcard src/*.h) versions.env Makefile build/ffmpeg-xylem/stamp
	@mkdir -p $(@D)
	@echo "  $@"
	@$(CROSS_COMPILE)gcc $(CROSS_CFLAGS) -c $< -o $@

build/xylem/leaf-recorder: $(SRC:%=build/xylem/%.o)
	@echo "  $@"
	@$(CROSS_COMPILE)gcc $^ $(CROSS_LDFLAGS) -o $@

$(BOARDS): %: build/%/leaf-recorder
build/%/leaf-recorder: build/xylem/leaf-recorder
	@mkdir -p $(@D)
	@echo "  $@"
	@$(CROSS_COMPILE)strip -o $@ $<

# ---- Tests, for the machine they run on ----

TEST_CC := /usr/bin/gcc
TEST_CFLAGS := -O1 -g -fsanitize=address,undefined $(WARN) -Isrc -isystem build/ffmpeg-test/include \
	-DVERSION='"$(VERSION)"'
TEST_LDFLAGS := -Lbuild/ffmpeg-test/lib $(AV:%=-l%) -lpthread -lm

build/test/%.o: src/%.c $(wildcard src/*.h) Makefile build/ffmpeg-test/stamp
	@mkdir -p $(@D)
	@echo "  $@"
	@$(TEST_CC) $(TEST_CFLAGS) -c $< -o $@

build/test/%: tests/%.c tests/test.h $(PURE:%=build/test/%.o)
	@echo "  $@"
	@$(TEST_CC) $(TEST_CFLAGS) $< $(PURE:%=build/test/%.o) $(TEST_LDFLAGS) -o $@

test: run-units run-recording
run-units: build/test/units
	$<
run-recording: build/test/recording
	$< tests/data

package: $(BOARDS)
	scripts/package.sh $(BOARDS)
endif

clean:
	rm -rf build/xylem build/test $(BOARDS:%=build/%) dist
