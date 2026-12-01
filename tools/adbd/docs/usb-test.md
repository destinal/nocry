# Testing the USB transport on a board

The USB side of nocry-adbd has been tested with socket pairs in the place of FunctionFS' files
(`tests/test_usb.py`): the descriptor blobs, the reaction to each event, the framing on the two
endpoints. It has **not** run against a kernel's FunctionFS or a USB host. This is the list for
whoever has a board with a device controller. Each item says what to do and what should be
seen.

**The log is the instrument.** At its default verbosity the daemon writes one line for the
descriptors and one for the strings it writes to ep0, one when the endpoints are open, one for
every ep0 event, and one for a read or write on an endpoint that fails, each with the time since
boot in the kernel log's form:

    nocry-adbd: usb: [12.301] ep0: descriptors written (105 bytes: full, high and super speed)
    nocry-adbd: usb: [12.301] ep0: strings written (32 bytes)
    nocry-adbd: usb: [12.302] ep1 (out) and ep2 (in) open in /dev/usb-ffs/adb; waiting for the host
    nocry-adbd: usb: [14.870] BIND
    nocry-adbd: usb: [15.120] ENABLE
    nocry-adbd: usb: [61.004] DISABLE
    nocry-adbd: usb: [61.004] UNBIND

A transfer that fails while the interface is enabled adds `ep1 (out): read failed: REASON` or
`ep2 (in): write failed: REASON` and `an endpoint failed; starting over in a second`. (At
DISABLE and UNBIND the daemon stops its two endpoint processes itself; that is not an error
and logs none.) Read it beside `dmesg`: both count from boot. `-v` adds a line for every stream and
the helper processes started at each ENABLE; `-v -v` every adb message (a lot; for a short
experiment).

Set-up assumed: a configfs gadget with a `ffs.adb` function, FunctionFS mounted at
`/dev/usb-ffs/adb`, the daemon started as `nocry-adbd --usb` before the UDC is bound, a
computer with a current `adb` on the other end of the Micro-USB cable. Where a serial number
shows up below it is the gadget's string, e.g. `112233CC001234`.

## 1. Descriptors and binding

- [ ] Start the daemon with the gadget unbound. Log: the three lines above (descriptors,
      strings, endpoints open). `/dev/usb-ffs/adb/ep1` and `ep2` exist.
      If the log says ep0 did not take the descriptors, note the error and the kernel version:
      the daemon offers the v2 format with SuperSpeed, then v2 without, then the first format.
- [ ] Bind the UDC. Log: `BIND`, and with the cable in, `ENABLE`.
- [ ] On the computer, `lsusb -v -d VID:PID`: one interface with class 255, subclass 66,
      protocol 1, `iInterface ... ADB Interface`, two bulk endpoints (OUT then IN), packet size
      512 at high speed (64 at full speed, 1024 at SuperSpeed).
- [ ] `adb devices`: the board, state `device`, with the gadget's serial number string (the
      daemon has none of its own). No `unauthorized`, no prompt for a key.
- [ ] Windows (optional): the interface appears as an ADB interface with the usual driver.
- [ ] Start the daemon when the FunctionFS is not mounted yet: it logs once and tries every
      second; mount it, and the descriptors are written without a restart.

## 2. Use

- [ ] `adb shell` (interactive): prompt, `stty size` equals the window, resize the window and
      it follows, Ctrl+C stops `sleep 100`, `exit 3` gives `echo $?` 3 on the computer.
- [ ] `adb shell 'echo out; echo err >&2; exit 7'`: stdout and stderr apart, status 7.
- [ ] `adb push` of a file of some hundred MiB and `adb pull` of it back; checksums equal.
      Note the speeds. Sizes worth trying because of USB packet boundaries: a file of exactly
      512 bytes, 4096, 65536, 1048576 (payloads that are multiples of the packet size end
      without a short packet; the host adds a zero-length packet for some).
- [ ] `adb push` of a directory tree, `adb pull` of it; `adb ls`.
- [ ] `adb exec-out cat /proc/version`, `adb reboot` (with `--reboot-cmd`).
- [ ] Two things at once: a long `adb pull` while typing in an `adb shell`.
- [ ] With `--tcp 127.0.0.1:5554` as well: USB and a local TCP client at the same time.
- [ ] With `--listen-file`: a port opened and closed by SIGHUP while a transfer runs over USB;
      the transfer is not disturbed.

## 3. The cable and the bus

- [ ] Pull the cable during a large `adb push`. Log: `DISABLE`, the connection closed; on
      the board no `nocry-adbd` child is left but the daemon (`ps`), the half file is gone.
      Plug in again: `ENABLE`, `adb devices` shows the board, a new push works.
- [ ] Pull the cable during an interactive shell running `top`: `top` and the shell end.
- [ ] `adb kill-server` on the computer, then `adb devices`: connects again (the daemon treats
      the new `CNXN` as a new start and closes the old streams).
- [ ] Suspend the computer with a shell open and wake it: `SUSPEND` / `RESUME` (or
      DISABLE / ENABLE, depending on the host); adb works after.
- [ ] `adb shell` left open and idle for an hour: still answers.

## 4. Unbind and bind (the part the old daemon was bad at)

- [ ] `echo "" > UDC`, wait, `echo $udc > UDC`. Log: `DISABLE` (if it was connected),
      `UNBIND`, then `BIND`, `ENABLE`. The daemon's process id is the same as before, ep0 was
      not reopened (no second `descriptors written`, no `closed`), no `read failed` or `write
      failed` follows the ENABLE, `adb devices` shows the board. Ten times in a row.
- [ ] The same while a transfer runs.
- [ ] Bind immediately after unbinding, with no pause: it works. (The old daemon reopened
      its endpoints after an unbind and the gadget could not be bound until it had.)
- [ ] A board that changes role: switch the port to host mode and back to device mode
      (`UNBIND`, later `BIND`, `ENABLE`). adb returns without touching the daemon. This is the
      case to look at most closely: note the lines between UNBIND and the first adb command
      that works, and the kernel's lines of the same seconds.
- [ ] `umount /dev/usb-ffs/adb` while the daemon runs is refused (busy): the daemon holds
      ep0. To take the function away, stop the daemon first (see 6).

**What to look at if unbind/bind does not come back:** the daemon keeps the two endpoint files
open across UNBIND and starts its two helper processes anew at every ENABLE. If a kernel wants
the endpoint files reopened after a re-bind, reads would fail right after ENABLE and the log
would show `ep1 (out): read failed: ...` and `an endpoint failed; starting over in a second`
again and again; report the kernel version and that log. (The place is `handle_event()` in
`src/usb.c`: an UNBIND that closes everything and opens it again is a few lines.)

## 5. Control requests

- [ ] `lsusb -v` and plugging into different hosts send standard requests the kernel answers.
      Should a host send a class or vendor request to the interface, the log shows `SETUP`
      with the request's fields and `refused`: it is stalled, nothing else changes.

## 6. Kill and restart

- [ ] Kill the daemon while the gadget is bound: closing ep0 takes the function away, and the
      kernel unbinds the gadget (the other functions go with it, as with any FunctionFS
      daemon). The start-up script's order then applies again: daemon first, bind second.

## What to send back

Kernel version and UDC driver, the daemon's log (default verbosity is enough; `-v` if a stream
misbehaved) with the kernel's log of the same time for anything that did not match, and
for transfers the speeds in both directions.
