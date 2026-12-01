# Adopting nocry-adbd in the nocry recovery and rescue systems

For the boards nocry runs on (Ingenic X2000E: MIPS32r5 little endian, hard float, FP-XX,
NaN-2008, glibc from Buildroot). Today the images carry Buildroot's `android-tools` adbd (4.2.2)
with one patch that adds a listener on 127.0.0.1:5554. This says what changes with nocry-adbd
living in the repository at `tools/adbd/`, and what does not. Other paths are those of
`tools/recovery-build/`.

## What stays as it is

- USB first (the Micro-USB socket): FunctionFS at `/dev/usb-ffs/adb`, the daemon writes its
  descriptors before the UDC is bound, interface class ff / subclass 42 / protocol 01.
- Loopback TCP on 5554. The daemon never listens on the network by itself: it listens only
  where its command line, or the listeners file named there, says.
- No authentication. `adb devices` shows the board as `device`.
- The USB serial number string is the gadget's (S30nocry-usb writes it), not the daemon's; the
  daemon's banner carries no product, model, serial number or host name.
- Runs as root, shell `/bin/sh`, output on stderr for the pipe into `/dev/kmsg` (every line
  starts with `nocry-adbd: ` and is written with one `write()`).

## What is different for someone using adb

- `adb shell CMD` returns CMD's exit status, and stdout and stderr arrive apart. A command runs
  without a terminal now, so its output has plain line ends; the old daemon ran everything in
  a pty and gave `\r\n`. `adb shell -t CMD` asks for a terminal.
- An interactive `adb shell` follows the window size, and is a login shell (`-sh`): it reads
  `/etc/profile`. Its directory is `$HOME` (what the daemon was started with; `/root` for root
  when HOME is not set).
- `adb push`/`pull`: sizes past 4 GiB, error messages that say what went wrong, runs of zeros
  written as holes, no half file left when a transfer breaks.
- `adb reboot [TARGET]` runs the command given with `--reboot-cmd`, with TARGET as `$1`.
  Without the option it prints that no command is configured.
- `adb forward tcp:N tcp:M` works (to the board's own loopback and unix sockets only).
- `adb root`, `remount`, `logcat`, `jdwp`, `backup` fail cleanly.
- Nothing listens on 127.0.0.1:5037 any more.

## Building it

No package and no configure step: like the other board programs, one compiler line in
`post-build.sh` with Buildroot's cross compiler,

    "$HOST_DIR/bin/mipsel-linux-gcc" -O2 -Wall -o "$T/usr/sbin/nocry-adbd" "$HERE/../adbd/src/"*.c
    "$HOST_DIR/bin/mipsel-linux-strip" "$T/usr/sbin/nocry-adbd"

or through its Makefile, which writes nothing into the source directory when `O` is elsewhere
(the tree may be mounted read-only):

    make -C /path/to/tools/adbd CC="$HOST_DIR/bin/mipsel-linux-gcc" STRIP="$HOST_DIR/bin/mipsel-linux-strip" O=/w/adbd-out
    install -m 755 /w/adbd-out/nocry-adbd "$T/usr/sbin/nocry-adbd"

(`build.sh` mounts `tools/recovery-build` into the container as `/nocry`; `tools/adbd` needs a
mount of its own, or the one mount moved up to `tools/`.) No library beyond libc; no
`-pthread`, no `-lcrypto`.

In `buildroot.defconfig` the three `BR2_PACKAGE_ANDROID_TOOLS...` lines go, and with them
`br-patches/android-tools/` (and `BR2_GLOBAL_PATCH_DIR`, if nothing else is left there). A
changed defconfig makes `build.sh` do a clean Buildroot build.

What was tried here, outside the container: both lines above with the toolchain of an existing
nocry build tree (Buildroot 2025.02.20, gcc 13.4.0), from a read-only copy of this directory.
No warning; 72 KB stripped (the old adbd: 207 KB), dynamically linked against glibc
(`/lib/ld-linux-mipsn8.so.1`), and

    $ readelf -h nocry-adbd | grep Flags
      Flags:  0x70001407, noreorder, pic, cpic, nan2008, o32, mips32r2
    $ readelf -A nocry-adbd | grep -E 'ISA|FP ABI'
    ISA: MIPS32r5
    FP ABI: Hard float (32-bit CPU, Any FPU)

the same flags as the adbd in the image today. A binary built this way passed this
directory's tests under `qemu-mipsel -cpu P5600` with the target's libraries. It has not been
built in the container and has not run on a board.

## S30nocry-usb

    -	# Android 4.2 adbd (root, not secure) also listens on 127.0.0.1:5037 and exits if it
    -	# can't bind; S40network brings lo up too late, so do it here.
    -	ifconfig lo 127.0.0.1 up
     	# adbd's stdout/stderr go to the kernel log (nocrymem ring, `fastboot oem dmesg`)
    -	( /usr/bin/adbd 2>&1 | while IFS= read -r l; do echo "adbd: $l" > /dev/kmsg; done; log "adbd exited" ) &
    +	( /usr/sbin/nocry-adbd --usb=/dev/usb-ffs/adb --tcp 127.0.0.1:5554 \
    +	      --listen-file /run/nocry-adbd.listen --reboot-cmd reboot 2>&1 \
    +	  | while IFS= read -r l; do echo "$l" > /dev/kmsg; done; log "adbd exited" ) &

- The `lo` work-around goes: the daemon binds nothing on 5037, and a listen address that is not
  there yet is tried again every second (127.0.0.1:5554 starts to listen within a second of
  S40network bringing `lo` up; USB does not wait for it).
- `--reboot-cmd` is yours to choose (`reboot`, or a script that looks at `$1` for `bootloader`,
  `recovery`, ...). Leave it out and `adb reboot` only prints a message.
- The wait for `/dev/usb-ffs/adb/ep1` before binding stays: the file appears once the
  descriptors and strings are written.
- Further down, `pidof adbd` becomes `pidof nocry-adbd` (it also counts the daemon's
  short-lived helper processes, which carry its name), and in `stop)`
  `start-stop-daemon -K -q -x /usr/sbin/nocry-adbd`.
- `refbd` has `sleep 2  # adbd re-opens its endpoints after the unbind`. nocry-adbd keeps ep0
  open across an unbind and needs no time; the sleep can go once part 4 of the hardware
  checklist has passed on a board.
- The log on the board: every USB line has the time since boot, as `dmesg` has, e.g.
  `nocry-adbd: usb: [12.345] ep0: descriptors written (105 bytes: full, high and super speed)`,
  `... ep0: strings written (32 bytes)`, `... ep1 (out) and ep2 (in) open in /dev/usb-ffs/adb`,
  then one line per event (`BIND`, `ENABLE`, `DISABLE`, `UNBIND`, `SUSPEND`, `RESUME`, `SETUP`
  with the request), and `ep1 (out): read failed: ...` / `ep2 (in): write failed: ...` /
  `an endpoint failed; starting over in a second` when a transfer fails. All of that is at the
  default verbosity; `-v` adds every stream, `-v -v` every message.

## adb over the network: the relay, or the daemon itself

Today `nocry-remote` starts `nocry-relay 5555 5554` when the owner turns adb over the network
on. That keeps working unchanged. The daemon can also do it itself, without a restart and
without touching USB adb: with `--listen-file /run/nocry-adbd.listen` as above,

    remote_adb on:   printf '0.0.0.0:5555\n[::]:5555\n' > /run/nocry-adbd.listen; killall -HUP nocry-adbd
    remote_adb off:  : > /run/nocry-adbd.listen; killall -HUP nocry-adbd

- On: the port listens within the same second. (An IPv6 listener takes IPv6 only, hence the
  two lines for what the relay did with one socket.)
- Off: the port closes **and the hosts connected through it are disconnected**, with their
  shells and transfers. With the relay, a connection made before the switch went on living
  until the relay was killed; here turning it off is what ends them. Hosts on USB and on
  127.0.0.1:5554 notice nothing.
- The file is read at the daemon's start too: keep it where a boot starts empty, or remove it
  before the daemon starts, so that a start never opens a port the owner did not ask for.
- What a host sees as the peer changes: through the relay every network host looked like
  127.0.0.1 in the daemon's log; directly, the log has its address.
- The control is a file and a signal on the board. Nothing of it can be reached from a network.

Whether the relay goes is yours to decide; the daemon needs neither.

## Tests in CI

    make -C tools/adbd O=/tmp/adbd-check check

No root, no network beyond the loopback interface, nothing written into the source tree. It
wants `cc`, `make` and `python3` (standard library). Without an `adb` client the tests with
the stock client are skipped, each with a line saying so, and the run passes: unit tests, the
fuzz run, the raw-protocol client and the USB transport on socket pairs do not need it. With
`adb` installed (any current platform-tools) the stock-client tests run too, against a server
of their own. One of those makes a sparse 4 GiB file under `$TMPDIR`; `NOCRY_ADBD_SKIP_BIG=1`
leaves it out.

## Before shipping

USB on a real board is the one thing that could not be tested here:
[usb-test.md](usb-test.md) is the checklist. The parts most worth the time are 1 (descriptors
and the first bind), 3 (the cable) and 4 (unbind and bind, where a role change shows).

## Licence

The directory is MIT with its own LICENSE and an SPDX line at the top of every source file,
which may be combined with the repository's GPL-2.0-or-later code. Should the directory take
the repository's licence instead, that is the LICENSE file and those first lines.
