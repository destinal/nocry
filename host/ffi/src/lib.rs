//! C interface to nocry-core for the Qt front end (see include/nocry.h).

use nocry_core::events::{self, Event};
use nocry_core::session::{self, BoardKind, Via};
use std::ffi::{c_char, c_int, c_void, CStr, CString};

type EventCb = extern "C" fn(c_int, *const c_char, u64, u64, *const c_char, *mut c_void);

struct UserPtr(*mut c_void);
// The front end promises its callback and user pointer are usable from the worker thread.
unsafe impl Send for UserPtr {}
unsafe impl Sync for UserPtr {}

fn cstr(s: &str) -> CString {
    CString::new(s.replace('\0', " ")).unwrap()
}

fn out(s: String) -> *mut c_char {
    cstr(&s).into_raw()
}

fn esc(s: &str) -> String {
    let mut o = String::with_capacity(s.len() + 2);
    for c in s.chars() {
        match c {
            '"' => o.push_str("\\\""),
            '\\' => o.push_str("\\\\"),
            '\n' => o.push_str("\\n"),
            '\r' => o.push_str("\\r"),
            '\t' => o.push_str("\\t"),
            c if (c as u32) < 0x20 => o.push_str(&format!("\\u{:04x}", c as u32)),
            c => o.push(c),
        }
    }
    o
}

#[no_mangle]
pub extern "C" fn nocry_set_event_callback(cb: Option<EventCb>, user: *mut c_void) {
    let Some(cb) = cb else { return };
    let user = UserPtr(user);
    events::set_sink(move |e| {
        let u = &user;
        let empty = cstr("");
        match e {
            Event::Log(l) => cb(0, cstr(&l).as_ptr(), 0, 0, empty.as_ptr(), u.0),
            Event::Progress { what, done, total, note } => {
                cb(1, cstr(&what).as_ptr(), done, total, cstr(&note).as_ptr(), u.0)
            }
            Event::ProgressEnd => cb(2, empty.as_ptr(), 0, 0, empty.as_ptr(), u.0),
        }
    });
}

/// # Safety
/// Pointers must be NULL or valid NUL-terminated strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_set_paths(images_dir: *const c_char, recovery_image: *const c_char) {
    if !images_dir.is_null() {
        std::env::set_var("NOCRY_IMAGES", CStr::from_ptr(images_dir).to_string_lossy().as_ref());
    }
    if !recovery_image.is_null() {
        std::env::set_var("NOCRY_RECOVERY", CStr::from_ptr(recovery_image).to_string_lossy().as_ref());
    }
}

#[no_mangle]
pub extern "C" fn nocry_board_state_json() -> *mut c_char {
    let r = std::panic::catch_unwind(session::board_state);
    out(match r {
        Ok(Ok(s)) => {
            let k = match s.kind {
                BoardKind::None => "none",
                BoardKind::UsbBoot => "usb-boot",
                BoardKind::Fastboot => "fastboot",
                BoardKind::Recovery => "recovery",
                BoardKind::UbootDisk => "uboot-disk",
                BoardKind::Unsupported => "unsupported",
                BoardKind::Network => "network",
            };
            if s.kind == BoardKind::Network {
                return out(format!("{{\"state\":\"network\",\"address\":\"{}\",\"reachable\":{}}}", esc(&s.port), network_alive()));
            }
            format!("{{\"state\":\"{k}\",\"port\":\"{}\"}}", esc(&s.port))
        }
        Ok(Err(e)) => format!("{{\"state\":\"error\",\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"state\":\"error\",\"error\":\"internal error\"}".into(),
    })
}

fn wifi_json(w: &session::WifiStatus) -> String {
    let nets: Vec<String> = w
        .networks
        .iter()
        .map(|(n, s, l)| format!("{{\"ssid\":\"{}\",\"signal\":{s},\"secured\":{l}}}", esc(n)))
        .collect();
    format!(
        "{{\"ok\":true,\"mode\":\"{}\",\"ssid\":\"{}\",\"address\":\"{}\",\"source\":\"{}\",\"networks\":[{}],\
         \"saved_from\":\"{}\",\"saved_names\":\"{}\",\"over_network\":{}}}",
        esc(&w.mode), esc(&w.ssid), esc(&w.address), esc(&w.source), nets.join(","), esc(&w.saved_from), esc(&w.saved_names), w.over_network
    )
}

fn fail_json(e: &anyhow::Error) -> String {
    let m = format!("{e:#}");
    format!("{{\"ok\":false,\"cancelled\":{},\"error\":\"{}\"}}", m.contains("cancelled"), esc(&m))
}

/// # Safety
/// Pointers must be NULL or valid NUL-terminated strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_wifi_json(action: c_int, ssid: *const c_char, password: *const c_char) -> *mut c_char {
    let text = |p: *const c_char| if p.is_null() { String::new() } else { CStr::from_ptr(p).to_string_lossy().into_owned() };
    let (ssid, password) = (text(ssid), text(password));
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| -> anyhow::Result<String> {
        match action {
            0 => Ok(wifi_json(&session::wifi_status()?)),
            1 | 2 => {
                let over = session::network_board().is_some();
                session::wifi_change(if action == 1 { Some(ssid.as_str()) } else { None }, &password)?;
                Ok(format!("{{\"ok\":true,\"changing\":true,\"over_network\":{over}}}"))
            }
            3 => {
                let addr = session::refind_network_board(std::time::Duration::from_secs(180))?;
                Ok(format!("{{\"ok\":true,\"address\":\"{}\"}}", esc(&addr)))
            }
            _ => anyhow::bail!("unknown action"),
        }
    });
    out(match r {
        Ok(Ok(j)) => j,
        Ok(Err(e)) => fail_json(&e),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// The network board is asked whether it is still there at most every few seconds: the
/// front end polls the state every second.
fn network_alive() -> bool {
    static LAST: std::sync::Mutex<Option<(std::time::Instant, bool)>> = std::sync::Mutex::new(None);
    let mut last = LAST.lock().unwrap();
    if let Some((when, alive)) = *last {
        if when.elapsed() < std::time::Duration::from_secs(if alive { 5 } else { 2 }) {
            return alive;
        }
    }
    let alive = session::network_board_reachable();
    *last = Some((std::time::Instant::now(), alive));
    alive
}

#[no_mangle]
pub extern "C" fn nocry_net_discover_json(wait_ms: c_int) -> *mut c_char {
    let r = std::panic::catch_unwind(|| nocry_core::discover::discover(std::time::Duration::from_millis(wait_ms.clamp(200, 10000) as u64)));
    out(match r {
        Ok(found) => {
            let boards: Vec<String> = found
                .iter()
                .map(|b| format!("{{\"name\":\"{}\",\"address\":\"{}\",\"port\":{},\"found_by\":\"{}\"}}", esc(&b.name), esc(&b.address), b.port, b.found_by))
                .collect();
            format!("{{\"ok\":true,\"boards\":[{}]}}", boards.join(","))
        }
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// # Safety
/// Pointers must be NULL or valid NUL-terminated strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_net_connect_json(address: *const c_char, code: *const c_char) -> *mut c_char {
    if address.is_null() {
        session::set_network_board(None);
        return out("{\"ok\":true,\"connected\":false}".into());
    }
    let address = CStr::from_ptr(address).to_string_lossy().into_owned();
    let code = if code.is_null() { String::new() } else { CStr::from_ptr(code).to_string_lossy().into_owned() };
    let r = std::panic::catch_unwind(|| session::connect_network_board(&address, &code));
    out(match r {
        Ok(Ok((product, version))) => format!(
            "{{\"ok\":true,\"connected\":true,\"address\":\"{}\",\"product\":\"{}\",\"service\":\"{}\"}}",
            esc(address.trim()), esc(&product), esc(&version)
        ),
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

#[no_mangle]
pub extern "C" fn nocry_device_info_json() -> *mut c_char {
    let r = std::panic::catch_unwind(|| {
        let soc = &nocry_core::bootrom::SOCS[0];
        session::device_info(soc, Via::Auto, test_target().as_ref())
    });
    out(match r {
        Ok(Ok(d)) => {
            let slot = |s: Option<&session::SlotInfo>| match s {
                Some(s) => format!(
                    "{{\"bootable\":{},\"firmware_name\":\"{}\",\"firmware_version\":\"{}\"}}",
                    s.bootable(), esc(&s.firmware_name), esc(&s.firmware_version)
                ),
                None => "null".into(),
            };
            let parts: Vec<String> = d
                .partitions
                .iter()
                .map(|(n, o, s)| format!("{{\"name\":\"{}\",\"offset\":{o},\"size\":{s}}}", esc(n)))
                .collect();
            format!(
                "{{\"ok\":true,\"access\":\"{}\",\"emmc_bytes\":{},\"sn\":\"{}\",\"mac\":\"{}\",\"model\":\"{}\",\
                 \"model_description\":\"{}\",\"board\":\"{}\",\"identity_valid\":{},\"active_slot\":\"{}\",\
                 \"partitions\":[{}],\"slot_a\":{},\"slot_b\":{}}}",
                esc(&d.access),
                d.emmc_bytes,
                esc(&d.sn),
                esc(&d.mac),
                esc(&d.model),
                esc(&d.model_description),
                esc(&d.board),
                d.identity_valid,
                esc(&d.active_slot),
                parts.join(","),
                slot(d.slots.as_ref().map(|s| &s.a)),
                slot(d.slots.as_ref().map(|s| &s.b))
            )
        }
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// # Safety
/// `output_path` must be a valid NUL-terminated UTF-8 path.
#[no_mangle]
pub unsafe extern "C" fn nocry_backup_json(output_path: *const c_char, verify: c_int, overwrite: c_int) -> *mut c_char {
    let path = std::path::PathBuf::from(CStr::from_ptr(output_path).to_string_lossy().as_ref());
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| {
        session::backup(&nocry_core::bootrom::SOCS[0], Via::Auto, &path, verify != 0, overwrite != 0)
    });
    out(match r {
        Ok(Ok(b)) => format!(
            "{{\"ok\":true,\"sha256\":\"{}\",\"bytes\":{},\"seconds\":{:.1}}}",
            b.sha256, b.bytes, b.seconds
        ),
        Ok(Err(e)) => {
            let msg = format!("{e:#}");
            format!("{{\"ok\":false,\"cancelled\":{},\"error\":\"{}\"}}", msg.contains("cancelled") || msg.contains("verification stopped"), esc(&msg))
        }
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

unsafe fn opt_path(p: *const c_char) -> Option<std::path::PathBuf> {
    if p.is_null() {
        None
    } else {
        Some(std::path::PathBuf::from(CStr::from_ptr(p).to_string_lossy().as_ref()))
    }
}

/// # Safety
/// `os_path` must be a valid NUL-terminated UTF-8 path; `safety_dir` NULL or likewise.
#[no_mangle]
pub unsafe extern "C" fn nocry_install_json(os_path: *const c_char, keep_data: c_int, execute: c_int, safety_dir: *const c_char) -> *mut c_char {
    nocry_install2_json(os_path, keep_data, execute, safety_dir, std::ptr::null(), std::ptr::null())
}

/// As nocry_install_json, with the printer type (`model`) and mainboard revision (`mainboard`)
/// to write into the identity record. Pass NULL or "" to let nocry decide; when it cannot, the
/// result has "need_choice":"model"|"mainboard" and "choices":[{"value","name"}] instead of a plan.
/// # Safety
/// All pointers must be NULL or valid NUL-terminated UTF-8 strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_install2_json(
    os_path: *const c_char, keep_data: c_int, execute: c_int, safety_dir: *const c_char, model: *const c_char, mainboard: *const c_char,
) -> *mut c_char {
    nocry_install3_json(os_path, keep_data, execute, safety_dir, model, mainboard, 2)
}

fn picture_choice(n: c_int) -> session::PictureChoice {
    match n {
        1 => session::PictureChoice::Nocry,
        2 => session::PictureChoice::Firmware,
        _ => session::PictureChoice::Default,
    }
}

/// Like nocry_install2_json, with the boot logo: 0 = nocry's where proven on the board
/// family's screens, 1 = nocry's, 2 = the firmware's own.
/// # Safety
/// All pointers must be NULL or valid NUL-terminated UTF-8 strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_install3_json(
    os_path: *const c_char, keep_data: c_int, execute: c_int, safety_dir: *const c_char, model: *const c_char, mainboard: *const c_char,
    picture: c_int,
) -> *mut c_char {
    let os = opt_path(os_path).unwrap_or_default();
    let safety = opt_path(safety_dir);
    let text = |p: *const c_char| if p.is_null() { None } else { Some(CStr::from_ptr(p).to_string_lossy().to_string()) };
    let (model, mainboard) = (text(model), text(mainboard));
    // development/self-test hook: operate on an image file instead of a board
    let target = std::env::var("NOCRY_TEST_TARGET").ok().map(std::path::PathBuf::from);
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| {
        session::install(
            &nocry_core::bootrom::SOCS[0], Via::Auto, &os, keep_data != 0, execute != 0, safety.as_deref(), target.as_ref(),
            model.as_deref(), mainboard.as_deref(), picture_choice(picture),
        )
    });
    install_json(r)
}

fn install_json(r: std::thread::Result<anyhow::Result<session::InstallReport>>) -> *mut c_char {
    out(match r {
        Ok(Ok(i)) => {
            let notes: Vec<String> = i.notes.iter().map(|n| format!("\"{}\"", esc(n))).collect();
            let choices: Vec<String> = i.choices.iter().map(|(v, n)| format!("{{\"value\":\"{}\",\"name\":\"{}\"}}", esc(v), esc(n))).collect();
            let supports: Vec<String> = i
                .firmware_supports
                .iter()
                .map(|(m, n, b)| {
                    let bs: Vec<String> = b.iter().map(|x| format!("\"{}\"", esc(x))).collect();
                    format!("{{\"model\":\"{}\",\"name\":\"{}\",\"mainboards\":[{}]}}", esc(m), esc(n), bs.join(","))
                })
                .collect();
            let extra = format!(
                ",\"family\":\"{}\",\"mainboard_before\":\"{}\",\"mainboard_after\":\"{}\",\"need_choice\":\"{}\",\"choices\":[{}],\"firmware_supports\":[{}]}}",
                esc(&i.family), esc(&i.mainboard_before), esc(&i.mainboard_after), esc(&i.need_choice), choices.join(","), supports.join(",")
            );
            let base = format!(
                "{{\"ok\":true,\"firmware_board\":\"{}\",\"firmware_version\":\"{}\",\"has_boot_area\":{},\
                 \"device_firmware\":\"{}\",\"model_before\":\"{}\",\"model_after\":\"{}\",\"identity_generated\":{},\
                 \"notes\":[{}],\"details\":\"{}\",\"bytes_to_write\":{},\"executed\":{},\"safety_copy\":\"{}\",\
                 \"model_before_name\":\"{}\",\"model_after_name\":\"{}\",\"firmware_name\":\"{}\",\"device_firmware_name\":\"{}\",\"blank_board\":{},\"target_slot\":\"{}\",\"nocry_picture\":{}}}",
                esc(&i.firmware_board), esc(&i.firmware_version), i.has_boot_area, esc(&i.device_firmware),
                esc(&i.model_before), esc(&i.model_after), i.identity_generated, notes.join(","), esc(&i.details),
                i.bytes_to_write, i.executed, esc(&i.safety_copy), esc(&i.model_before_name),
                esc(&i.model_after_name), esc(&i.firmware_name), esc(&i.device_firmware_name), i.blank_board, esc(&i.target_slot), i.nocry_picture
            );
            format!("{}{}", base.trim_end_matches('}'), extra)
        }
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

fn slots_json(r: std::thread::Result<anyhow::Result<session::Slots>>) -> *mut c_char {
    let one = |s: &session::SlotInfo| {
        format!(
            "{{\"bootable\":{},\"firmware_name\":\"{}\",\"firmware_version\":\"{}\"}}",
            s.bootable(), esc(&s.firmware_name), esc(&s.firmware_version)
        )
    };
    out(match r {
        Ok(Ok(s)) => {
            let trial = |x: &str| s.trial_refusal(x).unwrap_or_default();
            let (ta, tb) = (trial("a"), trial("b"));
            format!(
                "{{\"ok\":true,\"active\":\"{}\",\"a\":{},\"b\":{},\"loader_counts\":{},\"note\":\"{}\",\
                 \"trial_a\":\"{}\",\"trial_a_why\":\"{}\",\"trial_b\":\"{}\",\"trial_b_why\":\"{}\"}}",
                s.active, one(&s.a), one(&s.b), s.loader_counts, esc(&s.note.as_ref().map(|n| n.describe()).unwrap_or_default()),
                ta.0, esc(&ta.1), tb.0, esc(&tb.1)
            )
        }
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

fn test_target() -> Option<std::path::PathBuf> {
    std::env::var("NOCRY_TEST_TARGET").ok().map(std::path::PathBuf::from)
}

#[no_mangle]
pub extern "C" fn nocry_slots_json() -> *mut c_char {
    events::reset_cancel();
    slots_json(std::panic::catch_unwind(|| session::slots(&nocry_core::bootrom::SOCS[0], Via::Auto, test_target().as_ref())))
}

/// # Safety
/// `slot` must be "a" or "b" (NUL-terminated); `safety_dir` NULL or a valid path.
#[no_mangle]
pub unsafe extern "C" fn nocry_set_active_slot_json(slot: *const c_char, safety_dir: *const c_char) -> *mut c_char {
    let slot = CStr::from_ptr(slot).to_string_lossy().to_string();
    let safety = opt_path(safety_dir);
    events::reset_cancel();
    slots_json(std::panic::catch_unwind(|| {
        session::set_active_slot(&nocry_core::bootrom::SOCS[0], Via::Auto, &slot, safety.as_deref(), test_target().as_ref())
    }))
}

/// Set slot "a"/"b" active on trial for `tries` starts (1-9), as `nocry slots --set X --try N`.
/// # Safety
/// `slot` must be a valid NUL-terminated string.
#[no_mangle]
pub unsafe extern "C" fn nocry_start_trial_json(slot: *const c_char, tries: c_int) -> *mut c_char {
    let slot = CStr::from_ptr(slot).to_string_lossy().to_string();
    events::reset_cancel();
    slots_json(std::panic::catch_unwind(|| {
        session::start_trial(&nocry_core::bootrom::SOCS[0], Via::Auto, &slot, tries.clamp(0, 255) as u8, test_target().as_ref())
    }))
}

/// # Safety
/// `from` must be "a" or "b" (NUL-terminated); `safety_dir` NULL or a valid path.
#[no_mangle]
pub unsafe extern "C" fn nocry_copy_slot_json(from: *const c_char, safety_dir: *const c_char) -> *mut c_char {
    let from = CStr::from_ptr(from).to_string_lossy().to_string();
    let safety = opt_path(safety_dir);
    events::reset_cancel();
    slots_json(std::panic::catch_unwind(|| {
        session::copy_slot(&nocry_core::bootrom::SOCS[0], Via::Auto, &from, safety.as_deref(), test_target().as_ref())
    }))
}

/// The boot logo of the firmware slots. `want`: -1 = report, 0 = nocry's where proven,
/// 1 = nocry's, 2 = the firmware's own. Applies to every slot that holds firmware.
/// {"ok":true,"a":"nocry|firmware|none","b":...,"a_kept":bool,"b_kept":bool,"proven":bool,"available":bool,"changed":bool}
#[no_mangle]
pub extern "C" fn nocry_picture_json(want: c_int, execute: c_int) -> *mut c_char {
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| {
        let w = (want >= 0).then(|| picture_choice(want));
        session::set_picture(&nocry_core::bootrom::SOCS[0], Via::Auto, None, w, execute != 0, test_target().as_ref())
    });
    out(match r {
        Ok(Ok(x)) => {
            let k = |i: &session::PictureInfo| match i.kind {
                nocry_core::picture::Kind::Nocry => "nocry",
                nocry_core::picture::Kind::Firmware => "firmware",
                nocry_core::picture::Kind::None => "none",
            };
            format!(
                "{{\"ok\":true,\"a\":\"{}\",\"b\":\"{}\",\"a_kept\":{},\"b_kept\":{},\"proven\":{},\"available\":{},\"changed\":{}}}",
                k(&x.a), k(&x.b), x.a.firmware_kept, x.b.firmware_kept, x.proven, x.available, x.changed
            )
        }
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// The board's first-stage boot loader. `action`: 0 = report, 1 = install nocryboot,
/// 2 = put the factory loader back. `file` (may be NULL): a factory loader or a backup
/// image holding one. Without `execute` nothing is written.
/// # Safety
/// `file` and `safety_dir` must be NULL or valid NUL-terminated paths.
#[no_mangle]
pub unsafe extern "C" fn nocry_loader_json(action: c_int, file: *const c_char, execute: c_int, safety_dir: *const c_char) -> *mut c_char {
    let (file, safety) = (opt_path(file), opt_path(safety_dir));
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| {
        let soc = &nocry_core::bootrom::SOCS[0];
        let t = test_target();
        match action {
            1 => session::install_loader(soc, Via::Auto, None, safety.as_deref(), file.as_ref(), execute != 0, t.as_ref()),
            2 => session::restore_factory_loader(soc, Via::Auto, None, file.as_ref(), execute != 0, t.as_ref()),
            _ => session::loader_status(soc, Via::Auto, None, t.as_ref()),
        }
    });
    out(match r {
        Ok(Ok(x)) => {
            use nocry_core::loader::Kind;
            let kind = match x.on_board.kind {
                Kind::Factory => "factory",
                Kind::Nocryboot { .. } => "nocryboot",
                Kind::Unknown => "unknown",
            };
            let avail = x.available.as_ref().map(|a| a.describe()).unwrap_or_default();
            let same = x.available.as_ref() == Some(&x.on_board);
            format!(
                "{{\"ok\":true,\"kind\":\"{kind}\",\"loader\":\"{}\",\"factory_kept\":{},\"available\":\"{}\",\"up_to_date\":{same},\"blocked\":\"{}\",\"counts\":{},\"door\":{},\"changed\":{},\"executed\":{}}}",
                esc(&x.on_board.describe()), x.factory_kept, esc(&avail), esc(x.blocked.as_deref().unwrap_or("")), x.on_board.counts, x.on_board.door, x.changed, execute != 0
            )
        }
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// # Safety
/// `safety_dir` must be NULL or a valid NUL-terminated path.
#[no_mangle]
pub unsafe extern "C" fn nocry_factory_reset_json(keep_userdata: c_int, execute: c_int, safety_dir: *const c_char) -> *mut c_char {
    let safety = opt_path(safety_dir);
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| {
        session::factory_reset(&nocry_core::bootrom::SOCS[0], Via::Auto, keep_userdata != 0, execute != 0, safety.as_deref(), test_target().as_ref())
    });
    out(match r {
        Ok(Ok(x)) => {
            let parts: Vec<String> = x.partitions.iter().map(|(n, s)| format!("{{\"name\":\"{}\",\"size\":{s}}}", esc(n))).collect();
            format!("{{\"ok\":true,\"partitions\":[{}],\"bytes_to_write\":{},\"executed\":{}}}", parts.join(","), x.bytes_to_write, x.executed)
        }
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// # Safety
/// `image_path` must be a valid NUL-terminated path; `safety_dir` NULL or likewise.
#[no_mangle]
pub unsafe extern "C" fn nocry_restore_backup_json(image_path: *const c_char, execute: c_int, allow_identity_change: c_int, safety_dir: *const c_char) -> *mut c_char {
    let img = opt_path(image_path).unwrap_or_default();
    let safety = opt_path(safety_dir);
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| {
        session::restore_backup(&nocry_core::bootrom::SOCS[0], Via::Auto, &img, execute != 0, allow_identity_change != 0, safety.as_deref(), test_target().as_ref())
    });
    out(match r {
        Ok(Ok(x)) => format!(
            "{{\"ok\":true,\"image_model\":\"{}\",\"device_model\":\"{}\",\"image_sn_tail\":\"{}\",\"device_sn_tail\":\"{}\",\
             \"different_board\":{},\"has_checksum\":{},\"image_bytes\":{},\"bytes_differed\":{},\"bytes_written\":{},\"executed\":{}}}",
            esc(&x.check.image_model), esc(&x.check.device_model), esc(&x.check.image_sn_tail), esc(&x.check.device_sn_tail),
            x.check.different_board, x.check.has_checksum, x.check.image_bytes, x.bytes_differed, x.bytes_written, x.executed
        ),
        Ok(Err(e)) => {
            let m = format!("{e:#}");
            format!("{{\"ok\":false,\"cancelled\":{},\"error\":\"{}\"}}", m.contains("cancelled"), esc(&m))
        }
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

fn catalog_json(c: &nocry_core::catalog::Catalog, data_dir: &std::path::Path) -> String {
    let cache = data_dir.join("firmware");
    let models: Vec<String> = c
        .models
        .iter()
        .map(|m| {
            let fws: Vec<String> = m
                .firmwares
                .iter()
                .map(|f| {
                    let notes: Vec<String> = f.notes.iter().map(|n| format!("\"{}\"", esc(n))).collect();
                    format!(
                        "{{\"version\":\"{}\",\"file\":\"{}\",\"size\":{},\"released\":\"{}\",\"url\":\"{}\",\"downloaded\":{},\"notes\":[{}]}}",
                        esc(&f.version), esc(&f.file), f.size, esc(&f.released), esc(&f.url),
                        nocry_core::catalog::cached_path(&cache, &f.url, &f.file).exists(), notes.join(",")
                    )
                })
                .collect();
            format!("{{\"key\":\"{}\",\"name\":\"{}\",\"firmwares\":[{}]}}", esc(&m.key), esc(&m.name), fws.join(","))
        })
        .collect();
    format!("{{\"ok\":true,\"built\":\"{}\",\"updated\":{},\"models\":[{}]}}", esc(&c.built), c.updated, models.join(","))
}

/// The firmware list: the refreshed copy in `data_dir` if present, else the built-in one.
/// With refresh != 0, asks Creality's server first (needs internet; blocks).
/// # Safety
/// `data_dir` must be a valid NUL-terminated path.
#[no_mangle]
pub unsafe extern "C" fn nocry_catalog_json(data_dir: *const c_char, refresh: c_int) -> *mut c_char {
    let dir = opt_path(data_dir).unwrap_or_default();
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| -> anyhow::Result<String> {
        let c = if refresh != 0 { nocry_core::catalog::refresh(&dir)? } else { nocry_core::catalog::load(Some(&dir)) };
        Ok(catalog_json(&c, &dir))
    });
    out(match r {
        Ok(Ok(j)) => j,
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// Download a firmware into `<data_dir>/firmware` (verified by md5, reused if present).
/// {"ok":true,"path":"..."} or {"ok":false,"cancelled":bool,"error":"..."}
/// # Safety
/// All pointers must be valid NUL-terminated strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_download_firmware_json(url: *const c_char, file: *const c_char, size: u64, data_dir: *const c_char) -> *mut c_char {
    let url = CStr::from_ptr(url).to_string_lossy().to_string();
    let file = CStr::from_ptr(file).to_string_lossy().to_string();
    let dir = opt_path(data_dir).unwrap_or_default().join("firmware");
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| nocry_core::catalog::download(&url, &file, size, &dir));
    out(match r {
        Ok(Ok(p)) => format!("{{\"ok\":true,\"path\":\"{}\"}}", esc(&p.display().to_string())),
        Ok(Err(e)) => {
            let m = format!("{e:#}");
            format!("{{\"ok\":false,\"cancelled\":{},\"error\":\"{}\"}}", m.contains("cancelled"), esc(&m))
        }
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// How to get a shell on the running recovery: {"adb_installed":bool,"adb_ready":bool,
/// "adb_serial":"...","adb_state":"...","console_port":"..."}. Runs `adb devices` (blocks briefly).
/// # Safety
/// `serial` must be NULL or a valid NUL-terminated string.
#[no_mangle]
pub unsafe extern "C" fn nocry_shell_status_json(serial: *const c_char) -> *mut c_char {
    let serial = if serial.is_null() { String::new() } else { CStr::from_ptr(serial).to_string_lossy().to_string() };
    let s = std::panic::catch_unwind(|| session::shell_status(&serial)).unwrap_or_default();
    out(format!(
        "{{\"adb_installed\":{},\"adb_ready\":{},\"adb_serial\":\"{}\",\"adb_state\":\"{}\",\"console_port\":\"{}\"}}",
        s.adb_installed, s.adb_ready, esc(&s.adb_serial), esc(&s.adb_state), esc(&s.console_port)
    ))
}

fn part_json(r: std::thread::Result<anyhow::Result<session::PartReport>>) -> *mut c_char {
    out(match r {
        Ok(Ok(p)) => format!(
            "{{\"ok\":true,\"name\":\"{}\",\"bytes\":{},\"bytes_written\":{},\"sha256\":\"{}\"}}",
            esc(&p.name), p.bytes, p.bytes_written, esc(&p.sha256)
        ),
        Ok(Err(e)) => {
            let m = format!("{e:#}");
            format!("{{\"ok\":false,\"cancelled\":{},\"error\":\"{}\"}}", m.contains("cancelled"), esc(&m))
        }
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

unsafe fn text(p: *const c_char) -> String {
    if p.is_null() {
        String::new()
    } else {
        CStr::from_ptr(p).to_string_lossy().to_string()
    }
}

/// # Safety
/// Pointers must be valid NUL-terminated strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_partition_backup_json(name: *const c_char, out_path: *const c_char) -> *mut c_char {
    let (name, path) = (text(name), opt_path(out_path).unwrap_or_default());
    events::reset_cancel();
    part_json(std::panic::catch_unwind(|| session::partition_backup(&nocry_core::bootrom::SOCS[0], Via::Auto, &name, &path, test_target().as_ref())))
}

/// # Safety
/// Pointers must be valid NUL-terminated strings (`safety_dir` may be NULL).
#[no_mangle]
pub unsafe extern "C" fn nocry_partition_restore_json(name: *const c_char, file: *const c_char, safety_dir: *const c_char) -> *mut c_char {
    let (name, file, safety) = (text(name), opt_path(file).unwrap_or_default(), opt_path(safety_dir));
    events::reset_cancel();
    part_json(std::panic::catch_unwind(|| {
        session::partition_restore(&nocry_core::bootrom::SOCS[0], Via::Auto, &name, &file, safety.as_deref(), test_target().as_ref())
    }))
}

/// # Safety
/// Pointers must be valid NUL-terminated strings (`safety_dir` may be NULL).
#[no_mangle]
pub unsafe extern "C" fn nocry_partition_erase_json(name: *const c_char, safety_dir: *const c_char) -> *mut c_char {
    let (name, safety) = (text(name), opt_path(safety_dir));
    events::reset_cancel();
    part_json(std::panic::catch_unwind(|| session::partition_erase(&nocry_core::bootrom::SOCS[0], Via::Auto, &name, safety.as_deref(), test_target().as_ref())))
}

/// Zero the entire eMMC. The board is blank afterwards.
/// # Safety
/// `safety_dir` must be NULL or a valid NUL-terminated path.
#[no_mangle]
pub unsafe extern "C" fn nocry_erase_disk_json(safety_dir: *const c_char) -> *mut c_char {
    let safety = opt_path(safety_dir);
    events::reset_cancel();
    part_json(std::panic::catch_unwind(|| session::erase_disk(&nocry_core::bootrom::SOCS[0], Via::Auto, safety.as_deref(), test_target().as_ref())))
}

/// Write serial number, MAC address, model and mainboard (empty model/board keep the current).
/// {"ok":true,"sn","mac","model","board"}
/// # Safety
/// Pointers must be valid NUL-terminated strings (`safety_dir` may be NULL).
#[no_mangle]
pub unsafe extern "C" fn nocry_set_identity_json(sn: *const c_char, mac: *const c_char, model: *const c_char, board: *const c_char, safety_dir: *const c_char) -> *mut c_char {
    let (sn, mac, model, board, safety) = (text(sn), text(mac), text(model), text(board), opt_path(safety_dir));
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| {
        session::set_identity(&nocry_core::bootrom::SOCS[0], Via::Auto, &sn, &mac, &model, &board, safety.as_deref(), test_target().as_ref())
    });
    out(match r {
        Ok(Ok(i)) => format!(
            "{{\"ok\":true,\"sn\":\"{}\",\"mac\":\"{}\",\"model\":\"{}\",\"board\":\"{}\"}}",
            esc(i.sn()), esc(i.mac()), esc(i.model()), esc(i.board())
        ),
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// A fresh random identity: a locally administered MAC address and a matching serial number.
#[no_mangle]
pub extern "C" fn nocry_generate_identity_json() -> *mut c_char {
    let r = (|| -> anyhow::Result<(String, String)> {
        let mac = nocry_core::snmac::generate_mac()?;
        let sn = nocry_core::snmac::generate_sn(&mac, None)?;
        Ok((sn, mac))
    })();
    out(match r {
        Ok((sn, mac)) => format!("{{\"ok\":true,\"sn\":\"{sn}\",\"mac\":\"{mac}\"}}"),
        Err(e) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
    })
}

/// Plan (execute=0) or carry out an installation into the inactive slot only. Same JSON as
/// nocry_install_json, with "target_slot":"a|b".
/// # Safety
/// `os_path` must be a valid NUL-terminated path; `safety_dir` NULL or likewise.
#[no_mangle]
pub unsafe extern "C" fn nocry_install_slot_json(os_path: *const c_char, execute: c_int, safety_dir: *const c_char) -> *mut c_char {
    nocry_install_slot2_json(os_path, execute, safety_dir, 2)
}

/// Like nocry_install_slot_json, with the boot logo choice (see nocry_install3_json).
/// # Safety
/// `os_path` must be a valid NUL-terminated path; `safety_dir` NULL or likewise.
#[no_mangle]
pub unsafe extern "C" fn nocry_install_slot2_json(os_path: *const c_char, execute: c_int, safety_dir: *const c_char, picture: c_int) -> *mut c_char {
    let (os, safety) = (opt_path(os_path).unwrap_or_default(), opt_path(safety_dir));
    events::reset_cancel();
    install_json(std::panic::catch_unwind(|| {
        session::install_other_slot(&nocry_core::bootrom::SOCS[0], Via::Auto, &os, execute != 0, safety.as_deref(), test_target().as_ref(), picture_choice(picture))
    }))
}

/// Erase settings and files so they cannot be recovered (both data partitions, completely).
/// {"ok":true,"bytes":N,"partitions":[{"name","method"}]}
/// # Safety
/// `safety_dir` must be NULL or a valid NUL-terminated path.
#[no_mangle]
pub unsafe extern "C" fn nocry_secure_wipe_json(safety_dir: *const c_char) -> *mut c_char {
    let safety = opt_path(safety_dir);
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| session::secure_wipe_data(&nocry_core::bootrom::SOCS[0], Via::Auto, safety.as_deref(), test_target().as_ref()));
    out(match r {
        Ok(Ok(w)) => {
            let p: Vec<String> = w.partitions.iter().map(|(n, m)| format!("{{\"name\":\"{}\",\"method\":\"{}\"}}", esc(n), esc(m))).collect();
            format!("{{\"ok\":true,\"bytes\":{},\"partitions\":[{}]}}", w.bytes, p.join(","))
        }
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// The board's log: {"ok":true,"kind":"recovery|previous","text":"..."}
#[no_mangle]
pub extern "C" fn nocry_boot_log_json() -> *mut c_char {
    let r = std::panic::catch_unwind(session::boot_log);
    out(match r {
        Ok(Ok((kind, text))) => format!("{{\"ok\":true,\"kind\":\"{kind}\",\"text\":\"{}\"}}", esc(&text)),
        Ok(Err(e)) => format!("{{\"ok\":false,\"error\":\"{}\"}}", esc(&format!("{e:#}"))),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// The rescue image stored on the board. `action`: 0 = report, 1 = install (`image` NULL:
/// nocry-rescue.uImage, or nocry-rescue-k1.uImage for a K1-family board, among the board images), 2 = remove.
/// {"ok":true,"stored":"yes|damaged|no","copies":N,"loader_old":bool,"image":"what action 1 would install, or empty"}
/// # Safety
/// `image` must be NULL or a valid NUL-terminated path.
#[no_mangle]
pub unsafe extern "C" fn nocry_rescue_json(action: c_int, image: *const c_char) -> *mut c_char {
    let image = opt_path(image);
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| -> anyhow::Result<String> {
        let found = session::rescue_image(image.as_ref());
        let (stored, copies) = match action {
            1 => ("yes".to_string(), session::rescue_install(&found?)?),
            2 => {
                session::rescue_remove()?;
                ("no".to_string(), 0)
            }
            _ => session::rescue_status()?,
        };
        let img = session::rescue_image(image.as_ref()).map(|p| p.display().to_string()).unwrap_or_default();
        Ok(format!(
            "{{\"ok\":true,\"stored\":\"{}\",\"copies\":{copies},\"loader_old\":{},\"image\":\"{}\"}}",
            esc(&stored), session::rescue_loader_old()?, esc(&img)
        ))
    });
    out(match r {
        Ok(Ok(j)) => j,
        Ok(Err(e)) => fail_json(&e),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// What the board does for its own repair (`nocry board ...`). `verb`: "health"; "check" (`arg`
/// "data" = userdata or "settings" = rootfs_data: fsck, a job on the board, waited for,
/// cancellable); "ls" (`arg` a folder of the data partition); "get" (`arg` a file there, saved
/// to `file`); "put" (`file` stored as `arg`); "rm" (`arg`); "bundle" (`arg` "logs" or "config":
/// a tar.gz saved to `file`).
/// # Safety
/// Pointers must be NULL or valid NUL-terminated strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_board_json(verb: *const c_char, arg: *const c_char, file: *const c_char) -> *mut c_char {
    let (verb, arg, file) = (text(verb), text(arg), opt_path(file).unwrap_or_default());
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| -> anyhow::Result<String> {
        use anyhow::Context;
        Ok(match verb.as_str() {
            "health" => {
                let h = session::board_health()?;
                format!(
                    "{{\"ok\":true,\"chip\":\"{}\",\"wear_a\":\"{}\",\"wear_b\":\"{}\",\"spare\":\"{}\",\"data_state\":\"{}\",\
                     \"data_total_mb\":{},\"data_used_mb\":{},\"data_free_mb\":{}}}",
                    esc(&h.chip), esc(&h.wear_a), esc(&h.wear_b), esc(&h.spare), esc(&h.data_state), h.data_total_mb, h.data_used_mb, h.data_free_mb
                )
            }
            "check" => format!("{{\"ok\":true,\"message\":\"{}\"}}", esc(&session::board_check(&arg)?)),
            "ls" => {
                let es: Vec<String> = session::board_list(&arg)?
                    .iter()
                    .map(|e| format!("{{\"name\":\"{}\",\"dir\":{},\"size\":{}}}", esc(&e.name), e.is_dir, e.size))
                    .collect();
                format!("{{\"ok\":true,\"entries\":[{}]}}", es.join(","))
            }
            "get" | "bundle" => {
                let d = if verb == "get" { session::board_get(&arg)? } else { session::board_bundle(&arg)? };
                std::fs::write(&file, &d).with_context(|| format!("writing {}", file.display()))?;
                format!("{{\"ok\":true,\"bytes\":{}}}", d.len())
            }
            "put" => {
                let d = std::fs::read(&file).with_context(|| format!("reading {}", file.display()))?;
                session::board_put(&arg, &d)?;
                format!("{{\"ok\":true,\"bytes\":{}}}", d.len())
            }
            "rm" => {
                session::board_delete(&arg)?;
                "{\"ok\":true}".into()
            }
            _ => anyhow::bail!("unknown action"),
        })
    });
    out(match r {
        Ok(Ok(j)) => j,
        Ok(Err(e)) => fail_json(&e),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// The printer's controller chips (see nocry.h). `flags`: bit 0 = write (else a dry run),
/// bit 1 = do not save a chip's flash before writing it.
/// # Safety
/// Pointers must be NULL or valid NUL-terminated strings.
#[no_mangle]
pub unsafe extern "C" fn nocry_mcu_json(verb: *const c_char, chip: *const c_char, path: *const c_char, option: *const c_char, save_dir: *const c_char, flags: c_int) -> *mut c_char {
    let (verb, chip, option) = (text(verb), text(chip), text(option));
    let (path, save_dir) = (opt_path(path), opt_path(save_dir));
    let (execute, save_first) = (flags & 1 != 0, flags & 2 == 0);
    events::reset_cancel();
    let r = std::panic::catch_unwind(|| -> anyhow::Result<String> {
        use anyhow::Context;
        use nocry_core::mcu;
        let chip_json = |c: &session::McuChip| {
            format!(
                "{{\"chip\":\"{}\",\"loader\":\"{}\",\"app\":\"{}\",\"kind\":\"{}\",\"read\":\"{}\",\"write\":\"{}\",\"state\":\"{}\",\"fw_a\":\"{}\",\"fw_b\":\"{}\"}}",
                esc(&c.chip), esc(&c.loader), esc(&c.app), esc(&c.kind), esc(&c.read), esc(&c.write), esc(&c.state), esc(&c.fw_a), esc(&c.fw_b)
            )
        };
        // what the board saved before a write comes to this computer, whatever the write did
        let before = |c: &str| -> String {
            let Some(dir) = &save_dir else { return String::new() };
            if !save_first {
                return String::new();
            }
            match session::mcu_saved_before(c) {
                Ok(Some(img)) => session::mcu_keep(dir, c, &img, "-before").map(|k| k.full.display().to_string()).unwrap_or_default(),
                _ => String::new(),
            }
        };
        let item = |c: &session::McuChip, app: &str, origin: &str, whole: bool, note: &str, result: &str, saved: &str, failed: bool| {
            format!(
                "{{\"chip\":\"{}\",\"have\":\"{}\",\"app\":\"{}\",\"origin\":\"{}\",\"whole\":{},\"note\":\"{}\",\"result\":\"{}\",\"saved\":\"{}\",\"failed\":{}}}",
                esc(&c.chip), esc(&c.app), esc(app), esc(origin), whole, esc(note), esc(result), esc(saved), failed
            )
        };
        Ok(match verb.as_str() {
            "scan" => {
                let (chips, active) = session::mcu_scan()?;
                format!("{{\"ok\":true,\"active\":\"{}\",\"chips\":[{}]}}", esc(&active), chips.iter().map(chip_json).collect::<Vec<_>>().join(","))
            }
            "backup" => {
                let dir = path.context("no folder given")?;
                let chips = if chip.is_empty() || chip == "all" { Vec::new() } else { vec![chip.clone()] };
                let kept: Vec<String> = session::mcu_backup_to(&chips, &dir)?
                    .iter()
                    .map(|k| {
                        format!(
                            "{{\"chip\":\"{}\",\"loader\":\"{}\",\"app\":\"{}\",\"method\":\"{}\",\"full\":\"{}\",\"program\":\"{}\",\"unchanged\":{}}}",
                            esc(&k.chip), esc(&k.loader), esc(&k.app), esc(&k.method), esc(&k.full.display().to_string()),
                            esc(&k.program.as_ref().map(|p| p.display().to_string()).unwrap_or_default()), k.unchanged
                        )
                    })
                    .collect();
                format!("{{\"ok\":true,\"saved\":[{}]}}", kept.join(","))
            }
            "files" => {
                let files: Vec<String> = mcu::files_at(&path.context("no path given")?)?
                    .iter()
                    .map(|f| {
                        format!(
                            "{{\"model\":\"{}\",\"loader\":\"{}\",\"app\":\"{}\",\"kind\":\"{}\",\"bytes\":{},\"name\":\"{}\",\"origin\":\"{}\"}}",
                            esc(&f.model), esc(&f.loader), esc(&f.app), if f.kind == mcu::Kind::Full { "full" } else { "program" }, f.data.len(), esc(&f.name), esc(&f.origin)
                        )
                    })
                    .collect();
                format!("{{\"ok\":true,\"files\":[{}]}}", files.join(","))
            }
            "restore" => {
                let (chips, _) = session::mcu_scan()?;
                let which = if chip.is_empty() { "all" } else { chip.as_str() };
                let plan = session::mcu_plan(&chips, which, &path.context("no path given")?, if option.is_empty() { None } else { Some(option.as_str()) })?;
                let mut items = Vec::new();
                let mut stop = false;
                for p in &plan {
                    let Some(f) = &p.file else {
                        items.push(item(&p.chip, "", "", false, &p.note, "", "", false));
                        continue;
                    };
                    let whole = f.kind == mcu::Kind::Full && p.chip.write == "full";
                    if !execute || stop {
                        items.push(item(&p.chip, &f.app, &f.origin, whole, "", "", "", false));
                        continue;
                    }
                    let r = session::mcu_restore(&p.chip.chip, session::McuSource::File { name: &f.name, data: &f.data }, save_first);
                    let saved = before(&p.chip.chip);
                    match r {
                        Ok(m) => items.push(item(&p.chip, &f.app, &f.origin, whole, "", &m, &saved, false)),
                        Err(e) => {
                            items.push(item(&p.chip, &f.app, &f.origin, whole, "", &format!("{e:#}"), &saved, true));
                            stop = true; // the rest is left alone after a failure
                        }
                    }
                }
                format!("{{\"ok\":true,\"executed\":{execute},\"items\":[{}]}}", items.join(","))
            }
            "firmware" => {
                let (chips, active) = session::mcu_scan()?;
                let slot = match option.as_str() {
                    "a" | "b" => option.chars().next().unwrap(),
                    _ => active.chars().next().unwrap_or('a'),
                };
                let all = chip.is_empty() || chip == "all";
                let mut items = Vec::new();
                let mut stop = false;
                for c in chips.iter().filter(|c| all || c.chip == chip) {
                    let v = if slot == 'a' { &c.fw_a } else { &c.fw_b };
                    let origin = format!("slot {}", slot.to_ascii_uppercase());
                    if v.is_empty() {
                        items.push(item(c, "", &origin, false, "that slot's firmware has no program for this chip", "", "", false));
                    } else if all && *v == c.app {
                        items.push(item(c, v, &origin, false, "holds this version already", "", "", false));
                    } else if !execute || stop {
                        items.push(item(c, v, &origin, false, "", "", "", false));
                    } else {
                        let r = session::mcu_restore(&c.chip, session::McuSource::Firmware(Some(slot)), save_first);
                        let saved = before(&c.chip);
                        match r {
                            Ok(m) => items.push(item(c, v, &origin, false, "", &m, &saved, false)),
                            Err(e) => {
                                items.push(item(c, v, &origin, false, "", &format!("{e:#}"), &saved, true));
                                stop = true;
                            }
                        }
                    }
                }
                format!("{{\"ok\":true,\"executed\":{execute},\"items\":[{}]}}", items.join(","))
            }
            "undo" => format!("{{\"ok\":true,\"message\":\"{}\"}}", esc(&session::mcu_restore(&chip, session::McuSource::Kept, false)?)),
            _ => anyhow::bail!("unknown action"),
        })
    });
    out(match r {
        Ok(Ok(j)) => j,
        Ok(Err(e)) => fail_json(&e),
        Err(_) => "{\"ok\":false,\"error\":\"internal error\"}".into(),
    })
}

/// Ask the running operation to stop at its next safe point.
#[no_mangle]
pub extern "C" fn nocry_cancel() {
    events::cancel();
}

/// # Safety
/// `s` must come from this library and not have been freed.
#[no_mangle]
pub unsafe extern "C" fn nocry_string_free(s: *mut c_char) {
    if !s.is_null() {
        drop(CString::from_raw(s));
    }
}
