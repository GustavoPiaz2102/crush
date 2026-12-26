# crush — C-based · Userland Shell
#
#   make            build ./crush
#   make debug      rebuild ./crush with AddressSanitizer + UBSan
#                   (objects in build-debug/; run `make clean && make`
#                   to get the plain binary back)
#   make test       build, then run the full test suite
#                   (tests/run_tests.sh, which includes the PTY
#                   tests in tests/pty_tests.py)
#   make test-debug rebuild with ASan+UBSan, then run the same
#                   suite against the sanitised binary (leak
#                   detection on; afterwards `make clean && make`
#                   restores the plain binary)
#   make install    install to $(PREFIX)/bin (PREFIX ?= /usr/local,
#                   DESTDIR honoured for packaging)
#   make clean      remove binaries and object directories
#
# No dependencies beyond libc and libm: the line editor is our own,
# there is no readline. Every src/*.c file is part of the build
# (wildcard), including src/configurator.c.

CC      ?= cc
PREFIX  ?= /usr/local
CFLAGS  ?= -O2 -g
LDFLAGS ?=
LDLIBS  := -lm

BUILD_DIR ?= build
EXTRA_CFLAGS ?=

ALL_CFLAGS := -std=c11 -Wall -Wextra -Iinclude $(CFLAGS) $(EXTRA_CFLAGS)

SRCS := $(wildcard src/*.c)
OBJS := $(SRCS:src/%.c=$(BUILD_DIR)/%.o)
HDRS := $(wildcard include/*.h)

.PHONY: all debug test test-debug install clean

all: crush

crush: $(OBJS)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $(OBJS) $(LDLIBS)

$(BUILD_DIR)/%.o: src/%.c $(HDRS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

debug:
	$(MAKE) --no-print-directory BUILD_DIR=build-debug \
		EXTRA_CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
		LDFLAGS="$(LDFLAGS) -fsanitize=address,undefined" \
		all

test: all
	CRUSH_BIN=$(CURDIR)/crush sh tests/run_tests.sh

test-debug: debug
	ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
		CRUSH_BIN=$(CURDIR)/crush sh tests/run_tests.sh

install: all
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 crush $(DESTDIR)$(PREFIX)/bin/crush

clean:
	rm -rf build build-debug crush
