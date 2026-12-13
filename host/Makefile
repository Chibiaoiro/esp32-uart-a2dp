# uartrelay - host-side Opus relay for esp32-uart-a2dp-bridge
#
#   make                     build ./uartrelay for the host
#   make install             install to $(PREFIX)/bin (default /usr/bin)
#   make clean
#
# Cross-compiling for an OpenWrt router (static aarch64 example):
#   make CC="zig cc -target aarch64-linux-musl" \
#        OPUS_CFLAGS="-I/path/to/opus/include" \
#        OPUS_LIBS="/path/to/opus/lib/libopus.a -lm"

CC          ?= cc
PREFIX      ?= /usr

CFLAGS      ?= -O2 -g
CFLAGS      += -std=gnu11 -Wall -Wextra -pthread
CFLAGS      += $(OPUS_CFLAGS)

# libopus headers live in /usr/include/opus on Debian/Ubuntu and in
# /usr/include on most musl toolchains; pkg-config knows where.
OPUS_CFLAGS ?= $(shell pkg-config --cflags opus 2>/dev/null || echo -I/usr/include/opus)
OPUS_LIBS   ?= $(shell pkg-config --libs opus 2>/dev/null || echo -lopus)

LDLIBS      += $(OPUS_LIBS) -lm -pthread

all: uartrelay

uartrelay: uartrelay.c align.h
	$(CC) $(CFLAGS) -o $@ uartrelay.c $(LDFLAGS) $(LDLIBS)

install: uartrelay
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 0755 uartrelay $(DESTDIR)$(PREFIX)/bin/uartrelay

test: test_align.c align.h
	$(CC) -O2 -Wall -Wextra -o test_align test_align.c && ./test_align

clean:
	rm -f uartrelay test_align

.PHONY: all install clean test
