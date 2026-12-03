# nocry-adbd

A small adb daemon for embedded Linux boards: recovery systems, development images, emulated
machines. It speaks adb's protocol to the stock `adb` client over USB (the kernel's FunctionFS)
and over TCP, and gives a shell, file transfer and port forwards. About 3000 lines of C11 with no
dependency beyond libc; a static ARM binary is about 100 KB.

It was written from the protocol's public descriptions (listed at the end) and takes the place
of the adb daemon of android-tools 4.2.2 in the nocry recovery and rescue systems and in
nocry-vm's emulated printers. Everything it needs is in this directory.

## There is no authentication

**Whoever can reach this daemon is the user it runs as, usually root.** It never asks for a key
and never sends `AUTH`; a host's `CNXN` is answered at once. That is deliberate: it is a tool
for recovering and developing boards, where a key that can be lost is one more way to be locked
out.

What follows from it:

- Nothing listens on a network unless you say so. There is no default TCP port; USB (the
  board's Micro-USB socket) is served only with `--usb`.
- `--tcp 127.0.0.1:PORT` is reachable from the board itself only. `--tcp 0.0.0.0:PORT` gives a
  root shell to the whole network the board is on. Do that only on a network you trust (an
  emulator's private network, a bench), and never on the internet.
- A port forward (`adb forward`) reaches services on the board's loopback interface and its
  unix sockets, not other machines.

## Build

    make                                   # ./nocry-adbd with cc
    make CC=mipsel-linux-gcc STRIP=mipsel-linux-strip O=/some/dir
    make LDFLAGS=-static
    make check                             # the tests (see below)
    make install DESTDIR=... PREFIX=/usr   # to $(DESTDIR)$(PREFIX)/sbin/nocry-adbd

There is no configure step. `CC`, `CFLAGS`, `CPPFLAGS`, `LDFLAGS`, `STRIP` and the output
directory `O` can be given; with `O` elsewhere nothing is written into the source directory,
which may be read-only. glibc and musl both work. The Makefile is a convenience: the daemon is
`cc -O2 -Wall -o nocry-adbd src/*.c`, with any C11 compiler for Linux.

Cross-building with `zig cc` (0.17 was used; it brings musl for the target):

    # ARMv7 hard float, static
    make LDFLAGS=-static CC="zig cc -target arm-linux-musleabihf -mcpu=cortex_a7" CFLAGS="-O2 -s"

    # MIPS32r5 little endian, hard float, FP-XX, NaN-2008 (Ingenic X2000, XBurst2), static
    make LDFLAGS=-static CC="zig cc -target mipsel-linux-musleabihf -mcpu=mips32r5+nan2008+fpxx" CFLAGS="-O2 -s"

A kernel built for a NaN-2008 FPU does not start a legacy-NaN program, so check a MIPS build:

    readelf -h nocry-adbd | grep Flags     # must name nan2008:  noreorder, cpic, nan2008, o32, mips32r2
    readelf -A nocry-adbd | grep -E 'ISA|FP ABI'
                                           # ISA: MIPS32r5;  FP ABI: Hard float (32-bit CPU, Any FPU)   <- FP-XX

(`mips32r2` in the flags line is the ELF header's highest ISA level; the ABI flags carry the
real one.) A Buildroot toolchain configured for that processor needs nothing special.

`make DEFAULT_ARGS="--tcp 0.0.0.0:5555"` builds a daemon that runs with these options when it is
started with none, for systems whose start-up script cannot be changed. `nocry-adbd --version`
shows what a binary was built with. Such a binary listens on the network by itself: see above.

## Use

    nocry-adbd [options]              at least one of --usb, --tcp, --listen-file and --tty

| Option | Meaning |
|---|---|
| `--usb[=DIR]` | serve USB through the FunctionFS mounted at DIR (default `/dev/usb-ffs/adb`) |
| `--tcp ADDR:PORT` | listen there: `127.0.0.1:5554`, `0.0.0.0:5555`, `[::1]:5555`. Numeric addresses only. May be given up to 8 times |
| `--listen-file FILE` | more addresses to listen on, one `ADDR:PORT` a line; read at the start and again at SIGHUP (below) |
| `--tty DEV[,BAUD\|max][,checksum]` | serve a serial line, e.g. `/dev/ttyS3,921600,checksum` (below, and [docs/serial.md](docs/serial.md)). Up to 4 times |
| `--shell PATH` | the shell for `shell:` and `exec:` (default `/bin/sh`) |
| `--reboot-cmd CMD` | what `adb reboot [TARGET]` runs: `sh -c CMD` with TARGET as `$1`. Without it `adb reboot` prints that none is configured |
| `--prop NAME=VALUE` | a property for the connection banner, e.g. `ro.product.model=X` (`adb devices -l`). None by default |
| `--term NAME` | `TERM` for a shell with a terminal when the client names none (default `xterm`) |
| `-v`, `--verbose` | log every stream; twice: every message |
| `-q`, `--quiet` | log errors only |
| `--version`, `--help` | |

It stays in the foreground and logs to stderr, one line per `write()`; a supervisor or a pipe
takes it from there (`nocry-adbd ... 2>&1 | logger`, or into `/dev/kmsg`). SIGTERM ends it.

Examples:

    # a recovery system: USB, this machine, and a port the owner can open and close
    nocry-adbd --usb --tcp 127.0.0.1:5554 --listen-file /run/nocry-adbd.listen --reboot-cmd reboot

    # an emulated board on an emulator's private network
    nocry-adbd --tcp 0.0.0.0:5555

**USB.** The gadget is yours to set up (configfs: a `ffs.adb` function, FunctionFS mounted at
`/dev/usb-ffs/adb`); the vendor and product ids and the serial number string are the gadget's,
not the daemon's. Start the daemon, wait for `/dev/usb-ffs/adb/ep1` to appear, then bind the
UDC: the kernel refuses to bind a gadget whose FunctionFS function has no descriptors yet. The
daemon keeps `ep0` open for its whole life, so the gadget can be unbound and bound again (a
board that changes between device and host role, a script that re-binds) without restarting it.
The interface is class `ff`, subclass `42`, protocol `01`, which is what the stock client and
the usual Windows driver look for. Every USB line of the log carries the time since boot, e.g.
`nocry-adbd: usb: [12.345] ENABLE`: what was written to ep0, each event, the endpoints opened
and closed, and a read or write that failed.

**Opening and closing a port while it runs.** With `--listen-file FILE` the daemon listens, beside
its `--tcp` addresses, on every `ADDR:PORT` line of FILE (`#` starts a comment; no file means no
line). It reads the file at the start and again at every SIGHUP:

    echo 0.0.0.0:5555 > /run/nocry-adbd.listen && killall -HUP nocry-adbd     # adb over the network: on
    : > /run/nocry-adbd.listen && killall -HUP nocry-adbd                     # off

An address that is no longer in the file stops listening, and the hosts that came in through it
are disconnected with everything they were running. USB, the `--tcp` listeners and their hosts
are not touched. The control is the file and the signal, both local; nothing about it is
reachable from a network. (`killall` is safe here: the daemon's helper processes carry its name
but ignore SIGHUP.)

**TCP.** An address that is not there yet (the loopback interface before it is up, an address
of an interface that comes later, a port still in use) is tried again every second; the daemon
does not give up, and other listeners work meanwhile. Up to 16 hosts at a time.

**Serial line.** `--tty /dev/ttyS3` serves adb on a UART: for a board with no network and no
USB device port in reach. The protocol is adb's own, with nothing added (payloads up to 16 KiB there). The daemon sets the
line raw itself and **speaks first** (its CNXN, repeated every two seconds until a host
answers; a host must not write before); a host starts over by sending CNXN again, at any time;
what is not a message is passed over, and a session that cannot be followed is ended by the
daemon saying CNXN again, while the line stays open. `,checksum` makes every payload carry
one, for real cables. The kernel's console and a line a getty has are refused. What a host has
to do is in [docs/serial.md](docs/serial.md).

**Shell.** Runs as the daemon's user. `HOME` is kept if set (else `/root` for root where that
exists, else `/`) and is the working directory; `PATH` is kept if set; `SHELL` is the shell;
`TERM` is the client's, or `--term` with a terminal and `dumb` without. An interactive shell is
a login shell (`-sh`), so it reads the system's profile. With a terminal the command is the
session leader with the pty as its controlling terminal: Ctrl+C, Ctrl+Z and job control work.
No descriptor of the daemon reaches a command. When a host goes away, what it ran is hung up
(SIGHUP). Children are reaped.

**Privacy.** By default nothing that identifies a board leaves the daemon: the banner is
`device::nocry.instance=...;features=...` with no product, model, serial number or host name.
The instance is 32 random hex digits made at each start of the daemon, the same on all its
transports (so a host that reaches it two ways can tell it is one daemon) and gone at the next
start. `--prop` adds what you choose.

**Pushed files.** A file is written under another name beside its place (`.NAME.XXXXXX`) and
moved there when all of it has come: a transfer that breaks leaves what was there before, and
never half a file under the real name.

## What it implements

| | | |
|---|---|---|
| Transport | `CNXN`, `OPEN`, `OKAY`, `WRTE`, `CLSE` | up to 64 streams per host, one unacknowledged `WRTE` per stream and direction, as the protocol asks |
| | protocol version | 0x01000001 (no checksums) with current clients; 0x01000000 with checksums, both ways, for older ones |
| | payload | up to 1 MiB, what current clients offer; 4096 for clients of 2013 |
| | `AUTH`, `STLS` | never sent; ignored when received |
| | `SYNC` | ignored (obsolete) |
| USB | FunctionFS | full, high and super speed descriptors (v2 format; falls back to v2 without super speed, then to the first format, on kernels that refuse); events BIND, UNBIND, ENABLE, DISABLE, SETUP (refused), SUSPEND, RESUME |
| TCP | | up to 8 listen addresses, IPv4 and IPv6, fixed (`--tcp`) or from a file read again at SIGHUP |
| `shell:` | interactive | with a pty |
| | `shell:CMD` | without a pty: stdout and stderr together, no exit status (that is the service) |
| | `shell,raw:` `shell,pty:` | as asked |
| Shell protocol | `shell,v2,...` (feature `shell_v2`) | stdout and stderr apart, exit status (128+N for a signal), stdin and its end, window size changes, `TERM=` |
| `exec:CMD` | | stdin and stdout only, binary clean; the command's stderr goes to the daemon's log |
| `sync:` | `STAT` `LIST` `SEND` `RECV` `QUIT` | directories are made as needed; mode and time are set; a symbolic link is sent as one; runs of zeros become holes; a transfer that fails or loses its host leaves no half file |
| | `STA2` `LST2` (feature `stat_v2`), `LIS2` (`ls_v2`) | 64-bit sizes and times; error numbers as on the wire, whatever the machine's are |
| | `SND2` `RCV2` (`sendrecv_v2`) | without compression: a request for brotli, lz4 or zstd is answered with `FAIL`, and none of them is advertised |
| `reboot:` | | the configured command; else a message |
| Forwards | `tcp:PORT`, `localabstract:NAME`, `localreserved:NAME`, `localfilesystem:PATH` | to this machine only (`tcp:PORT:HOST` is refused) |
| Anything else | | the `OPEN` is refused with `CLSE`, and logged |

The features advertised are exactly these: `shell_v2`, `stat_v2`, `ls_v2`, `fixed_push_mkdir`,
`fixed_push_symlink_timestamp`, `sendrecv_v2`.

Not there, on purpose: authentication, TLS, `jdwp`, `logcat` and the Android services (`cmd`,
`abb`, `track-app`, `framebuffer:`), `root`/`unroot`, `remount`, `backup`/`restore`, reverse
forwards, `tcpip:`/`usb:`, compression, delayed acknowledgement, Windows OS descriptors (the
gadget's configfs can supply those).

Limits, all fixed: 64 streams per host, 16 TCP hosts, 1 MiB per message, 4 MiB of queued output
per host before the daemon stops reading from that host and from its services. When a host
closes a stream whose last write the service has not taken yet, the service gets 10 seconds to
take it; then the stream is closed and the command hung up.

A malformed header, a payload longer than agreed, a wrong checksum (where checksums are used),
or a second `WRTE` before the first was acknowledged closes that host's connection, as the
protocol says; over USB the daemon drops transfers until one is a message header again.
Messages for streams that do not exist are ignored.

## Tests

    make check

runs, without root and without any network but the loopback interface:

- `tests/unit.c`, `tests/fuzz.c` - built as `test-unit` and `test-fuzz`:
  framing, checksums, the stream table, sync's encodings, the window size text,
  the USB descriptor blobs byte for byte, and a connection fed by hand with services replaced
  by socket pairs (negotiation with old and new hosts, flow control, every way a host can be
  wrong).
  The fuzz run: some thousand connections fed sound, slightly wrong and random messages cut at
  random places. Deterministic; `FUZZ_SEED` and `FUZZ_ROUNDS` change it. For more, build it with
  a sanitizer: `make clean check CFLAGS="-O1 -g -fsanitize=address,undefined"`.
- `tests/test_stock.py` - the daemon on a loopback port and the **stock adb client** of the
  machine: device state, shells with and without the shell protocol, exit status, stderr, a
  terminal with a window that changes size, Ctrl+C and job control, stdin, push and pull of
  files and trees (names with spaces, commas, quotes, non-ASCII; modes, times, a symbolic
  link), a sparse file larger than 4 GiB, errors, clients killed in the middle, two adb servers
  at once, a daemon restart, reboot, forwards, services that are not there.
- `tests/test_raw.py` - a client that speaks the protocol itself: a host of 2013 (version
  0x01000000, 4096-byte payloads, checksums), bad headers, hosts that vanish, stream and host
  limits, a host that never reads, the corners of sync and of the shell protocol; and how the
  daemon starts (nothing without options, a listen address that is not there yet, a port
  opened and closed through the listeners file).
- `tests/test_tty.py` - the serial transport with a pseudo terminal as the cable: see
  [docs/serial.md](docs/serial.md).
- `tests/test_usb.py` - the USB transport with socket pairs in the place of FunctionFS' three
  files (`--usb-fds`, an option for this): the exact descriptors, each event, unbind and bind,
  a cable pulled in the middle of a message, garbage, a failing endpoint.

The adb client is used with a server of its own (its own port and home directory, USB and the
search for emulators switched off), so an adb server you have running is not touched. Without
an `adb` in the PATH the tests of `test_stock.py` are skipped, each with a line that says so,
and the run still passes: the raw client covers the protocol, the shells, the file service and
the limits by itself. The tests need `python3` (standard library only). `TMPDIR` chooses where the files go;
`NOCRY_ADBD_SKIP_BIG=1` leaves out the 4 GiB file; `NOCRY_ADBD=/path/to/wrapper` tests another
binary (a cross build under `qemu-arm` or `qemu-mipsel`, for instance).

**Not tested here: USB on hardware.** FunctionFS itself needs a gadget controller. The checklist
for a board is in [docs/usb-test.md](docs/usb-test.md).

## Documents

- [docs/serial.md](docs/serial.md) - adb over a serial line: what a host has to do
- [docs/usb-test.md](docs/usb-test.md) - testing the USB transport on a real board
- [docs/adopting-nocry.md](docs/adopting-nocry.md) - for the nocry recovery system (Buildroot, MIPS, USB)
- [docs/adopting-nocry-vm.md](docs/adopting-nocry-vm.md) - for nocry-vm's emulated printers (ARM and MIPS, TCP)
- `notes/` - the patch and build script nocry-vm has taken in, and what the directory expects of its place

## Sources

No code was taken from AOSP's adb or from android-tools. The wire formats come from these
public documents of the Android Open Source Project (`platform/packages/modules/adb`):

- `docs/dev/protocol.md` (formerly `protocol.txt`) - messages, streams, flow control
- `docs/dev/sync.md` (formerly `SYNC.TXT`) - the file service
- `docs/dev/services.md` (formerly `SERVICES.TXT`) - service names
- the comments and constants of `shell_protocol.h` - the shell protocol's packet ids
- the structure layouts and request names of `file_sync_protocol.h` - the second version of the
  file service

and, for FunctionFS, from the Linux kernel's `include/uapi/linux/usb/functionfs.h`, whose
comments describe the descriptor blobs and the events. Where the documents are silent (the
protocol version without checksums, how arguments of `shell,...:` are written, what `exec:`
does with stderr) the behaviour was settled by testing against the stock client, version
1.0.41 (android-tools 37.0.0).

## Licence

MIT for this directory, see [LICENSE](LICENSE); every source file says so in its first line.

This code was written with AI assistance (Claude), directed and reviewed by the project's
maintainer.
