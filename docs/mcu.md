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
| `mcu0` | mainboard | ttyS7 (PA08/PA09) | ttyS1 (PC23/PC24): Ender-3 V3 KE, CR-10 SE, Ender-5 Max |
| `noz0` | tool head | ttyS1 (PC23/PC24) | ttyS7 (PA08/PA09): CR-10 SE, Ender-5 Max |
| `bed0` | under the bed | ttyS9 (PB30/PB31) | ttyS6 (PA06/PA07): Ender-5 Max |

The Nebula Pad lines are those of each printer's own printer.cfg and of the stock kernel's device
tree (the same in the retail Pad's, the KE's, the CR-10 SE's and the Ender-5 Max's firmware). The
CR-10 SE has no bed chip (its pressure sensor is on the tool head); the printers the retail Pad is
sold for (Ender-3 V3 SE, the Ender-3 series) and the Ender-3 V3 KE have only the mainboard chip.
The stock kernel's other serial ports: ttyS3 (PD00-PD03, with RTS/CTS) the Bluetooth chip, ttyS4
(PA02/PA03) the console (the KE's loader passes console=ttyS4), ttyS5 (PC05/PC06, function 3) on
but unused by any of Creality's configurations; ttyS8 and ttyS9 off.
nocry's kernel switches on ttyS6 and
ttyS9 without touching their pins, since the two families use them for different things;
`nocry-mcu` gives the pins to the serial port for its own family only.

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

## The two files of a chip

| File | What | Name |
|---|---|---|
| program | what lies from 0x08003000 on: Creality's own format, the files a firmware carries | `mcu0_120_G32-mcu0_004_000.bin` |
| whole image | the chip's whole flash, Creality's boot loader included | `mcu0_120_G32-mcu0_004_000-full.bin` |

A backup always leaves both. A file that is there is never written over: the same content is left
alone, other content makes the new file `...-2.bin`, `...-3.bin`. What is saved before a write
carries `-before` in its name.

Creality's loader and programs are Creality's code: keep these files to yourself.

## Saving a chip (backup)

The loader has no read command. Two ways:

- **K1 `mcu0`: the debug port.** The chip's SWD pins are wired to the processor (SWCLK PA06,
  SWDIO PA10). The whole flash is read twice and compared. Nothing is written. This also works
  when the chip's loader does not answer.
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

## Putting a chip back (restore)

What is written depends on the chip, not on the wish:

- **K1 `mcu0`** can be written over its debug port. A whole image goes in whole, loader
  included, and the chip needs no working loader for it: a mainboard chip whose loader is gone
  can be brought back. A program file goes in beside the loader that is in the chip. If the
  chip holds no loader and only a program file is at hand, the loader is taken from a whole
  image of the same loader ID (a `-full.bin` of a backup, in the same folder): Creality's
  loader from the one, Creality's program from the other. Only the 2 KiB pages that differ are
  erased and written; everything is read back and compared.
- **Every other chip** gets the program through its own loader, which stays as it is. Given a
  whole image, its program part is written.

A whole image is preferred where both files are there. Refused: a file for another chip (the
version text inside it, the loader ID inside a whole image), for another loader ID (its name:
another board revision or chip type), an image of another flash size, a file that does not
start like a program.

Where the files can come from:

| Source | Computer | On the printer (rescue) |
|---|---|---|
| a backup: one file, or a folder of them | `nocry mcu restore CHIP\|all PATH`, the window | a file on the flash drive; the web page takes an upload |
| a Creality firmware file (`.img` update, `.ingenic` package, unpacked folder) | the same: the programs are read out of it (`nocry mcu files FILE` lists them) | |
| the firmware in slot A or B of the board | `--firmware a\|b` | "Write slot A's ...", "Write all from slot A" |
| a Creality firmware from the internet | fetch it (`nocry fetch`), then as a firmware file | Controller chips, "Chip programs from the internet": the firmware of this printer is downloaded and checked, only its chip programs are kept (until the restart; no slot is touched), then "Write downloaded ..." per chip or "Write all from the download" |
| what was saved before the last write | `--undo` | "Undo the last write" |

A firmware file carries the programs of several printers, and two printers can have different
programs for the same loader ID (the Ender-3 V3 KE and the CR-10 SE do for `noz0_001_G30`). The
folder named as the board's model is taken; `--model` names another.

**With the firmware.** After a firmware install and after a whole-storage backup has been restored,
nocry asks whether the controller chips shall follow:

- the window: "Restore the controller chips ... too?" opens the Controller Chips dialog with a
  plan for all chips, from the firmware file just installed or from the folder the backup came
  from. Nothing there for the chips: the dialog stays open with the other sources.
- the rescue system: "Controller chips too?" after the install's or the restore's own question.
  The job then goes on to the chips: every chip whose program differs gets the one from the
  firmware just installed (`fw-install chips`), or its backup in `nocry-backups/chips` on the
  same drive (`usb-restore FILE chips`). A chip with nothing there, or with backups of several
  versions, is left alone, the result says so and the chips screen follows.

Before a chip is written its flash is saved (`--no-backup` leaves that out): to the computer,
to the flash drive (folder `nocry-backups/chips-before`, apart from the backups that were asked for), and kept on the board until it restarts.

A chip whose write was cut short has no program, but its loader is intact: write again.

## From a computer

```sh
nocry mcu                                   # the chips, and what each slot's firmware has for them
nocry mcu backup                            # all chips, two files each, into the current folder
nocry mcu backup noz0 -o ~/chips
nocry mcu restore all ~/chips               # dry run: what would be written where
nocry mcu restore all ~/chips --yes
nocry mcu restore mcu0 mcu0_120_G32-mcu0_004_000-full.bin --yes
nocry mcu restore all CR-K1_ota_img_V1.3.3.46.img --yes      # the programs inside a Creality firmware file
nocry mcu restore all --firmware b --yes                     # those of slot B on the board
nocry mcu restore mcu0 --undo --yes
nocry mcu files CR-K1_ota_img_V1.3.3.46.img [--extract FOLDER]    # no board needed
```

The board runs the recovery system (USB boot mode) or the rescue system (USB or network). The
window has the same under Advanced, "Controller chips…".

## On the board

```sh
nocry-mcu scan                      # every chip of this board family
nocry-mcu info --chip noz0
nocry-mcu backup --chip noz0 --out /tmp      # both files into a folder
nocry-mcu restore --chip mcu0 FILE [--loader-dir FOLDER]
nocry-mcu flash --chip noz0 FILE    # a program through the loader, nothing else
nocry-mcu repair --chip noz0 FILE   # a chip left with the reader: write FILE's first 56 bytes
nocry-mcu describe FILE             # what a file is
```

`--family k1|nebula` (or `$NOCRY_FAMILY`) chooses the wiring; `--tty`, `--port NAME=DEV`,
`--reset`, `--wait SECONDS`, `--method swd|loader`, `--usart`, `--flash-kib` override what it
would find out by itself.

## Not yet checked

What an emulator cannot show (the scribbler emulator plays Creality's loader with a model of its
own, whatever the chip's first 12 KiB hold): that Creality's loader code runs again after a whole
image was written; whether the tool head's and the bed's loaders keep the rest of a page when 56
bytes are written into it; real flash programming times; whether PB28 switches the tool head's
and the bed's supply; the debug port's electrical limits at the X2000's real speed.

- The reader on a GD32E230 (`bed0`): GigaDevice's manual says two different things about how
  "transmission complete" is cleared on that chip; the reader relies on one of them.

- Writing over the debug port (`restore` of a whole image on a K1 `mcu0`): the flash controller
  sequence has only run against a model of it inside the tests. Reading over the same port is
  tested on hardware, so a write that goes wrong can be seen and repeated.

- The reader on the chips with the newer serial port registers (G21, S06): it waits for
  "transmission complete" and counts on a write of the data register clearing that.
- Whether the loaders of the G30, G21 and S06 chips keep the rest of a flash page when 56 bytes
  are written (the G32 loader does).
- Whether PB28 switches the power of `noz0` and `bed0` on a K1, or only of `mcu0`.
- The serial lines of the Ender-5 Max, and of `noz0` on the Ender-3 V3 KE.
- Klipper's `reset` on every program version (the command's number is read from the program's
  own dictionary, so it should follow).
