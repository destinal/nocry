#!/bin/bash
# build-adbd.sh SRC OUT: the adb daemon for the ARM printers (ARMv7, static, musl) with zig as the cross-compiler.
#
# SRC is the daemon's directory in a checkout of the nocry repository (tools/adbd): nocry-adbd, a
# small adb daemon without authentication.  The firmware's own adbd will not do: its "adb shell"
# is a login prompt, and it runs away with the processor when there is no USB device port to
# serve.  Where it listens is said by whoever starts it (the launcher's service: --tcp
# 0.0.0.0:5555, on the emulator's private network).
set -e
SRC=${1:?the daemon directory, tools/adbd of the nocry repository}; OUT=${2:?the file to write}
zig cc -target arm-linux-musleabihf -mcpu=cortex_a7 -static -O2 -s -std=c11 -Wall -o "$OUT" "$SRC"/src/*.c
ls -la "$OUT"
