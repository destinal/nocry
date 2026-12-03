# adb over a serial line (`--tty`)

For a board with no network and no USB device port in reach: board bring-up, a printer that
has no network until Wi-Fi is joined on its screen, a test that breaks the network. The line is
a UART of the board; on the other end a USB-serial cable, or an emulator's socket.

    nocry-adbd --tty /dev/ttyS3                    # the speed the line has, no checksums
    nocry-adbd --tty /dev/ttyS3,921600,checksum    # a real cable: a speed, and checksums
    nocry-adbd --tty /dev/ttyS3,max                # the fastest speed the driver takes
    nocry-adbd --tty /dev/ttyS3 --tcp 0.0.0.0:5555 # the line and the network at once

The protocol on the line is adb's own, unchanged: the same messages, the same services
(shell with a terminal and window size, exit statuses, sync, forwards), payloads up to 16 KiB
(the daemon offers and takes no more on a line: larger messages overran the receive buffers of
some boards' UART drivers, and one lost byte costs a whole message), and no checksums with a host of protocol version 0x01000001 or later. There is no extra framing.
Up to four lines; each is one host's connection, independent of the others and of TCP and USB.

## What a host has to do

A serial line never closes and can carry what is not a message. Four rules cover that.

1. **Do not write before the daemon has.** The daemon opens the line, sets it raw, and sends
   its CNXN unasked: version, largest payload (16 KiB) and the banner. It repeats that every two
   seconds until a host answers. Wait for it, then send your own CNXN. (On some of these boards'
   kernels, input that arrives on a UART nobody has open crashes the kernel. The daemon never
   closes the line again while the line works.)
2. **The daemon answers your CNXN with CNXN, as on every transport.** An announcement may
   cross your CNXN on the way, so you may see two CNXN in a row: the last one is the answer,
   and both say the same.
3. **To start over, send CNXN again, at any time.** Everything of the old session is closed
   (commands are hung up, transfers stop) and a new one begins. There is no other way to hang
   up, and no need for one.
4. **A CNXN from the daemon in the middle of a session means the session is over**, and the
   daemon is waiting for your CNXN. It does that when it could not follow what came: a header
   that is none, a payload whose checksum is wrong, a message that stopped half way for three
   seconds, or because it was restarted (then the instance in the banner is a new one).

What the daemon does with what is not a message: before a session it passes over everything, a
byte at a time, until a host's CNXN header is there (the kernel's console noise, the tail of a
message whose start was missed). Nothing else is acted on without a session.

## Checksums

An emulated UART loses nothing, and there the fast path is right: no checksums. A real cable can
drop bytes. With `,checksum` the daemon answers with protocol version 0x01000000, in which
every payload carries adb's checksum (the sum of its bytes): the daemon checks the host's and
the host should check the daemon's. A wrong one ends the session (rule 4) and nothing of the
damaged message is acted on. adb has no retransmission; the host starts over and repeats what
it was doing. A push is written under another name and only moved into place when all of it has
come, so a transfer that breaks leaves what was there before.

## Which line

- Never the kernel's console: `--tty` refuses a line named in `/proc/cmdline` (`console=`) or
  in `/sys/class/tty/console/active`, at the start and again each time it opens the line.
- Not a line another process has open (a getty, a shell): the daemon logs which process it is
  and tries again every second, so it takes the line once it is free.
- A line that does not exist yet is waited for the same way.
- The daemon's own parent may hold the line open, and should where the daemon can be restarted:
  a daemon that ends closes the line, the host does not learn of it, and its next bytes arrive on
  a UART nobody has open (rule 1). A service loop that keeps the line open avoids that:
  `exec 3<>/dev/ttyS3; while :; do nocry-adbd --tty /dev/ttyS3; sleep 1; done`. The new daemon
  announces itself, with a new instance, and the host starts over (rule 4).

The line is set up with termios by the daemon itself (no `stty` needed): raw, 8 data bits, no
parity, one stop bit, no flow control (neither RTS/CTS nor XON/XOFF), modem lines ignored and
left as they are when the daemon ends.

## One daemon, two ways in

The banner of every transport starts with `nocry.instance=` and 32 hex digits, made at the
daemon's start and the same on all its transports. A host that holds the line and then reaches
a TCP port can compare: the same instance is the same daemon, so the faster link can carry the
large transfers, with the line as the fallback. The connections are independent: one that ends
or breaks off, a transfer with it, does nothing to the other.

## Speed

Large reads and writes straight on the line's descriptor, each message in one `write()`, no
relay process, no pacing. Over a pseudo terminal on a PC the tests move about 17 MiB/s each
way; on a board the UART and its driver set the pace (115200 baud is about 11 KiB/s).

## Tests

`tests/test_tty.py`, with a pseudo terminal as the cable: the daemon speaking first and
repeating itself, a shell with exit status and both output streams, 4 MiB of every byte value
pushed and pulled with SHA-256, noise before the host, a host that starts over, garbage in a
session, a message that stops half way, a wrong checksum, a line somebody else has open, and
the line and TCP together (the same instance; a push that breaks off on one does not touch
the other, and leaves the old file).
