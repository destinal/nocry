# nocry

A recovery, backup and firmware-installation tool for Ingenic X2000E-based Creality boards. It replaces Ingenic's Cloner with something safer and easier: everything it loads onto the board runs from RAM, every write is verified, and it cannot send eFuse or secure-boot commands.

**Rescue system on the printer, in one command.** In a root shell on a Nebula Pad family printer (retail Nebula Pad, Ender-3 V3 KE, CR-10 SE, Ender-5 Max) or a K1 family printer (K1, K1 Max, K1C before 2025, K1 SE); ssh into it while it runs its normal firmware:

```sh
python3 -c "import urllib.request as u; print(u.urlopen('https://raw.githubusercontent.com/destinal/nocry/main/install.sh').read().decode())" | sh
```

Then switch the printer off, hold a finger on the screen and switch it on (K1 family: switch it on and tap the screen while the boot logo shows): the rescue system starts, with no computer needed. What the script checks and how to undo it: [below](#rescue-on-the-printer-without-a-computer).

**Status: early.** Most of it has been run on a retail Creality Nebula Pad (and the same board converted to Ender-3 V3 KE firmware and back), and on a K1 Max mainboard: the loader, the recovery system, a full backup and a firmware install. Use it at your own risk and take a backup first.

## Boards

| Family | Printers | Firmware | State |
|---|---|---|---|
| Nebula Pad | retail Nebula Pad, Ender-3 V3 KE, CR-10 SE, Ender-5 Max | one per printer type | tested on hardware |
| K1 | K1, K1 Max, K1C (pre-2025), K1 SE, and others on mainboards `CR4CU220812S10/S11/S12` | one "K1 series" firmware for all of them; the printer type and mainboard fields of the board's identity decide the configuration | tested on hardware (a K1 Max mainboard): loader, recovery, backup, firmware install; rescue system on the printer |
| K1 | Ender-3 V3, Ender-3 V3 Plus | "Ender-3 V3 series" firmware | not tried on hardware |

What a firmware supports (which printer types, on which mainboards) is read from the firmware itself, so nocry asks which printer a board is for only when the board and the firmware leave it open. Firmware for the other family is refused. The newer firmware generation for K1 printers with the CFS-C upgrade (`..._ota_X2000E_...img`) can be read and is labelled as such.

Storage size and partition table: an existing table is used as it is. When a board is rebuilt from scratch, the factory table is fitted to the board's storage the way Creality's factory tool does it (the last partition, `userdata`, takes whatever is left), so 4, 8 and 32 GB parts all work.

## Download

Get the latest pre-release from the [releases page](https://github.com/destinal/nocry/releases).

| Platform | Package | State |
|---|---|---|
| Linux (x86-64) | `.AppImage` | Tested: backup, firmware install from Creality's list, slot copy, secure erase. On first run the window offers to install the udev rule a normal user needs (one password prompt). |
| macOS (Apple silicon) | `.dmg`, drag to Applications | Tested: a full backup and a firmware install on a Nebula Pad both worked. No driver or setup needed. Unsigned: right-click the app and choose Open the first time. |
| Windows (x64) | `-setup.exe`, installs for the current user without administrator rights; or `-portable.zip`: unzip anywhere, run `nocry-gui.exe` | The app starts, but Windows needs a one-time USB driver setup before it can talk to the board. The window offers it ("Set up driver…", one administrator prompt); talking to a board on Windows is **not yet tested**. See "Windows driver" below. |

![The nocry window: board details and the main actions](docs/screenshots/home.png)

<sub>The serial number and MAC address in the screenshots are made up. More: [Advanced tab](docs/screenshots/advanced.png).</sub>

## Rescue on the printer, without a computer

On a Nebula Pad family printer (retail Nebula Pad, Ender-3 V3 KE, CR-10 SE, Ender-5 Max) or a K1 family printer (K1, K1 Max, K1C before 2025, K1 SE) running its normal firmware, one command in a root shell on the printer (ssh) installs the nocryboot loader and the rescue system from the newest release:

```sh
python3 -c "import urllib.request as u; print(u.urlopen('https://raw.githubusercontent.com/destinal/nocry/main/install.sh').read().decode())" | sh
```

Afterwards: switch the printer off, put a finger on the screen, switch it on, and the rescue system starts (touch interface, Wi-Fi, a web application, flash drives). Without the finger the printer starts as before. On the K1 family the screen is capacitive and is asked for a moment once the boot logo is up: switch on, then tap the screen while the logo shows (nocryboot 0.7; holding a finger on it from power-on is not reliable, since a capacitive chip can take a finger that is there while it starts for part of the empty screen).

<p><img src="docs/screenshots/rescue-k1.png" width="240" alt="nocry-rescue's home screen on a K1 (480x800)"> <img src="docs/screenshots/rescue-nebula.png" width="480" alt="nocry-rescue's home screen on a Nebula Pad (480x272)"></p>

<sub>nocry-rescue's home screen on a K1 and on a Nebula Pad, as its PC simulator draws it (`nocry-ui --sim`); the pairing code is made up.</sub>

Why python3 and not `curl ... | sh`: python3 is on every Klipper printer and checks GitHub's certificate, while some Creality firmware has a program called `curl` that is not curl. The script downloads its files the same way (or with a real curl), and needs the printer's clock to be about right for the certificate check; a clock years behind is set from the network first where it can be. Where neither python3 with TLS nor a real curl exists, `sh install.sh --insecure` uses busybox `wget`, which does not check certificates.

The script (`install.sh`, readable in a minute) checks the board before it writes anything: the loader on it must be Creality's or an earlier nocryboot, the partitions must be where the new loader looks for them, and the downloads must match the size and SHA-256 GitHub lists for the release. It says what it is about to do and asks. Creality's loader is kept on the board; every write is read back, and a loader that does not read back right is replaced by the one that was there. Firmware, settings and the identity record are not touched. `sh install.sh --check` only looks. To undo it from a computer: `nocry loader --factory --yes` and `nocry rescue --remove`. Take a backup first if you can.

State: tested against copies of a Nebula Pad's and a K1 Max's storage (the result starts the rescue system in the emulator and is recognised by `nocry loader`), under the busybox shell the firmware has. **Not yet run on a printer.** Needs release 0.2.0-beta.3 or later (the first with the K1 family's rescue image and nocryboot 0.6). K1-family printers on Creality's newer firmware line for the CFS-C upgrade (Linux 5.10) are handled too (seen in an emulator, not yet on a printer); firmware trials there need the success report that the k1-cfsc-fix overlay provides.

## What it does

- Loads its own SPL and second stage through the SoC's USB boot mode (hold BOOT, tap RESET). No blobs: both are built from GPL U-Boot source with the patches in `tools/burner-build`.
- Boots a small recovery Linux from RAM (`tools/recovery-build`) that offers a fastboot service, adb and a USB serial console. The PC never opens a disk device, so no raw-disk privileges are needed.
- **Back up** the whole eMMC to a file, verified by hashes computed on the board (about 5 minutes for 7.3 GiB).
- **Restore** a backup; only the parts that differ are written.
- **Install firmware** from a Creality `.ingenic` package or an unpacked OTA: repair in place (keep data) or clean install. Handles a completely blank board, generating a serial number and MAC address if needed.
- **Convert** within a family: between Nebula-based models (retail Nebula Pad, Ender-3 V3 KE, CR-10 SE, Ender-5 Max) by installing the other model's firmware, or which K1-family printer a K1 mainboard is set up for.
- **Switch the active firmware slot** (A/B) and **factory reset**.
- **Install to the other slot**: put a second firmware version of the same printer type beside the running one, then choose which starts. Both test boards have been started from slot B.
- **Copy a slot**: copy the firmware of slot A into slot B or the other way round, verified (about 40 seconds), from the Switch Active Slot window or with `nocry copy-slot a --yes`.
- **Secure erase**: a factory reset that also destroys the old settings and files, using the storage chip's secure erase where it has one (it does on the Nebula Pad), then checks that every byte is zero. About 3 minutes.
- **Board log**: read the recovery system's kernel log from the window or with `nocry boot-log`.
- **Rebuild a blank board** from an update file or the list: the bootloader and partition table that update files lack are fetched once from Creality's factory package and checksum-verified.
- **nocryboot**, an open replacement for the board's boot loader (Advanced, "Boot loader…", or `nocry loader`): built from public source, it does what Creality's does and adds a way out of trouble. If a firmware slot is damaged it starts the other one; if neither can be started it puts the board in USB boot mode by itself, so no BOOT button is needed to repair it. Creality's loader is kept on the board and can be put back. Tested on a Nebula Pad and a K1 mainboard. See [`tools/nocryboot-build`](tools/nocryboot-build/README.md).
- **nocry-rescue**, recovery without a computer (Nebula Pad and K1 families, with nocryboot): hold a finger on the screen while switching the board on (K1: tap the screen while the boot logo shows) and a small rescue system starts from the board's own storage, with a touch interface. It joins Wi-Fi or opens its own access point (with a QR code for a phone), installs firmware from the internet or from a USB flash drive, backs up and restores the storage to a flash drive, switches and copies slots, repairs file systems and resets, and can be reached by web pages, and by nocry over the network, adb or SSH once those are turned on at the screen. It is stored where firmware updates and factory resets do not reach (`nocry rescue --install`), and it can update itself and the boot loader from this project's releases. See [`tools/recovery-build`](tools/recovery-build/README.md).
- **Controller chips** (`nocry mcu`, the window's Advanced tab, and nocry-rescue): back up the printer's mainboard, tool head and bed microcontrollers (each as Creality's program file and as a whole image with Creality's boot loader) and restore them from backups, from a Creality firmware file or from the firmware on the board. A K1 mainboard chip is written whole over its debug port, also when its loader is gone. Reading and writing through the loader have run on a K1 mainboard chip; the rest only against simulated chips so far. See [`docs/mcu.md`](docs/mcu.md).
- **Firmware on trial** (`nocry slots --set b --try 3`, needs nocryboot): the chosen slot gets a number of starts to come up; if it never does, the board returns to the other slot by itself.
- **nocry boot logo**: the picture of the first seconds after power-on comes from nocry's own open program instead of Creality's (default when installing firmware on the Nebula Pad family; untick it to keep the Creality logo, or switch later under Advanced, "Boot logo…"). Creality's is kept on the board.
- **Advanced**: back up, restore or erase a single partition; edit the serial number, MAC address and model; erase the entire storage.
- **Pick firmware from a list**: versions published by Creality for the supported printers, downloaded and checksum-verified, or use a local update file (`*_ota_img_V*.img`), `.ingenic` package or folder.
- **Shell access**: the window shows whether `adb` and the USB serial console are available on the running recovery and gives the exact command for each.

## Layout

| Path | What |
|---|---|
| `host/core` | `nocry-core`, the Rust library: USB boot loader, fastboot client, image formats, GPT, `sn_mac`, backup/restore/install engines |
| `host/cli` | the `nocry` command-line tool |
| `host/ffi` | C interface to the library (`nocry.h`) |
| `gui` | Qt 6 Widgets front end |
| `tools/burner-build` | reproducible Docker build of the SPL and U-Boot stages (fastboot, USB disk) |
| `rtos` | nocry-rtos, the open boot logo image (bare metal, no FreeRTOS) |
| `tools/nocryboot-build` | nocryboot, the open boot loader for the eMMC: [what it is and how it works](tools/nocryboot-build/README.md), reproducible build |
| `tools/nocryboot-analysis`, `tools/rtos-analysis` | emulator harnesses that compare Creality's loader and boot logo image with ours, register access by register access |
| `tools/rtos-build`, `rtos` | the boot logo program (source and build) |
| `tools/get-images.sh`, `tools/build-images.sh` | download the board images above, or build all of them in one go |
| `tools/recovery-build` | the recovery Linux and nocry-rescue (touch interface, Wi-Fi, web pages, flash drives): [what they are and how they fit together](tools/recovery-build/README.md), reproducible build |
| `tools/splhdr` | generator for the SPL parameter header (DDR settings) |
| `docs` | findings and design notes: USB boot protocol, `sn_mac`, `.ingenic` packages, restore logic, fastboot/recovery design, GUI plan, NebulaOS, the printer's controller chips |

## Building

Everything is built from this repository. There are two halves, and a working nocry needs both:

```sh
# 1. What runs on the board: USB boot stages, the nocryboot loader, the boot logo program,
#    the recovery Linux, nocry-rescue. Not in git: compiled for the board's processor from
#    upstream U-Boot, Linux and Buildroot at pinned revisions plus the patches here.
tools/get-images.sh                # downloads the set GitHub built from these sources (seconds)
tools/get-images.sh --build        # or: build it yourself (Docker, about an hour the first time)

# 2. What runs on your computer.
(cd host && cargo build --release) # the nocry CLI: host/target/release/nocry
cmake -S gui -B gui/build -DCMAKE_BUILD_TYPE=Release && cmake --build gui/build -j   # GUI (Qt 6)
```

- **Downloading** needs curl and tar. The set comes from this project's `board-images` pre-release, which the workflow of the same name replaces whenever the sources of the images change; every file is checked against the checksum list inside the set. It lands in `images/`. `tools/get-images.sh v0.1.0-alpha.4` fetches the set of a release instead.
- **Building** needs Docker, git and python3 with Pillow, about 10 GB of disk, and about an hour the first time (later runs only redo what changed). The results land under `tools/*/out` and are preferred over a downloaded set. Each part has its own script (`tools/burner-build`, `nocryboot-build`, `rtos-build`, `recovery-build`) if you want only one. Used and tested on Linux. On macOS it should work with Docker Desktop but has not been tried: the containers run emulated on Apple silicon (slow), and the work folder must be on a case-sensitive volume (the script says how to make one).
- **Without step 1** nocry still starts, but it has nothing to send to a board: no USB boot, no boot loader or boot logo to install.

On Linux a udev rule is needed so a normal user can open the USB devices. The window offers to install it on first run (one password prompt); by hand, copy `host/contrib/60-nocry.rules` into `/etc/udev/rules.d/`. See `host/README.md` for the command-line tool and `gui/README.md` for the GUI.

## Windows driver

Windows does not let a program talk to a USB device until a driver is assigned to it. nocry uses WinUSB, which is part of Windows, so no driver code is installed; `host/contrib/windows/nocry.inf` only names the board's USB IDs.

Windows accepts such a file only when it is signed by a publisher the computer trusts, and nocry has no bought signing certificate. So `install-driver.ps1` (run by "Set up driver…" in the window, or by hand from an administrator PowerShell) creates a certificate on your computer, signs the file once, adds the certificate to the computer's trusted lists and then destroys the certificate's private key, so nothing else can ever be signed with it. `install-driver.ps1 -Uninstall` removes the driver package and the certificate again; uninstalling nocry does not.

A GitHub Actions job (`windows-driver`) checks on a current Windows that the package is accepted, can be installed twice, and uninstalls cleanly.

## Safety

- The bootrom loader only sends requests 0x00–0x05; the stages are built without eFuse code.
- Destructive actions are dry runs or ask for confirmation first, and save the partition table, slot record and identity to the PC before writing.
- Boards with secure boot (the 2025 K1C, X2600E) are out of scope. A board whose processor is not in the X2000 family is refused before anything is sent to it. Secure boot itself cannot be queried, so an X2000 board with it enabled shows up as a loader that never starts, and nocry says so.
- Changing a board's serial number or MAC address, or copying another board's identity, is possible and is your responsibility.

## Credits and licence

Built on the work of [ballaswag/ingenic-usbboot](https://github.com/ballaswag/ingenic-usbboot), [k1-debian](https://github.com/k1-debian) (U-Boot and Linux trees for these boards) and [Ingenic-community](https://github.com/Ingenic-community). Not affiliated with Creality or Ingenic.

GPL-2.0-or-later. See `LICENSE`.
