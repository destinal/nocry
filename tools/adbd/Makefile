# nocry-adbd - a small adb daemon.  No configure step; everything is a variable:
#
#   make                                   the daemon, ./nocry-adbd
#   make CC=mipsel-linux-gcc STRIP=mipsel-linux-strip O=/some/dir
#                                          cross-built and stripped, into /some/dir
#   make LDFLAGS=-static                   a static binary
#   make DEFAULT_ARGS="--tcp 0.0.0.0:5555" options used when started without any (see README.md)
#   make check                             the tests: no root, no network, adb client optional
#   make install DESTDIR=... PREFIX=/usr   to $(DESTDIR)$(PREFIX)/sbin
#
# Nothing is written into the source directory when O names another one (it may be read-only);
# the tests keep their files under $TMPDIR.
CC ?= cc
CFLAGS ?= -O2
STRIP ?=
PYTHON ?= python3
PREFIX ?= /usr
O ?= .
WARN = -std=c11 -Wall -Wextra -Wshadow -Wstrict-prototypes -Wmissing-prototypes

S := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
LIB = $(S)src/conn.c $(S)src/packet.c $(S)src/services.c $(S)src/shell.c $(S)src/sync.c $(S)src/tcp.c $(S)src/tty.c $(S)src/usb.c $(S)src/util.c
SRC = $(S)src/main.c $(LIB)
HDR = $(S)src/adbd.h
DEFS = $(if $(DEFAULT_ARGS),-DDEFAULT_ARGS='"$(DEFAULT_ARGS)"')

all: $(O)/nocry-adbd

$(O)/nocry-adbd: $(SRC) $(HDR)
	@mkdir -p $(O)
	$(CC) $(WARN) $(CFLAGS) $(CPPFLAGS) $(DEFS) -o $@ $(SRC) $(LDFLAGS)
	$(if $(STRIP),$(STRIP) $@)

$(O)/test-unit: $(S)tests/unit.c $(LIB) $(HDR)
	@mkdir -p $(O)
	$(CC) $(WARN) $(CFLAGS) $(CPPFLAGS) -I$(S)src -o $@ $(S)tests/unit.c $(LIB) $(LDFLAGS)

$(O)/test-fuzz: $(S)tests/fuzz.c $(LIB) $(HDR)
	@mkdir -p $(O)
	$(CC) $(WARN) $(CFLAGS) $(CPPFLAGS) -I$(S)src -o $@ $(S)tests/fuzz.c $(LIB) $(LDFLAGS)

check: $(O)/nocry-adbd $(O)/test-unit $(O)/test-fuzz
	$(O)/test-unit
	$(O)/test-fuzz
	NOCRY_ADBD=$(abspath $(O)/nocry-adbd) PYTHONDONTWRITEBYTECODE=1 $(PYTHON) -B $(S)tests/run.py

install: $(O)/nocry-adbd
	install -D -m 0755 $(O)/nocry-adbd $(DESTDIR)$(PREFIX)/sbin/nocry-adbd

clean:
	rm -f $(O)/nocry-adbd $(O)/test-unit $(O)/test-fuzz

.PHONY: all check install clean
