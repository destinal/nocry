# To do

Open work on nocry, newest state first. Checked items are removed after a while; the history is in git.
Last updated: 2026-12-08.

## Needs a board in USB boot mode (minutes each)

- [ ] **Nebula test board: fill slot B** ("Copy slot A to slot B"). Empty since the last full erase, so nocryboot has nothing to fall back to and a trial cannot be armed.
- [ ] **Go back to Creality's boot logo once on hardware** (`nocry logo --firmware`). Only run on a disk image so far.
- [ ] **GUI paths on hardware:** the Install firmware tick box for the boot logo, and Advanced > Boot logo. Only the command line was used on a board.
- [ ] **Whole-slot fallback and count of starts on the Nebula.** Exercised on the K1 only.
- [ ] **ESC at the serial console** opens nocryboot's door: emulator only.

## K1 rescue system (written 2026-12-01 from best guesses; nothing of it has run on a K1 yet)

- [ ] **nocryboot 0.6 on the K1 board** (`nocry loader --install --yes`, needs the owner's OK): untouched starts still come up (1.5 s later than 0.5); with the screen touched while the boot logo shows the rescue system starts. Which touch chip the board has and at which address (GT9xx 0x5d/0x14 or TLSC6x 0x2e): the serial console says nothing about it yet, `nocry-ui` logs it in the rescue system. If a finger held from power-on is not seen, tapping should be.
- [ ] **`nocry-rescue-k1.uImage` from RAM first** (`nocry recovery --image tools/recovery-build/out/nocry-rescue-k1.uImage`): panel found and lit (creality_lcd driver, `dmesg | grep LCD`), touch position right way round (else calibrate: hold 10 s), Wi-Fi (AP6212 with the K1's pins: power PA1, enable PE2, wake PD5). Then store it (`nocry rescue --install`) and start it by touch.
- [ ] **`install.sh` on a K1** (`sh install.sh --check` first): K1 layout (rootfs2 at 327 MiB), `nocry-rescue-k1-*.uImage` from 0.2.0-beta.3 or later. `--check` against a copy of the K1's storage with the published release: finds, downloads and checks both files.
- [ ] **K1 on Creality's CFS-C firmware line** (seen in the scribbler emulator with unmodified 20260428/20260703; not on a board): nocryboot 0.6 starts it from either slot; `install.sh` accepts it (since the `od -b` fix). Open: trials on such a slot are refused (the firmware never runs nocry's success report); allow them where the k1-cfsc-fix overlay is installed (its marker `k1fix/installed` in rootfs_data) and give the printer a way to arm a trial itself; whether the rescue kernel runs on a K1 whose slots hold CFS-C; Ethernet-only printers there have no DNS (udhcpc_eth.sh writes /home/creality/resolv.conf); USB sticks mount at /media/creality/sdX.
- [ ] **USB flash drives in the K1 rescue system:** not done; the board stays a USB device (no Micro-USB power pin known, the A sockets' 5 V are PA14/PA16 in k1-debian's device tree).

## Waiting for the replacement K1 screen

- [ ] **Real K1 panels with nocry-rtos:** detection of the four 480x800 panels is untested. When it works, set the K1 family to "proven" so the nocry picture becomes its default too (`picture_proven` in `host/core/src/session.rs`).
- [ ] **K1 test board slot B:** still holds a test build with a shifted picture (Nebula-screen experiment); give it the proper K1 image.
- [x] **K1-family firmware install on hardware.** 2026-12-01 on the K1 Max board: nocryboot 0.5 installed with the installer (factory loader kept), 1.3.5.22 installed into slot A with `--other-slot` and verified, slot A put on trial for 3 starts; the first start reported success (`nocryboot-confirm.log`: `try=A:left=2 -> reported success`), slot A stays active.
- [ ] **K1: a repair-in-place install** (the window's default path) on the board, and 2.3.5.34 (the other K1 firmware line).

## Controller chips (`nocry mcu`, `nocry-mcu`; `docs/mcu.md`)

Run on a K1 Max board's mcu0 (G32) on 2026-12-08: scan, backup over the debug port, backup through the loader with the 56-byte reader (`nocry-mcu backup --method loader`); all images identical, chip unchanged afterwards; then `nocry mcu flash` of Creality's mcu0_003_000 and back to mcu0_004_000 (read back over the debug port each time, chip byte for byte as at the start). The first version of the reader lost its first byte (fixed: one status read before the first write).

- [ ] **noz0 and bed0 on a K1 printer** (G30, G21: other serial port, other registers), then a Nebula Pad printer, which has no reset line.
- [ ] **`nocry mcu backup` progress line** shows "0/0 MiB" beside the board's own "read N of 512 KiB" (bytes of a chip are far below one MiB).
- [ ] **`--method` from the computer** (`nocry mcu backup mcu0 --method loader`): only on the board tool so far.
- [ ] **Does PB28 switch noz0 and bed0** on a K1, or only mcu0? Decides whether the reset line helps for them.
- [ ] **Page merge in the G30, G21, S06 loaders**: a 56-byte upload must leave the rest of the page (true of G32).
- [ ] **Serial lines**: Ender-5 Max (unknown), noz0 on the Ender-3 V3 KE.
- [ ] **Qt window**: a Controller chips dialog (the core functions and `nocry mcu` exist; FFI and GUI not written).
- [ ] **Rescue screens on a board**: Advanced > Controller chips (simulator only); the web page's Controller chips view (compiled, not run against a chip).

## Other hardware checks

- [ ] **nocry-adbd on a board** (`tools/adbd`, replaces Android 4.2 adbd in both images since 2026-11-30). First run on a K1 Max board in the recovery system (2026-12-01): bind and connect 2.5 s after boot, `adb devices`, exit status, an 8 MB push and pull with equal SHA-256. Not yet: the cable, unbind and bind. Work through `tools/adbd/docs/usb-test.md` on the Nebula Pad: first bind, `adb devices` / shell / push / pull, pulling the cable, unbind and bind (role change, `S30nocry-usb refbd`). Then: drop the `sleep 2` in `refbd`, and decide whether `nocry-relay` gives way to the daemon's `--listen-file`. `adb reboot bootloader` could become the rescue system's way into USB boot mode (`--reboot-cmd`).
- [ ] **nocry-adbd on a serial line** (`--tty`, 0.2.0, `tools/adbd/docs/serial.md`): tested with a pseudo terminal only. To do with scribbler's client: an emulated UART, then a real UART with a USB-serial cable (`,checksum`, speeds).
- [ ] **Windows driver setup against a real board.** Never tested.
- [ ] **Photo of the Nebula Pad's BOOT/RESET buttons** for the USB boot help (only a K1 schematic exists).

## nocry-rescue (touchscreen recovery on the printer; design in `docs/nocry-rescue.md`)

- [ ] **Step 1: hardware bring-up from RAM on the Nebula Pad.** Done: screen, backlight, touch chip answers, Wi-Fi chip detected. Wi-Fi firmware loads, scan works, access point works (a phone joined and was reachable). Left: joining an existing network; touch calibration.
- [ ] Step 2: interface skeleton, `nocry-fbd` over TCP with pairing, mDNS, nocry over the LAN. Done: pairing (SPAKE2) and the encrypted link, `nocry-netd` on the board, discovery (`nocry discover`), "Connect over the network…" in the window. Left: a run over the board's Wi-Fi rather than the USB tunnel (first try from a Mac under way), the touch interface with network setup, model and serial tail in the announcement.
- [ ] **Rescue Wi-Fi speed:** as its own access point the board sent at 5.5 Mbit/s with many failed transmissions; as a client of a home network it reached 1.5 to 2.8 MB/s. Find out why access-point mode is so much worse (channel 6 next to a strong router? the access point settings?).
- [ ] **Work the board can do alone should stay on the board.** Slot copy (`nocry-copy`) and every zero fill (`nocry-zero`: partition erase, erase all, factory reset, blank parts of an install) do since `nocry-fbd` 0.4; tested on a PC, not yet on hardware. Still through the computer: bringing back the boot logo kept on the board (a few MiB).
- [ ] **NebulaOS on hardware:** nocry lists and installs NebulaOS (`docs/nebulaos.md`), tested on a disk image only. Start it on a board from a nocry install, with the factory loader and with nocryboot. Later: a start trial that works with NebulaOS (it has no settings overlay for nocry's report script).
- [ ] **Board images from CI:** workflow `board-images` builds all of them from a fresh clone, nocry-rescue included (first complete run 2026-11-27), and `tools/get-images.sh` downloads the published set. Open: confirm that a run replaces the files of the `board-images` pre-release by itself (the first one could not create the release and it was made by hand); let the release workflow reuse this and ship nocry-rescue.
- [ ] **Board images on macOS:** `tools/build-images.sh` builds everything from a clone; verified on Linux only. Try it on a Mac with Docker Desktop (emulated containers, case-sensitive work volume) and fix what breaks.
- [ ] **Rescue joins a Wi-Fi network:** works on the Nebula from the set-up page (2026-11-27), and nocry on a PC found and read the board over the home network. Still to try: a saved network of the installed firmware; the join from nocry ("Board's Wi-Fi…") and finding the board again; the fallback after a wrong password on the fixed image; whether the driver setting or a mistyped password explained the first failures; speed at a realistic distance from the router.
- [ ] **Rescue web pages** (pairing code once, Wi-Fi, slots, copy, resets, jobs with progress): work on the Nebula. Next, in this order:
  - [ ] **Install firmware, boot loader, boot logo and full backup from the page:** written; nocry itself runs on the board for it (built for mipsel, staged unpacking so it fits in memory). Tested on a PC and under an emulator; needs its first run on the Nebula: a download and install, an upload, the loader and logo pages, a stop in the middle.
  - [ ] the rescue functions below, on the pages too
- [ ] **Window catch-up, on hardware:** Rescue system…, Board tools… (health, fsck, logs, configuration, files) and the trial tick box in Firmware slots were added after beta.2 and have only been built and drawn without a board. Use each once on the Nebula Pad.
- [ ] **Rescue functions in the window.** The web pages and the command line (`nocry board ...`, `nocry install`) have them; the window still needs its dialogs for: storage health, file system check, the file browser, saving logs and configuration, restart, saving the Wi-Fi network for the firmware, and "remove system modifications" as its own clearly named action. None of the `nocry board` commands has run against a real board yet.
- [ ] **Still missing everywhere:** the kernel log of the last normal start; restart into the other slot once or into USB boot mode; a screen and touch test; changing a board's printer type from the web pages.
- [ ] **Rescue by flash disk** (for a board with a broken screen): a stick with a marker file, and later commands and Wi-Fi details on it. Parked 2026-11-27. What is known: the U-Boot tree has USB host, storage and FAT for this chip and they build (the experiment is in the git history, commit f39b17f, `tools/nocryboot-build/stage2/`); on the Nebula Pad the A sockets see nothing while the board is powered through its Micro-USB socket, in NebulaOS as in the experiment, so it can only be tried on a board powered through its 10-pin ribbon.
- [ ] **install.sh on a real printer:** the script that installs nocryboot and rescue from the stock firmware (README) has only run against storage images. Run it on the Nebula Pad from a stock firmware shell: `--check` first, then for real, then hold the screen. Things only hardware shows: that the stock kernel lets the boot area and the tail of the mounted root partition be written, that its curl accepts GitHub's certificates.
- [ ] **nocryboot 0.5 (after beta.2, unreleased):** starts the rescue system by itself when no slot can start. Emulator only. On hardware: blank both kernels on the test board and switch on. The rescue system has no way into USB boot mode yet (see "Restart into USB boot mode" below); with a broken rescue image and no slot, the BOOT button is the way.
- [ ] **0.2.0-beta.2:** the room for the rescue image is 50 MiB (nocryboot 0.4), a good copy is put back beside a lost one at every start of rescue, rescue and loader update themselves from GitHub releases after a yes, the web application replaced the plain pages. To do on hardware: install 0.4 and store the copies anew on the test board, an update from a real release (the first that can be one is the release after beta.2), the copy-back.
- [ ] **nocryboot held start:** confirm on the Nebula Pad that holding the screen reaches the rescue system, and time it. If the CRC is slow (it runs from uncached boot memory), check four bytes at a time or sum words as 0.2 did.
- [ ] **Flash drive speed:** a backup to a flash drive was reported very slow on the Nebula Pad. Read the kernel log for the link speed (full or high), time copy and read-back separately; consider a compressed backup format, most of the eMMC being empty.
- [ ] **Rescue: remote access, Wi-Fi options, format.** Written 2026-11-27, checked in the simulator only: Advanced > Remote access (nocry over the network, ADB over the network, SSH with dropbear: all off unless turned on, kept), Wi-Fi off / static IP / access point name and password / QR code, formatting a flash drive, speed and time left on jobs. To do on hardware: each of them. `nocry-netd` no longer starts by itself: the window and `nocry --net` need it turned on at the screen first (say so in their messages).
- [ ] **Rescue: wide by default, turn button, USB flash drives.** Written 2026-11-27 and checked in the simulator and against a fake board on a PC: the interface is wide unless turned (button in one corner of the glass, kept), calibration is per panel; `nocry-usb` switches the USB controller between device and host and mounts FAT/exFAT/NTFS drives; backup and restore of the eMMC or a partition (`nocry-image`, pieces on FAT32), install from a file on the drive, eject with a prompt. To do on hardware: the role switch has never run (needs a board powered through its ribbon, not Micro-USB; check `/run/nocry-usb.log`), that adb over Micro-USB still works with the dual-role kernel, a real backup and restore, NTFS. Not on the web pages yet.
- [ ] **Rescue in the root file system partitions (nocryboot 0.3).** Written 2026-11-27: the loader looks for a copy in the last 50 MiB of `rootfs` and `rootfs2` (CRC-checked, active slot first), `nocry-rescue-copy` on the board stores and checks them, the touch calibration sits beside them, slot copy leaves the room alone. Emulator: all cases pass. To do: install loader 0.3 on the Nebula Pad (needs the owner's OK), store the image, hold the screen; then a factory reset from Creality's menu and an update, and hold again. Check NebulaOS's and the K1's updaters write only the image. Put the copies back after a full restore.
- [ ] **Step 3: rescue stored on the board, started by holding the screen.** Written: nocryboot 0.2 reads the touch chip and starts the rescue kernel from the runs noted in `ota` (emulator-tested), the rescue kernel unpacks itself, rescue asks for a three-second hold, `nocry rescue --install` stores it. Done on the Nebula: the rescue image starts from memory, is stored, and the new loader started from memory with the screen held starts it from the eMMC. Loader 0.2 is installed there: untouched power-on starts the firmware, held shows the count and starts rescue, letting go during the count restarts into the firmware. The count is three seconds. Later: a one-time "next start: rescue" flag; the touch interface itself.
- [ ] **Touch interface (`nocry-ui`).** Written and checked on a PC (`--sim`): home, Wi-Fi with keyboard, slots, install, repair, about, progress with Stop, calibration. To do: run on the Nebula (calibration, real touches, tune thresholds and sizes); a built-in default calibration from measured boards; then boot loader / boot logo / files on the screen; put the rescue system back by itself after a factory reset.
- [ ] Step 4: slots and factory reset on the touchscreen; start automatically when no slot can be started.
- [ ] Step 5: K1 family. Step 6: firmware install on the printer.

## Code, no board needed

- [ ] **Trials in the GUI,** and arm one automatically when firmware is installed to the other slot. CLI only today (`nocry slots --set b --try 3`).
- [ ] **"Restart into USB boot mode" from a running printer** (the SoC's software boot select; the firmware has `devmem`). Untried.
- [ ] **nocryboot: read the partition table from the disk** instead of the built-in one.
- [ ] **Reproducible loader builds:** the build time stamp makes every build differ.
- [ ] **Stage-2 enumeration flake:** our USB loader did not appear twice in about 35 starts; cause unknown, a retry works.
- [ ] **Install firmware tick box does not remember the last choice.**

## Decisions still open

- [ ] Code signing for the Windows and macOS packages (unsigned today).
- [ ] Real USB IDs in place of the test ones.

## Done recently

- [x] **Released v0.2.0-beta.2** (2026-11-27): rescue in the last 50 MiB of both slots (nocryboot 0.4), flash drives, web application, remote access, WPS, self-update, `install.sh`. beta.1 (rescue as a file on the data partition, nocryboot 0.2) was removed from GitHub so the two schemes are not mixed.
- [x] **Released v0.2.0-beta.1** (2026-11-27): nocry-rescue on the board with touch interface and web pages, nocryboot 0.2 (hold the screen), NebulaOS catalog, boards over Wi-Fi, wording pass. Earlier pre-releases removed on the owner's request.
- [x] **Released v0.1.0-alpha.4** (2026-11-27): nocryboot, loader installer, firmware on trial, nocry boot logo, K1 family. The packages themselves have not been run on a board.

- [x] nocryboot SPL: built from public source, matched against Creality's in the emulator, installed on both test boards (2026-11-26).
- [x] Recovery door, whole-slot fallback, count of starts; all exercised on the K1 (2026-11-27).
- [x] Loader installer in the CLI and GUI; first used through the GUI on the Nebula (2026-11-27).
- [x] nocry boot logo as an install option (default on the Nebula family) and switchable later; set on the Nebula (2026-11-27).
- [x] Copy to clipboard in the serial number and MAC dialog (2026-11-27).
