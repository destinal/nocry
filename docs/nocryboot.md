# nocryboot

*A short introduction is in [`tools/nocryboot-build/README.md`](../tools/nocryboot-build/README.md); this file is the design notes and the test log.*

nocryboot is the open boot loader for Creality's Ingenic X2000E boards (Nebula Pad family, K1 family). It replaces the closed pieces between the SoC's boot ROM and Linux:

| Part | Factory | nocryboot | State |
|---|---|---|---|
| First stage (SPL), eMMC byte 0x4400 | Creality build of Ingenic's U-Boot SPL, no source published | built from public source, `tools/nocryboot-build` | builds; matches the factory SPL in the emulator; boots a Nebula Pad when started from RAM (`nocry run-spl`, 2026-11-26, with the factory loader run the same way as control); installed on a Nebula Pad and on a K1 mainboard (CR4CU220812S12); both cold-boot from it (2026-11-26) |
| Boot logo image (`rtos`, `rtos2`) | Ingenic FreeRTOS image, closed | `rtos/` (nocry-rtos) | runs on the Nebula Pad and a K1 mainboard |
| Full U-Boot in the boot area | present, never started | not needed | – |

## First stage (SPL)

What it does, same as the factory one (see `docs/rtos-partition.md` for the details of each step):

1. Sets up clocks, the console UART and the memory (W97BV6MK LPDDR2 at 500 MHz).
2. Reads the `ota` record: `ota:kernel2` selects slot B, anything else slot A.
3. Loads that slot's rtos image, puts the whole `sn_mac` partition at the top of its heap, runs it on CPU core 1 and waits until it reports done. An image without a valid header stops the boot (as on the factory SPL).
4. Loads that slot's kernel and starts it with
   `console=ttyS4,115200n8 mem=256M@0x0 mem=0M@0x30000000 lcm_id=<n> init=/linuxrc root=/dev/mmcblk0p7 rootwait rootfstype=squashfs ro`
   (`ttyS2` on the K1 family, `mmcblk0p8` for slot B; `<n>` is the panel id the rtos image reported, 0 if none).

Source: [k1-debian/u-boot](https://github.com/k1-debian/u-boot) at `271fbe7` (Ingenic's U-Boot 2013.07 tree) plus one patch, `tools/nocryboot-build/patches/0001-nocryboot-spl.patch`. The patch adds:

- board config `include/configs/nocryboot.h` and targets `nocryboot_nebula`, `nocryboot_k1`;
- the partition table the SPL uses (it does not read the table on the disk; the partitions it needs sit at the same place on both families);
- the panel id hand-over (`lcm_id=`), which the public source lacks;
- switches that keep the factory behaviour where the current Ingenic code has moved on (below).

### Differences from the public Ingenic code, on purpose

The factory SPL was compared with a build of the unmodified public code by running both in an emulator and logging every register access (`tools/nocryboot-analysis`). Where they differed, nocryboot follows the factory SPL:

| Topic | Public code today | Factory SPL and nocryboot |
|---|---|---|
| eFuse | reads the SoC id and a trim word to pick memory settings | never touches the eFuse block; one memory type built in (build fails if the code references eFuse) |
| Memory controller, termination | requests on-die termination | no request (LPDDR2 has none) |
| Memory controller, idle | precharge power-down | active power-down |
| Memory PHY reset | holds one more reset line during PHY setup | plain sequence |
| Pins | clears pull-downs on every pin it configures | leaves pull-downs alone |
| Console pins, Nebula | UART4 on PC11/PC12 | UART4 on PA2/PA3 |
| Kernel arguments | second memory bank only if it exists | `mem=0M@0x30000000` always present |

Remaining differences in the emulator traces: the order of two timer/clock-gate writes, one extra read of the reset status (printed on the console), and spaces in the kernel arguments.

Not compared in the emulator: the two eMMC routines "send a command" and "read blocks" (they are replaced there). The command sequence around them is identical; the routines themselves are verified on hardware.

### Recovery door

The factory loader hangs when the boot logo image of the chosen slot is missing or damaged, and has no way back to a PC except the BOOT button on the mainboard. nocryboot decides like this:

A slot is only started if all three of its parts are there: kernel (uImage header, Linux type, plausible load address and size), boot logo image (valid header; it also switches the display on, and Linux relies on that), root file system (squashfs signature). Only the first sector of each is looked at; nothing is checksummed, which would cost boot time.

1. The slot the `ota` record names, if complete.
2. Otherwise the other slot, if complete.
3. Otherwise the board restarts in **USB boot mode**, the mode the BOOT button selects, where nocry can repair it. The same happens when the eMMC does not answer, or when three ESC characters (and nothing else) are waiting at the serial console.

USB boot mode is requested the way Ingenic's own tools do it: the value `0x42575302` in the CPM register `SLPC` (0xb00000cc), then a watchdog reset.

Whenever the SPL changes slot it rewrites the `ota` record. Creality's updater takes "the slot I may overwrite" from that record (`/etc/ota_bin/ota_local_method.sh`), so leaving it stale would make the next update overwrite the running system.

#### Count of starts (trial)

A slot that looks complete can still fail: a kernel that panics, a boot logo image that hangs. For that there is a count of starts, as in other two-slot systems. It only runs when armed, because stock firmware never reports success by itself.

- **Arming** (`nocry slots --set b --try 3`): nocry stores a small start-up script in the firmware's settings area (`rootfs_data`, file `upper/etc/init.d/S98nocryboot`), writes `nocryboot:try=B:left=3` into the second sector of `ota`, and names the slot in the `ota` record. It refuses if the board's loader does not count, if the other slot is not complete (nothing to go back to), or if the settings area does not exist yet.
- **Each start** of the slot on trial takes one off the count.
- **Success**: the script is started before the printer's own programs, waits 45 seconds in the background, and erases the second sector of `ota` (and leaves one line in `/usr/data/nocryboot-confirm.log`). From then on nothing is counted.
- **Count at 0**: the SPL starts the other slot instead, names it in the `ota` record and leaves `nocryboot:failed=B`. If the other slot turns out not to be complete it keeps the slot and leaves `nocryboot:unconfirmed=B`.
- A slot left because parts were missing gets `nocryboot:incomplete=B`. `nocry slots` shows these notes; choosing a slot without `--try` clears them.

Limits: a factory reset erases the settings area and with it the script; a trial armed before that will fail and go back. The script is shared by both slots (one settings area). The count is a single digit. The SPL writes only the first two sectors of `ota` (its write routine refuses anything else).

State: all cases pass in the emulator (`splemu.py --blank ... --slot ... --console-input ... --note ... --emmc FILE` for a sequence of starts). On a K1 mainboard (2026-11-26/27): the SPL counted two starts down on the eMMC, and the started stock system (1.3.2.20) then erased the note and logged it, so both the SPL's write and the success script work there. With slot A on trial for 2 starts and power cut early twice, the third start came up in slot B with the `ota` record rewritten to `ota:kernel2` and the note `nocryboot:failed=A`. `nocryboot-doortest-<family>.bin` is a loader that only opens the door; started from RAM on a K1 mainboard (2026-11-26) the board was back in USB boot mode within half a second, without the BOOT button, and the boot ROM answered. On a K1 mainboard with the first sector of `rtos2` zeroed and slot B named, this loader (started from RAM) started slot A, with video (2026-11-26); an earlier build that started slot B without its boot logo image gave a running system with a dark screen. The current build (door, whole-slot rule, count of starts) is installed on the K1 mainboard and on the Nebula Pad; both cold-boot from it (2026-11-27). The door, the fallback and the count have only been exercised on the K1.

Creality's firmware for the K1 family's CFS-C upgrade (Linux 5.10, its system in memory) starts from nocryboot 0.6 in either slot (seen in the scribbler emulator with the unmodified 20260428 and 20260703 images, stock and rebuilt; not yet on a board). Its kernels are built with `CONFIG_PANIC_TIMEOUT=10`: a kernel that panics restarts the board by itself, so a trial on such a slot falls back without anyone switching the power (three panics, then "nocryboot: leaving slot B" and the note `failed=B`); with Creality's own loader the same kernel restarts over and over. That firmware never mounts rootfs_data, so nocry's success report (`S98nocryboot` there) does not run: nocry refuses a trial on such a slot. The k1-cfsc-fix overlay does run it.

### The rescue system: hold the screen, or nothing else can start (0.5 Nebula Pad, 0.6 K1)

At every start the Nebula Pad build reads the touch chip once, before it looks at the slots: an NS2009 on the two pins PC25 (clock) and PC26 (data), the I2C bus bit-banged as open-drain lines. Measured on a board: 0 when nobody touches the screen, about 2200 of 4095 under a finger. Three readings 20 ms apart of 600 or more count as held; one reading below that, or a chip that does not answer, and the board starts as always. An untouched start costs about a millisecond.

The K1 build (0.6) asks its touch chip too, on the same two pins: a capacitive one, a Goodix GT9xx (at 0x5d or 0x14, whichever its last reset chose; register 0x814e: a new frame in bit 7, touch points in bits 0-3, written back to 0 once read) or on some boards a TLSC6x (0x2e; register 0x02: touch points). The chip is not reset; it starts by itself at power-on. A capacitive chip may take a finger that is already on the glass while it starts for part of the empty screen, so one reading at power-on would not do: the chip is asked every 20 ms for 1.5 s, and only once the boot logo is up (after the boot logo image has run), so the owner sees when to touch. One reading with a finger counts (0.7; 0.6 wanted three in a row): a tap does it, a hold still does, and a hold from power-on, which a capacitive chip may not report, is not needed (a capacitive chip reports points only for a finger it has found, so one reading needs no second opinion as the resistive NS2009's pressure does); if no chip has answered after 400 ms, nothing is waited for. An untouched start costs those 1.5 s. The I2C helpers now also wait up to 1 ms for a chip that holds the clock low. In the emulator (`splemu.py --family k1 --touch-chip gt9xx-5d|gt9xx-14|tlsc6x|none --touch 1`, which now follows the bit-banged bus edge by edge and answers as each chip would): every chip with a finger starts the rescue system, without one the firmware starts after the 1.5 s, no chip gives up after 400 ms, and the Nebula cases give the results they gave before. 0.7 (2026-12-08, `--touch-taps` gives the chip's answer reading by reading): one tap (a single reading with a finger), a tap after twenty empty readings and a hold start the rescue system; no touch starts the firmware after the window. Not yet run on a K1 board.

With the screen held, the SPL starts the rescue system (`docs/nocry-rescue.md`) instead of a slot:

- **Where it is.** In the last 50 MiB of each of the two root file system partitions (`rootfs` and `rootfs2`, 500 MiB each): two copies, at fixed places the loader knows from its built-in partition table. Nothing else writes there. Measured system images are 105 to 158 MiB (Creality's for the Nebula Pad, CR-10 SE, K1 and Ender-3 V3 family, and NebulaOS), and Creality's updater writes exactly the image and nothing after it (`/etc/ota_bin/ota_img_data_provider.sh` is a `cat` into the partition). So a firmware update, the factory reset of Creality's menu (`/usr/bin/wipe_data` deletes files in `rootfs_data` and `userdata`) and a data partition that has to be formatted again all leave the copies alone. The last 4 KiB of each room hold the touch calibration.
- **What it must be.** A uImage named `nocry-rescue...`, a Linux kernel the loader does not have to unpack: the rescue kernel is built to unpack itself, as the firmware's kernels are.
- **Checks.** The copy in the slot that would start is tried first, then the other. The first sector has to carry that header with the right header CRC, the image has to fit the room and its load address has to be sane, and after loading the contents have to match the CRC in the header. A copy that fails is skipped; if both fail the board starts as always. Nothing is written.
- **By itself (0.5).** When neither slot is complete, the copies are tried the same way before the board goes to USB boot mode, so a printer whose firmware is gone comes up in the rescue system without anyone holding anything. The rescue system notices that no slot can start and says so. It carries the USB gadget, so nocry on a computer still reaches the board through it; if no good copy is there, USB boot mode follows as before.
- **Hand-over.** The kernel gets `nocry.rescue=touch` (in both cases: the loader has no room for a second text). The finger can come off as soon as the loader has read the touch (Nebula Pad: three readings 20 ms apart at power-on, so a hold while switching on; K1: one reading in the window, so a tap). The rescue system first asked for three more seconds of holding, with a count; that was dropped (2026-11-27) because stray touches at power-on did not happen and the hold was awkward.

What removes the copies: writing a whole root file system partition (a restore of a full backup, erasing the storage), and Ingenic's Cloner with Creality's package, which erases everything but `sn_mac` and replaces the loader as well. nocry's own installs write the system image only, and copying a slot leaves the last 50 MiB of the target alone.

The room is 50 MiB so that the rescue image, 17 MiB now, can grow a good deal without the place having to move again; 0.3, which was never released, used 32 MiB. If the place ever has to change, the loader has to look in the old and the new place for a while: a running rescue system writes updates of itself where its own tools were built to write them.

Whenever the rescue system starts and finds one copy good and the other missing or damaged (a slot was rewritten whole, say by a restore of one partition), it copies the good one over (`nocry-rescue-do rescue-heal`). Taking the rescue system away on purpose is `nocry rescue --remove`, or the same from the running rescue system, which erases both.

Version 0.2 kept the rescue system as a file on the data partition and found it through a note in the third sector of `ota` (the runs of sectors of the file, and a sum). That was lost with every factory reset, and with a damaged data partition, which is when it is needed.

There is no second stage. One was tried when a USB flash disk was to be a way in as well (it needs a USB host stack, which the SPL has no room for) and dropped again with that idea; the SPL already knows how to load and start a kernel.

The loader is 16 bytes under its 24 KiB after this.

Storing the rescue system: `nocry rescue --install` (it sends `nocry-rescue.uImage` to the board, where `nocry-rescue-copy` checks it, writes it into both rooms with the header last, and reads each copy back the way the loader will); `nocry rescue` says whether it is there and how many copies are good; `--remove` takes them away. A partition whose system image reaches into its last 50 MiB gets no copy.

Tested in the emulator (`splemu.py --touch N`, the 17 MiB rescue image planted in a copy of a board's storage): untouched and a light touch (the firmware starts, nothing read from the rooms); held with slot A active (copy of `rootfs` started, with the right argument) and with slot B active (copy of `rootfs2`); held with one byte of the first copy's contents changed (read whole, rejected, second copy started); with one byte of its header changed (rejected after one sector, second copy started); with both copies damaged, and with none (the firmware starts). 0.4 (50 MiB) passes the same cases; it is not installed on a board yet. 0.5 adds, in the emulator: no slot complete and good copies (rescue starts), no slot complete and no or damaged copies (USB boot mode), one slot incomplete (the other starts). 0.3 was installed on a Nebula Pad (2026-11-27) with both copies stored by `nocry rescue --install`, and the rescue system later ran from there, reachable on the network; how long the start takes was not measured. An earlier held start from memory was not followed to its end (started from memory with the screen held, the screen showed changing colours and the run was not followed to its end: the byte-wise CRC over 17 MiB, run from the uncached boot memory, may simply take several seconds; to be measured, and made faster if so). 0.2 was run on a Nebula Pad: an untouched power-on starts the firmware, a held one shows the count and starts the rescue system, letting go during the count restarts into the firmware.

### Build and try

```
tools/nocryboot-build/build.sh             # -> tools/nocryboot-build/out/nocryboot-{nebula,k1}.bin
tools/nocryboot-analysis/compare.sh nebula <backup image of a Nebula board>
nocry run-spl tools/nocryboot-build/out/nocryboot-nebula.bin      # board in USB boot mode
```

`nocry run-spl` sends the loader to the boot ROM over USB and starts it from RAM. Nothing is written; the loader then boots whatever is installed. The factory loader can be started the same way (cut 24 KiB at byte 0x4400 from a backup), which is the control for this test.

### Installing and going back

```
nocry loader                      # what the board has, and whether nocryboot can go on
nocry loader --install --yes      # install nocryboot (without --yes: say what would happen)
nocry loader --factory --yes      # put Creality's loader back
```

In the window: Advanced, "Boot loader…".

The loader is the 24 KiB at byte 0x4400 of the eMMC, inside the unpartitioned first MiB. Before nocry writes there it checks:

- the loader on the board is one it knows (Creality's or nocryboot); anything else is left alone;
- the board family (from the identity record and from the present loader's console setting; they must agree);
- the partitions the loader reads are where its built-in table says (`ota`, `sn_mac`, `rtos`, `rtos2`, `kernel`, `kernel2`, `rootfs`, `rootfs2`);
- the image to install is nocryboot for that family, and not a test build.

A factory loader is kept before it is replaced: on the board itself, at 0xf0000 in the unused end of the first MiB (with a line of text and a checksum in the sector before, 0xefe00), and as a file in nocry's data folder (`safety/`). `--factory` takes it from the board; `--factory --file X` takes it from a file, which can be a backup image of the board. For a board that got nocryboot before nocry kept copies, `--install --file <backup from before>` stores the factory loader from that backup on the board.

Every write is read back. There is one copy of the loader on the eMMC: if a new one does not start, the board stays dark until the BOOT button brings it into USB boot mode, from where `nocry loader --factory` works.

First use on a board (2026-11-27): the window's Boot loader dialog installed nocryboot 0.1 on a Nebula Pad that had just been erased and reinstalled (so it carried the factory loader of the rebuild package, built Dec 29 2023). Read back afterwards: loader identical to the shipped image, kept factory copy identical to the one saved on the PC, and the board cold-boots.

The loader carries a text nocry reads, `nocryboot-loader <version> <family>`; it is also the first line it prints on the console.

## Boot logo

The logo of the first seconds after power-on comes from the boot logo image in the slot's `rtos` partition, not from the loader. Every Creality firmware brings its own (the Creality logo); nocry's open one is `rtos/` (see `docs/rtos-partition.md`). Either works with either loader.

- **Install firmware** in the window has a tick box, on by default: "Show the nocry boot logo when the printer powers on". Unticked, the firmware's own stays.
- **Advanced, Boot logo…**, or `nocry logo [--nocry|--firmware] [--yes]`, switches every installed slot later.
- The default only takes effect on the Nebula Pad family. On the K1 family nocry's image has run on the mainboard but never on one of its own screens, and a wrong panel setup would leave the screen dark in Linux too, so there the firmware's picture stays unless chosen explicitly (`nocry logo --nocry`, or the button, which warns).

The firmware's own image is kept when it is replaced, in the unused second half of the same 4 MiB partition: the image at 2 MiB, and in the sector before it a line `nocry:firmware-picture size=<n> sha256=<hex>`. Going back copies it to the start again and needs no firmware file. A firmware update done by the printer itself rewrites the start of the partition of the slot it updates, which brings Creality's picture back for that slot.

State: tested on disk images of both boards (set, loader run in the emulator, back; install with and without the tick). First use on a board (2026-11-27): `nocry logo --nocry` on a Nebula Pad with nocryboot 0.1; it shows the nocry picture and then starts normally. Going back to the firmware's picture has not been done on a board yet.

### Next

- Read the partition table from the disk instead of the built-in one.
