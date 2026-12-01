# nocry-adbd in nocry-vm's emulated printers

nocry-vm puts nocry-adbd on a printer made with `adb=PATH`, PATH being a built daemon. Since
2026-12 that covers both families:

| Printers | Built with | Installed as | Started by |
| --- | --- | --- | --- |
| ARM (Allwinner T113: Hi, K2, K3, ...) | `tools/hi/build-adbd.sh OUT` | `/usr/bin/nocry-adbd` (eMMC boards), `/tmp/nocry-adbd` from a USB stick's `auto_exec.sh` (K3) | a procd service / the stick's script |
| MIPS (Ingenic X2000E: Nebula Pad as Ender-3 V3 KE and CR-10 SE; K1, K1 Max, K1C) | `tools/hi/build-adbd.sh --mips OUT` | `/usr/bin/nocry-adbd` in the ext4 overlay (`rootfs_data`) | `/etc/init.d/S09nocry_adbd` (BusyBox, `start-stop-daemon`) |

Every start line passes `--tcp 0.0.0.0:5555`, on the emulator's private network; the emulator
forwards the printer's port 5555 to the host (ARM: through the USB network adapter; MIPS: on
the printer's own network). The firmware's own `/usr/bin/adbd` on the MIPS printers is left
alone. The K1C's CFS-C line has no adb: its system is in the kernel's initramfs. The SV08 has
none either.

Paths above are nocry-vm's. The daemon's source is this directory, `tools/adbd` of the nocry
repository; `build-adbd.sh` takes it from `../nocry/tools/adbd` beside nocry-vm by default and
writes nothing into it.

## The build

`build-adbd.sh` is one `zig cc` line (zig brings musl and is the only tool needed, on Linux,
macOS and Windows alike): static, musl, `-O2 -s -std=c11`, for `arm-linux-musleabihf`
(`cortex_a7`) or `mipsel-linux-musleabihf` (`mips32r5+nan2008+fpxx`). The Ingenic kernels refuse
a legacy-NaN program; the script checks the MIPS build's flags with readelf
(`0x70001405`: nan2008, MIPS32r5, FP-XX).

It also compiles in `DEFAULT_ARGS="--tcp 0.0.0.0:5555"`, so a printer made before the service
passed the option (one whose service starts the daemon without arguments) works too when the
new daemon is put there. `nocry-adbd --version` on such a build prints
`without arguments: --tcp 0.0.0.0:5555`. The same with make:

    make -C NOCRY/tools/adbd O=OUT LDFLAGS=-static CC=arm-linux-musleabihf-gcc \
         DEFAULT_ARGS="--tcp 0.0.0.0:5555"

`make check` under such a build: the test that expects "nothing to serve" without arguments
skips that part when `--version` names a default, and the test of a busy address accepts both
glibc's "Address already in use" and musl's "Address in use".

`notes/nocry-vm-launcher.patch` and `notes/nocry-vm-build-adbd.sh` are what was proposed
before; nocry-vm has taken both in (its `9c3bc3f` and earlier). They stay as the record.

## The launcher's client

nocry-vm's own client (`host/core/src/adb.rs`, `adbfiles.rs`) offers protocol 0x01000001 with
1 MiB payloads to nocry-adbd, uses `shell,v2` for exit statuses and `stat_v2`/`ls_v2` for
listings. The android-tools 4.2.2 daemon of printers made earlier gets 0x01000000 and 4096
bytes, as before.

## What was seen in emulated printers

ARM: a Hi made with `create "adbd test Hi" hi shell=on adb=...` (the `DEFAULT_ARGS` build,
static, about 100 KB), started with `nocry-vm start` and shown with `nocry-vm-gui --view`:

- the service starts the daemon; the stock client (1.0.41) connects on the forwarded port at
  about 20 s of uptime; `adb devices`: `device`
- `adb shell 'exit 7'`: status 7; stdout and stderr apart; `id`: root; `TERM` is the client's
- interactive shell: `stty size` is the window's and follows a resize; Ctrl+C stops `sleep`;
  `top` draws and leaves with `q`; `exit 5` gives status 5
- push and pull of a 20 MiB file and of a tree (names with spaces and non-ASCII): md5 equal
  on both sides; `adb ls`; a pull of a missing file fails with the reason
- the launcher's own client (`nocry-vm adb`, `ls`, `mkdir`, `push`, `pull`, `mv`, `rm`): all work
- printer stopped and started again: the client reconnects, a file written before is there
- no zombies, the daemon at about 0.5 MB resident

MIPS (KE, CR-10 SE, K1 family): shell with exit status and Ctrl+C, push and pull with equal
SHA-256, restart and reconnect. This directory's tests under `qemu-mipsel` with that build: 51
of 53 before the two tests above were made tolerant of it; the two failures came from the
build (musl, `DEFAULT_ARGS`), not from MIPS.
