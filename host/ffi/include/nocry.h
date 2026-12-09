/* C interface to nocry-core (see host/ffi). Strings are UTF-8; every char* returned by the
 * library must be released with nocry_string_free(). Functions that talk to the board block:
 * call them from a worker thread. One device operation at a time. */
#ifndef NOCRY_H
#define NOCRY_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { NOCRY_EVENT_LOG = 0, NOCRY_EVENT_PROGRESS = 1, NOCRY_EVENT_PROGRESS_END = 2 };

/* text: the log line, or the step name for progress; note: rate/eta text for progress.
 * Called on the thread that runs the operation. */
typedef void (*nocry_event_cb)(int kind, const char *text, uint64_t done, uint64_t total,
                               const char *note, void *user);
void nocry_set_event_callback(nocry_event_cb cb, void *user);

/* Where the stage1/stage2 images and the recovery image are (NULL keeps the default search). */
void nocry_set_paths(const char *images_dir, const char *recovery_image);

/* Cheap USB scan. {"state":"none|usb-boot|fastboot|recovery|uboot-disk","port":"1-7"} */
char *nocry_board_state_json(void);

/* Boots the recovery if needed (RAM only) and reads identity, slot and partitions.
 * {"ok":true,...} or {"ok":false,"error":"..."} */
char *nocry_device_info_json(void);

/* Full-disk backup to output_path (+ .sha256). Boots the recovery if needed; the board is only
 * read. {"ok":true,"sha256":"...","bytes":N,"seconds":S} or {"ok":false,"cancelled":bool,"error":"..."} */
char *nocry_backup_json(const char *output_path, int verify, int overwrite);

/* Plan (execute=0) or carry out (execute=1) a firmware installation from os_path: a .ingenic
 * file, or a folder with xImage, rootfs.squashfs and zero.bin.
 * keep_data=1: repair (identity, settings, files, other slot kept); 0: clean install (data
 * partitions erased, identity kept). safety_dir: where to save the first 3 MiB before writing
 * (NULL: no copy). Returns the plan/result; "bytes_to_write":0 means nothing to do. */
char *nocry_install_json(const char *os_path, int keep_data, int execute, const char *safety_dir);

/* The two system slots: {"ok":true,"active":"a|b","a":{"bootable":bool,"firmware_name":"...",
 * "firmware_version":"..."},"b":{...}}. Reads the board (boots the recovery if needed). */
char *nocry_slots_json(void);

/* Make slot "a" or "b" start at the next power-on. Refuses a slot without a complete system.
 * Returns the same JSON as nocry_slots_json with the new state. */
char *nocry_set_active_slot_json(const char *slot, const char *safety_dir);

/* Set slot "a" or "b" active on trial (as `nocry slots --set X --try N`): unless the booted system
 * reports success within `tries` starts (1-9), nocryboot returns to the other slot. The core refuses
 * when the loader does not count starts, the slot holds NebulaOS, the other slot is incomplete, or the
 * success script cannot be stored in rootfs_data. Returns the slots JSON.
 * The slots JSON also carries "loader_counts":bool, "note":"nocryboot's note in ota, or empty" and, per
 * slot, "trial_a"/"trial_b": "" when a trial of that slot is possible as far as the slots tell, else
 * "incomplete|loader|nebulaos|other", with the core's message in "trial_a_why"/"trial_b_why". */
char *nocry_start_trial_json(const char *slot, int tries);

/* Copy the firmware of slot `from` ("a"|"b") into the other slot, verified. The active slot,
 * settings and identity are not changed. Returns the slots JSON with the new state. */
char *nocry_copy_slot_json(const char *from, const char *safety_dir);

/* Factory reset: blank the data partitions the firmware recreates on first boot (rootfs_data,
 * and userdata unless keep_userdata). execute=0 only checks. Firmware, slots and identity stay.
 * {"ok":true,"partitions":[{"name":..,"size":..}],"bytes_to_write":N,"executed":bool} */
char *nocry_factory_reset_json(int keep_userdata, int execute, const char *safety_dir);

/* Restore a full backup image. execute=0: quick check (size, valid backup, whose identity).
 * execute=1: check the file against its .sha256 if present, then make the board identical to
 * it (only differing parts written, verified). A backup of a different board is refused
 * unless allow_identity_change. Fields: image_model, device_model, image_sn_tail,
 * device_sn_tail, different_board, has_checksum, bytes_differed, bytes_written, executed. */
char *nocry_restore_backup_json(const char *image_path, int execute, int allow_identity_change, const char *safety_dir);

/* The list of downloadable firmware: {"ok":true,"built":"YYYY-MM-DD","updated":bool,
 * "models":[{"key":"NEBULA","name":"Retail Nebula Pad","firmwares":[{"version","file","size",
 * "released","url","downloaded":bool,"notes":[...]}]}]}. refresh=1 asks Creality's server
 * first and saves the result in data_dir. */
char *nocry_catalog_json(const char *data_dir, int refresh);

/* Download one firmware into <data_dir>/firmware, verify it, reuse an existing verified copy.
 * Cancellable. {"ok":true,"path":"..."} */
char *nocry_download_firmware_json(const char *url, const char *file, uint64_t size, const char *data_dir);

/* Shell access to the running recovery, as far as this computer can tell:
 * {"adb_installed":bool,"adb_ready":bool,"adb_serial":"...","adb_state":"...","console_port":"..."}
 * serial: the board's serial number (may be NULL). Runs `adb devices`; call from a worker thread. */
char *nocry_shell_status_json(const char *serial);

/* Advanced. All return {"ok":true,"name","bytes","bytes_written","sha256"} or {"ok":false,"error"}.
 * Writes are verified; a copy of the first 3 MiB goes to safety_dir first (NULL: none). */
char *nocry_partition_backup_json(const char *name, const char *out_path);   /* + out_path.sha256 */
char *nocry_partition_restore_json(const char *name, const char *file, const char *safety_dir);
char *nocry_partition_erase_json(const char *name, const char *safety_dir);  /* fills with zeros */
char *nocry_erase_disk_json(const char *safety_dir);                         /* the board is blank afterwards */

/* Identity record. sn: 14 hex digits; mac: 12 hex digits (":" and "-" accepted); empty model
 * or board keep the current value. {"ok":true,"sn","mac","model","board"} */
char *nocry_set_identity_json(const char *sn, const char *mac, const char *model, const char *board, const char *safety_dir);
char *nocry_generate_identity_json(void);   /* {"ok":true,"sn":"...","mac":"..."}: random, valid pair */

/* Install into the inactive firmware slot only (same printer type as the board); nothing else
 * is touched. Same JSON as nocry_install_json plus "target_slot":"a|b". */
/* As nocry_install_json, with the printer type (model) and mainboard revision to write into the
 * identity record; NULL or "" lets nocry decide. When it cannot (firmware for several printer
 * types on a board that does not say which it is), the result has no plan but
 * "need_choice":"model"|"mainboard" and "choices":[{"value":"CR-K1","name":"K1"},...]: ask the
 * user and call again. Both results also carry "family", "mainboard_before", "mainboard_after"
 * and "firmware_supports":[{"model","name","mainboards":[...]}]. */
char *nocry_install2_json(const char *os_path, int keep_data, int execute, const char *safety_dir,
                          const char *model, const char *mainboard);

char *nocry_install_slot_json(const char *os_path, int execute, const char *safety_dir);

/* The install calls with a choice of boot logo (the splash of the first seconds after power-on):
 * 0 = nocry's on board families where it is proven, 1 = nocry's, 2 = the firmware's own (Creality logo).
 * The reports gain "nocry_picture":bool. The firmware's own image is kept on the board. */
char *nocry_install3_json(const char *os_path, int keep_data, int execute, const char *safety_dir,
                          const char *model, const char *mainboard, int picture);
char *nocry_install_slot2_json(const char *os_path, int execute, const char *safety_dir, int picture);

/* Boot logo of the installed slots. want: -1 = report, 0/1/2 as above; applies to every slot with firmware.
 * {"ok":true,"a":"nocry|firmware|none","b":"...","a_kept":bool,"b_kept":bool,"proven":bool,"available":bool,"changed":bool} */
char *nocry_picture_json(int want, int execute);

/* Factory reset that also makes old settings and files unrecoverable.
 * {"ok":true,"bytes":N,"partitions":[{"name":"userdata","method":"secure-discard|discard|overwrite"}]} */
char *nocry_secure_wipe_json(const char *safety_dir);

/* The board's first-stage boot loader. action: 0 = report, 1 = install nocryboot (a factory loader is
 * kept on the board first), 2 = put the factory loader back. file (may be NULL): a factory loader, or a
 * backup image holding one. Nothing is written unless execute is non-zero.
 * {"ok":true,"kind":"factory|nocryboot|unknown","loader":"text","factory_kept":bool,"available":"text",
 *  "up_to_date":bool,"blocked":"why nocryboot cannot be installed, or empty","counts":bool,"door":bool,
 *  "changed":bool,"executed":bool} */
char *nocry_loader_json(int action, const char *file, int execute, const char *safety_dir);

/* The board's log of its current (recovery) or previous start: {"ok":true,"kind":"recovery|previous","text":"..."} */
char *nocry_boot_log_json(void);

/* Boards running nocry-rescue on the local network (docs/nocry-rescue.md). Waits wait_ms for answers.
 * {"ok":true,"boards":[{"name":"nocry-rescue","address":"192.168.77.1","port":5560,"found_by":"mdns|access-point"}]} */
char *nocry_net_discover_json(int wait_ms);

/* Pair with the board at address ("host" or "host:port") using the code on its screen. On success every
 * later call works on that board over the network and nocry_board_state_json reports
 * {"state":"network","address":"...","reachable":bool}. address NULL: back to USB.
 * {"ok":true,"connected":bool,"address","product","service"} or {"ok":false,"error":"..."} */
char *nocry_net_connect_json(const char *address, const char *code);

/* The Wi-Fi of a board running nocry-rescue (over the network, or its recovery service on USB).
 * action 0: report {"ok":true,"mode":"ap|client|joining|none","ssid","address","source":"saved|chosen|
 *   fallback|failed:<name>","networks":[{"ssid","signal":dBm,"secured":bool}],"saved_from","saved_names",
 *   "over_network":bool}
 * action 1: join ssid with password ("" or NULL: open network); action 2: open the board's own network.
 *   The board answers, then changes two seconds later; it returns to its own network if a join fails.
 *   When nocry was connected over the network, that pairing is dropped: call action 3 next.
 *   {"ok":true,"changing":true,"over_network":bool}
 * action 3: look for the board on the networks this computer is on (up to 3 minutes, cancellable) and pair
 *   again with the code used before. {"ok":true,"address":"..."} */
char *nocry_wifi_json(int action, const char *ssid, const char *password);

/* The rescue image stored on the board (started by nocryboot when the screen is held at power-on:
 * 0.4 or later on the Nebula Pad family, 0.6 or later on the K1 family, where the screen is touched
 * while the boot picture shows). action 0: report; 1: install image (NULL: nocry-rescue.uImage, or
 * nocry-rescue-k1.uImage for a K1-family board, among the board images), verified; 2: remove.
 * {"ok":true,"stored":"yes|damaged|no","copies":0..2,"loader_old":bool,"image":"path action 1 would use, or empty"} */
char *nocry_rescue_json(int action, const char *image);

/* Repair actions run by the board itself (recovery or rescue system; as `nocry board ...`). verb:
 * "health": {"ok":true,"chip","wear_a","wear_b","spare","data_state":"readable|...","data_total_mb",
 *            "data_used_mb","data_free_mb"}
 * "check":  fsck; arg "data" (userdata) or "settings" (rootfs_data). A job on the board, waited for;
 *           cancellable. {"ok":true,"message":"the board's verdict"}
 * "ls":     arg = folder of the data partition ("" or "/": its root). {"ok":true,"entries":[{"name","dir":bool,"size"}]}
 * "get":    arg = file of the data partition, saved to `file` (up to 32 MiB). {"ok":true,"bytes":N}
 * "put":    local `file` stored as arg (replaces a file of that name; up to 32 MiB). {"ok":true,"bytes":N}
 * "rm":     arg = file or empty folder to delete. {"ok":true}
 * "bundle": arg "logs" or "config": a tar.gz saved to `file`. {"ok":true,"bytes":N}
 * Errors: {"ok":false,"cancelled":bool,"error":"..."} */
char *nocry_board_json(const char *verb, const char *arg, const char *file);

/* The printer's controller chips: mcu0 (mainboard), noz0 (tool head), bed0 (bed); as `nocry mcu ...`.
 * A chip has two kinds of file: its program as Creality ships it (<loader ID>-<version>.bin) and a
 * whole image of its flash, Creality's boot loader included (<loader ID>-<version>-full.bin).
 * flags: bit 0 = write (without it "restore" and "firmware" only say what they would do),
 *        bit 1 = do not save a chip's flash before writing it.
 * verb:
 * "scan":     {"ok":true,"active":"a|b","chips":[{"chip","loader","app","kind","read":"swd|loader|no",
 *             "write":"full|program","state","fw_a","fw_b"}]}   fw_a/fw_b: the program version each
 *             slot's firmware carries for the chip. "loader" is empty for a chip that only answers
 *             on its debug port.
 * "backup":   chip (a name, or "all"/NULL) into the folder `path`, two files each, never over a file
 *             that holds something else. {"ok":true,"saved":[{"chip","loader","app","method","full",
 *             "program","unchanged":bool}]}
 * "files":    what `path` offers, no board needed: a file, a folder of backups, or a Creality firmware
 *             file (.img, .ingenic, unpacked). {"ok":true,"files":[{"model","loader","app",
 *             "kind":"full|program","bytes","name","origin"}]}
 * "restore":  chip (or "all") from `path` as for "files"; option = the printer's model folder inside
 *             a firmware (NULL: from the board's record). A whole image is preferred; a chip that
 *             holds no loader gets Creality's loader from a whole image in the same folder.
 * "firmware": chip (or "all") from the firmware of a slot on the board: option "a", "b" or NULL (active).
 *             Both: {"ok":true,"executed":bool,"items":[{"chip","have","app","origin","whole":bool,
 *             "note","result","saved","failed":bool}]}   note: why nothing is written for that chip;
 *             result: what was done, or the error (failed); saved: the file with the chip's flash
 *             as it was (in save_dir). After a failure the remaining chips are left alone.
 * "undo":     put back what the board saved before the last write of `chip`. {"ok":true,"message"}
 * Errors: {"ok":false,"cancelled":bool,"error":"..."} */
char *nocry_mcu_json(const char *verb, const char *chip, const char *path, const char *option, const char *save_dir, int flags);

/* Ask the running operation to stop at its next safe point (callable from any thread). */
void nocry_cancel(void);

void nocry_string_free(char *s);

#ifdef __cplusplus
}
#endif
#endif
