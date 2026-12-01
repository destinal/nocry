# Adopting nocry-adbd in nocry-vm's emulated printers

nocry-vm puts an adb daemon on the ARM printers (the Allwinner T113 boards: Hi, K2, K3, ...)
when a printer is made with `adb=PATH`, PATH being a built daemon: as `/usr/bin/nocry-adbd`
behind a procd service on the eMMC boards, and from a USB stick's `auto_exec.sh` as
`/tmp/nocry-adbd` on the K3. Both start it **without arguments** and expect it to listen on TCP
5555 of the USB network adapter, which the emulator forwards to the printer's `adb_port`. The
MIPS printers (Nebula Pad, K1) and the SV08 have no adb entry in `boards.json` and do not use
the daemon.

The daemon is built from this directory, `tools/adbd` of the nocry repository. It listens
nowhere unless told, so one of two things is needed.

## Without changing the launcher

Build the daemon with its options compiled in, and give that file to `create`:

    make -C NOCRY/tools/adbd O=OUT LDFLAGS=-static CFLAGS="-O2 -s" \
         CC="zig cc -target arm-linux-musleabihf -mcpu=cortex_a7" DEFAULT_ARGS="--tcp 0.0.0.0:5555"
    nocry-vm create "NAME" hi shell=on adb=OUT/nocry-adbd

This is what was tried (below). `nocry-adbd --version` on such a binary prints
`without arguments: --tcp 0.0.0.0:5555`.

## With the launcher saying where to listen (better)

`notes/nocry-vm-launcher.patch`, against nocry-vm's `main`, not applied anywhere:

- `host/core/src/allwinner.rs`, `ADB_SERVICE`: `procd_set_param command /usr/bin/nocry-adbd --tcp 0.0.0.0:5555`
- `host/core/src/nand.rs`, `AUTO_EXEC`: `/tmp/nocry-adbd --tcp 0.0.0.0:5555`
- `tools/hi-image.py`, its copy of the service: the same
- `tools/hi/build-adbd.sh SRC OUT`: SRC becomes `tools/adbd` of a nocry checkout and the script
  one `zig cc` line (also here as `notes/nocry-vm-build-adbd.sh`); the edits of the android-tools
  source go. zig is the only tool it needs, on Linux, macOS and Windows alike.

A daemon built without `DEFAULT_ARGS` then works, and one built with them still does. Printers
made earlier keep the daemon they were made with; the old daemon looks at no argument but a
first one of `recovery`, so the changed service line does not break a printer whose disk
still has it (from reading its `main()`, not from a trial).

Not in the patch, worth a look in `host/core/src/adb.rs`: the launcher's own client offers a
payload of 4096 bytes. The daemon takes up to 1 MiB; through the emulated USB network adapter
each message costs a round trip, and a 20 MiB push took 66 s with the launcher's client and 9 s
with the stock one, which uses large payloads. The client's `shell:` service has no exit
status; `shell,v2,raw:` has (README, "What it implements").

## What was seen in an emulated printer

A Hi made with `create "adbd test Hi" hi shell=on adb=...` (the `DEFAULT_ARGS` build, static,
about 100 KB), started with `nocry-vm start` and shown with `nocry-vm-gui --view`, then deleted:

- the service starts the daemon; the stock client (1.0.41) connects on the forwarded port at
  about 20 s of uptime; `adb devices`: `device`
- `adb shell 'exit 7'`: status 7; stdout and stderr apart; `id`: root; `TERM` is the client's
- interactive shell: `stty size` is the window's and follows a resize; Ctrl+C stops `sleep`;
  `top` draws and leaves with `q`; `exit 5` gives status 5
- push and pull of a 20 MiB file and of a tree (names with spaces and non-ASCII): md5 equal
  on both sides; `adb ls`; a pull of a missing file fails with the reason
- the launcher's own client (`nocry-vm adb`, `ls`, `mkdir`, `push`, `pull`, `mv`, `rm`):
  all work; it speaks protocol version 0x01000000 with 4096-byte payloads and checksums
- printer stopped and started again: the client reconnects, a file written before is there
- no zombies, the daemon at about 0.5 MB resident
