# The printer's controller chips

A Creality printer has up to three small microcontrollers beside the Linux board. Klipper on the
Linux board talks to each over a serial line. nocry can save what is in them and write their
programs, from a computer (`nocry mcu`) and on the printer itself (nocry-rescue: Advanced,
Controller chips, and the web pages). The work is done on the board by one program,
[`nocry-mcu`](../tools/recovery-build/tools/nocry-mcu.c), which is in the recovery and the rescue
image. It grew out of [scribbler's gd32dump](https://github.com/destinal/scribbler/blob/main/tools/gd32dump/gd32dump.c).

**State: run on one real chip, the mainboard chip of a K1 Max board (`mcu0_120_G32`, 2026-12-08):
finding it, saving it over the debug port, saving it through the loader with the 56-byte
reader, and writing another program version and the first one back. The three images were identical, the chip was byte for byte as before afterwards, and
its program part equals Creality's file. Everything else only against a simulated chip
(`tools/recovery-build/tests`): the other chip types, the Nebula Pad family.**
See "Not yet checked" at the end.

| Name | Where | Serial line on a K1 board | on a Nebula Pad |
|---|---|---|---|
| `mcu0` | mainboard | ttyS7 (PA08/PA09) | ttyS1 (PC23/PC24): Ender-3 V3 KE, CR-10 SE |
| `noz0` | tool head | ttyS1 (PC23/PC24) | ttyS7: CR-10 SE |
| `bed0` | under the bed | ttyS9 (PB30/PB31) | none |

The board must be in the printer and the printer switched on: a Nebula Pad on a USB cable alone
has no chip to talk to.

## What is in a chip

The first 12 KiB of the flash hold Creality's boot loader, the program (Klipper's chip side,
built by Creality) starts at 0x08003000. After a reset the loader waits about 16 seconds on the
serial line (115200 baud) for a byte 0x75; without it, it starts the program. With it, it takes
commands: tell its ID and the program's version, take a new program, start the program.

The loader's ID names the chip: `mcu0_120_G32` is the mainboard chip, board revision 120, chip
type G32. Creality's program files are named after it, `mcu0_120_G32-mcu0_004_000.bin`, and lie in
a firmware's `usr/share/klipper/fw/<model>/`.

| Type | Chip | Flash |
|---|---|---|
| G32 | GD32F303xE | 512 KiB |
| G30 | GD32F303xB | 128 KiB |
| G21 | GD32E230x8 | 64 KiB |
| S06 | STM32G071 | 128 KiB |

## Getting a chip into its loader

`nocry-mcu` tries, in this order: the loader is already waiting (the printer was just switched
on); the reset line (K1 boards: PA07, and PB28 for power); Klipper's own `reset` command, sent to
the running program at 230400 baud; and last, asking for the printer to be switched off and on.
A Nebula Pad has no reset line, so there it is the third or the fourth.

## Writing a program

`flash` refuses a file that is for another chip (the version text inside it), for another loader
ID (its name), or that does not start like a program (stack pointer, reset vector). It accepts
Creality's program files and whole images saved by `backup` (their program part; the loader is
never written). Three attempts; afterwards the loader is asked for the program's version, and on
a K1 mainboard chip the flash is read back over the debug port and compared.

A chip whose write was cut short has no program, but its loader is intact: write again.

## Saving a chip (backup)

The loader has no read command. Two ways:

- **K1 `mcu0`: the debug port.** The chip's SWD pins are wired to the processor (SWCLK PA06,
  SWDIO PA10). The whole flash is read twice and compared. Nothing is written.
- **Every other chip: through the loader.** A 56-byte reader is written over the start of the
  program. Started, it sends a range of memory out of the serial line and then resets the chip, so
  the loader answers again (it reads the port's status once before the first byte: the loader
  leaves "transmission complete" set, and without that read the second byte replaced the first
  on a GD32F303). That is repeated for the whole flash, twice, and compared. Then the
  56 bytes it replaced are rebuilt and written back, and the program is started.

  Rebuilding: the 56 bytes are the first 14 entries of the program's vector table. In Creality's
  programs the reset handler loads the stack pointer and jumps on, which gives the first two
  entries, and the remaining ones point at one default handler, whose address is repeated in the
  entries after the 14th. If the active slot's firmware has Creality's file for the program found
  on the chip, the rebuilt bytes are compared with it. A program that does not look like that is
  not rebuilt by guessing: the tool says so, and the chip keeps the reader until a program is
  written (`repair FILE`).

  The source of the reader is [`nocry-mcu-peek.S`](../tools/recovery-build/tools/nocry-mcu-peek.S).

An image is the whole flash, loader included. Creality's loader and programs are Creality's code:
keep images to yourself.

## From a computer

```sh
nocry mcu                                  # the chips that answer
nocry mcu backup noz0                      # noz0_120_G30-noz0_003_000.bin in the current folder
nocry mcu flash mcu0 --firmware            # dry run: what the active slot's firmware would write
nocry mcu flash mcu0 --firmware --yes      # the chip's flash is saved to this computer first
nocry mcu flash bed0 bed0_110_G21-bed0_004_000.bin --yes
```

The board runs the recovery system (USB boot mode) or the rescue system (USB or network).
`--firmware` takes the file from the active slot.

## On the board

```sh
nocry-mcu scan                      # every chip of this board family
nocry-mcu info noz0
nocry-mcu backup noz0 --out /tmp/noz0.bin
nocry-mcu flash noz0 FILE
nocry-mcu repair noz0 FILE          # a chip left with the reader: write FILE's first 56 bytes
```

`--family k1|nebula` (or `$NOCRY_FAMILY`) chooses the wiring; `--tty`, `--port NAME=DEV`,
`--reset`, `--wait SECONDS`, `--usart`, `--flash-kib` override what it would find out by itself.

## Not yet checked

- The reader on the chips with the newer serial port registers (G21, S06): it waits for
  "transmission complete" and counts on a write of the data register clearing that.
- Whether the loaders of the G30, G21 and S06 chips keep the rest of a flash page when 56 bytes
  are written (the G32 loader does).
- Whether PB28 switches the power of `noz0` and `bed0` on a K1, or only of `mcu0`.
- The serial lines of the Ender-5 Max, and of `noz0` on the Ender-3 V3 KE.
- Klipper's `reset` on every program version (the command's number is read from the program's
  own dictionary, so it should follow).
