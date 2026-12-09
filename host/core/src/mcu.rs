//! The printer's controller chips: what their files are (docs/mcu.md).
//!
//! Two kinds of file exist for a chip:
//! - a **program**, as Creality ships it: what lies from 0x08003000 on, named
//!   `<loader ID>-<version>.bin` (`mcu0_120_G32-mcu0_004_000.bin`), in a firmware's
//!   `usr/share/klipper/fw/<model>/`;
//! - a **whole image** of the chip's flash, Creality's boot loader (the first 12 KiB) included,
//!   as nocry saves it: `<loader ID>-<version>-full.bin`.
//!
//! This module tells them apart, finds the ones for a chip in a folder or inside a Creality
//! firmware file, and names backups without ever writing over another file.

use anyhow::{bail, Context, Result};
use std::path::{Path, PathBuf};

/// Where the program starts inside a chip's flash: behind Creality's 12 KiB loader.
pub const APP_OFF: usize = 0x3000;

/// `mcu0_120_G32`: chip, board revision, chip type.
fn is_loader_id(b: &[u8]) -> bool {
    b.len() == 12
        && b[4] == b'_'
        && b[8] == b'_'
        && b[..4].iter().all(|c| c.is_ascii_lowercase() || c.is_ascii_digit())
        && b[5..8].iter().all(|c| c.is_ascii_digit())
        && b[9].is_ascii_uppercase()
        && b[10..].iter().all(|c| c.is_ascii_uppercase() || c.is_ascii_digit())
}

/// `mcu0_004_000` at `off`, as every program carries it 0x200 bytes in.
fn version_at(b: &[u8], off: usize) -> Option<String> {
    let v = b.get(off..off + 12)?;
    (v.iter().all(|c| (0x20..0x7f).contains(c)) && v[4] == b'_' && v[8] == b'_').then(|| String::from_utf8_lossy(v).into_owned())
}

/// The ID of the loader a whole image starts with, if it starts with one of Creality's.
pub fn loader_id(img: &[u8]) -> Option<String> {
    if img.len() < APP_OFF {
        return None;
    }
    let w = |o: usize| u32::from_le_bytes(img[o..o + 4].try_into().unwrap());
    let (sp, reset) = (w(0), w(4));
    if sp & 3 != 0 || !(0x2000_0000..=0x2010_0000).contains(&sp) || reset & 1 == 0 || !(0x0800_0000..0x0800_3000).contains(&reset) {
        return None;
    }
    img[..APP_OFF].windows(12).find(|w| is_loader_id(w)).map(|w| String::from_utf8_lossy(w).into_owned())
}

/// The loader ID a file's name gives, when it is named as Creality names its chip programs.
pub fn id_in_name(name: &str) -> Option<String> {
    let b = name.as_bytes();
    (b.len() > 13 && b[12] == b'-' && is_loader_id(&b[..12])).then(|| name[..12].to_string())
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    /// The chip's whole flash, loader included
    Full,
    /// The program alone (Creality's format)
    Program,
}

/// A file for a chip.
#[derive(Debug, Clone)]
pub struct ChipFile {
    /// Where it comes from, to show: a path, or `<firmware file>: <model>/<name>`
    pub origin: String,
    /// Its file name
    pub name: String,
    pub kind: Kind,
    /// The loader it is for: inside a whole image, else from the name. Empty if neither says
    pub loader: String,
    /// The program's version, empty for a whole image without program
    pub app: String,
    /// The folder of a firmware it lies in (`K1`, `F005` ...), empty for a file on its own
    pub model: String,
    pub data: Vec<u8>,
}

/// What a file is, or None if it is neither a program nor a whole image.
pub fn describe(origin: &str, name: &str, data: Vec<u8>) -> Option<ChipFile> {
    let (kind, loader, app) = if data.len() >= APP_OFF + 0x20c && (loader_id(&data).is_some() || version_at(&data, APP_OFF + 0x200).is_some()) {
        match loader_id(&data) {
            Some(id) => (Kind::Full, id, version_at(&data, APP_OFF + 0x200).unwrap_or_default()),
            // an image without a loader in front: only its program part is of use, and that is what the file counts as
            None => {
                let app = version_at(&data, APP_OFF + 0x200).unwrap_or_default();
                let program = program_of(&data)?.to_vec();
                return Some(ChipFile { origin: origin.to_string(), name: name.to_string(), kind: Kind::Program, loader: id_in_name(name).unwrap_or_default(), app, model: String::new(), data: program });
            }
        }
    } else if let Some(v) = version_at(&data, 0x200) {
        (Kind::Program, id_in_name(name).unwrap_or_default(), v)
    } else {
        return None;
    };
    Some(ChipFile { origin: origin.to_string(), name: name.to_string(), kind, loader, app, model: String::new(), data })
}

/// The program inside a whole image, as Creality's files hold it: from 0x3000 to its last byte.
pub fn program_of(full: &[u8]) -> Option<&[u8]> {
    version_at(full, APP_OFF + 0x200)?;
    // its own length, from its header: what follows a program in the flash can be the rest of an
    // earlier, longer one
    if let Some(h) = header_len(&full[APP_OFF..]) {
        return Some(&full[APP_OFF..APP_OFF + h]);
    }
    let mut n = full.len();
    while n > APP_OFF && full[n - 1] == 0xff {
        n -= 1;
    }
    n = ((n + 3) & !3).min(full.len());
    (n > APP_OFF).then(|| &full[APP_OFF..n])
}

/// A program's own length: the upper half of the word after its version text (Creality's programs
/// all carry it; the lower half is a checksum), when it is a plausible length within `prog`.
pub fn header_len(prog: &[u8]) -> Option<usize> {
    let w = u32::from_le_bytes(prog.get(0x20c..0x210)?.try_into().ok()?);
    let h = (w >> 16) as usize;
    (h >= 0x210 && h % 4 == 0 && h <= prog.len()).then_some(h)
}

/// A whole image from a loader (the first 12 KiB of `loader_from`, a whole image) and a program.
pub fn build_full(loader_from: &[u8], program: &[u8]) -> Result<Vec<u8>> {
    if loader_id(loader_from).is_none() {
        bail!("the image the loader is taken from does not start with one of Creality's loaders");
    }
    if APP_OFF + program.len() > loader_from.len() {
        bail!("the program does not fit a chip of {} KiB", loader_from.len() >> 10);
    }
    let mut out = vec![0xffu8; loader_from.len()];
    out[..APP_OFF].copy_from_slice(&loader_from[..APP_OFF]);
    out[APP_OFF..APP_OFF + program.len()].copy_from_slice(program);
    Ok(out)
}

/// `dir/stem.bin`, or `stem-2.bin`, `stem-3.bin` ... when that name is taken by a file that
/// holds something else. A file that holds exactly `data` already is returned as it is.
pub fn free_name(dir: &Path, stem: &str, data: &[u8]) -> PathBuf {
    let mut k = 1;
    loop {
        let p = dir.join(if k == 1 { format!("{stem}.bin") } else { format!("{stem}-{k}.bin") });
        match std::fs::read(&p) {
            Err(_) if !p.exists() => return p,
            Ok(old) if old == data => return p,
            _ => k += 1,
        }
    }
}

/// Writes `data` under a name that is free (see [`free_name`]); the path, and whether the file
/// was there already with the same content.
pub fn keep(dir: &Path, stem: &str, data: &[u8]) -> Result<(PathBuf, bool)> {
    let p = free_name(dir, stem, data);
    if p.exists() {
        return Ok((p, true));
    }
    std::fs::write(&p, data).with_context(|| format!("writing {}", p.display()))?;
    Ok((p, false))
}

const FW_DIR: &str = "usr/share/klipper/fw";

fn looks_like_firmware(p: &Path) -> bool {
    if p.is_dir() {
        return p.join("rootfs.squashfs").exists();
    }
    let ext = p.extension().and_then(|e| e.to_str()).unwrap_or("").to_ascii_lowercase();
    ext == "ingenic" || ext == "img" || crate::ota::is_ota(p)
}

/// The chip programs inside a Creality firmware: an update file (`.img`), a factory package
/// (`.ingenic`) or an unpacked one (a folder with `rootfs.squashfs`).
pub fn firmware_files(p: &Path) -> Result<Vec<ChipFile>> {
    let pkg = crate::restore::Package::load(p)?;
    let root: &[u8] = &pkg.rootfs;
    let src = p.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    let models = crate::squashfs::list_dir(&root, FW_DIR).with_context(|| format!("{}: this firmware carries no chip programs ({FW_DIR} is not in it)", p.display()))?;
    let mut out = Vec::new();
    let mut take = |model: &str, dir: &str| {
        for (name, is_dir) in crate::squashfs::list_dir(&root, dir).unwrap_or_default() {
            if is_dir || !name.ends_with(".bin") {
                continue;
            }
            let Some(data) = crate::squashfs::read_file(root, &format!("{dir}/{name}"), 4 << 20) else { continue };
            if let Some(mut f) = describe(&format!("{src}: {}{name}", if model.is_empty() { String::new() } else { format!("{model}/") }), &name, data) {
                f.model = model.to_string();
                out.push(f);
            }
        }
    };
    take("", FW_DIR);
    for (m, is_dir) in &models {
        if *is_dir {
            take(m, &format!("{FW_DIR}/{m}"));
        }
    }
    if out.is_empty() {
        bail!("{}: this firmware carries no chip programs", p.display());
    }
    Ok(out)
}

/// Every chip file a path offers: the file itself, the `.bin` files of a folder (two levels
/// deep), or the programs inside a Creality firmware.
pub fn files_at(p: &Path) -> Result<Vec<ChipFile>> {
    if !p.exists() {
        bail!("{}: no such file or folder", p.display());
    }
    if looks_like_firmware(p) {
        return firmware_files(p);
    }
    let mut out = Vec::new();
    let mut add = |f: &Path| {
        let big = std::fs::metadata(f).map(|m| m.len() > 8 << 20).unwrap_or(true);
        if big || f.extension().and_then(|e| e.to_str()).map(|e| e.eq_ignore_ascii_case("bin")) != Some(true) {
            return;
        }
        if let Ok(data) = std::fs::read(f) {
            let name = f.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
            if let Some(c) = describe(&f.display().to_string(), &name, data) {
                out.push(c);
            }
        }
    };
    if p.is_file() {
        let data = std::fs::read(p).with_context(|| format!("reading {}", p.display()))?;
        let name = p.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
        return match describe(&p.display().to_string(), &name, data) {
            Some(c) => Ok(vec![c]),
            None => bail!("{}: neither a chip's program (no version text like mcu0_004_000 at 0x200) nor an image of a chip's flash, nor a Creality firmware file", p.display()),
        };
    }
    let mut dirs = vec![p.to_path_buf()];
    for e in std::fs::read_dir(p)?.flatten() {
        let q = e.path();
        if q.is_dir() {
            dirs.push(q);
        } else {
            add(&q);
        }
    }
    for d in dirs.iter().skip(1) {
        for e in std::fs::read_dir(d).into_iter().flatten().flatten() {
            if e.path().is_file() {
                add(&e.path());
            }
        }
    }
    if out.is_empty() {
        bail!("{}: no chip program or image in this folder", p.display());
    }
    Ok(out)
}

/// The file to write into a chip, out of what a path offers.
///
/// `loader`: the chip's loader ID (empty when its loader is silent: then `chip`, its name,
/// must lead to exactly one loader ID among the files). `model`: the printer's model folder
/// in a firmware (`K1`, `F005`), used when a firmware has several programs for the loader.
/// `whole`: the chip can take a whole image (over its debug port).
///
/// A whole image is preferred. A program alone becomes a whole image when the chip needs one
/// (`needs_loader`: it holds no loader) and a whole image with the same loader is among the
/// files: Creality's loader from that, Creality's program from this.
pub fn choose(files: &[ChipFile], chip: &str, loader: &str, model: &str, whole: bool, needs_loader: bool) -> Result<ChipFile> {
    let mine: Vec<&ChipFile> = files.iter().filter(|f| if loader.is_empty() { f.loader.starts_with(chip) || (f.loader.is_empty() && f.app.starts_with(chip)) } else { f.loader == loader }).collect();
    if mine.is_empty() {
        let have: std::collections::BTreeSet<&str> = files.iter().map(|f| f.loader.as_str()).filter(|l| !l.is_empty()).collect();
        bail!(
            "nothing there for {} (there is: {})",
            if loader.is_empty() { chip.to_string() } else { format!("a {loader} chip") },
            if have.is_empty() { "no file that names its loader".to_string() } else { have.into_iter().collect::<Vec<_>>().join(", ") }
        );
    }
    if loader.is_empty() {
        let ids: std::collections::BTreeSet<&str> = mine.iter().map(|f| f.loader.as_str()).filter(|l| !l.is_empty()).collect();
        if ids.len() > 1 {
            bail!("{chip} does not say which loader it has, and there are files for several ({}); give the one file", ids.into_iter().collect::<Vec<_>>().join(", "));
        }
    }
    let one = |kind: Kind| -> Result<Option<&ChipFile>> {
        let mut c: Vec<&ChipFile> = mine.iter().copied().filter(|f| f.kind == kind).collect();
        if c.iter().any(|f| !model.is_empty() && f.model == model) {
            c.retain(|f| f.model == model);
        }
        // the same program is the same program, whatever padding (0xFF) a file carries behind it
        let body = |d: &[u8]| -> usize { d.iter().rposition(|&b| b != 0xff).map_or(0, |i| i + 1) };
        let same = |a: &ChipFile, b: &ChipFile| a.data[..body(&a.data)] == b.data[..body(&b.data)];
        let mut distinct: Vec<&ChipFile> = Vec::new();
        for f in c {
            if !distinct.iter().any(|d| same(d, f)) {
                distinct.push(f);
            }
        }
        match distinct.len() {
            0 => Ok(None),
            1 => Ok(Some(distinct[0])),
            _ => bail!(
                "several different {} for {} there; give the one file{}:\n{}",
                if kind == Kind::Full { "whole images" } else { "programs" },
                if loader.is_empty() { chip } else { loader },
                if distinct.iter().any(|f| !f.model.is_empty()) { ", or the printer's model folder with --model" } else { "" },
                distinct.iter().map(|f| format!("  {} ({})", f.origin, if f.app.is_empty() { "no program" } else { &f.app })).collect::<Vec<_>>().join("\n")
            ),
        }
    };
    let full = one(Kind::Full)?;
    if let Some(f) = full {
        if whole || one(Kind::Program)?.is_none() {
            return Ok(f.clone());
        }
    }
    let prog = one(Kind::Program)?.context("no file for this chip")?;
    if whole && needs_loader {
        // the chip holds no loader: Creality's loader from a whole image, Creality's program from this file
        let donor = files.iter().find(|f| f.kind == Kind::Full && !f.loader.is_empty() && (f.loader == prog.loader || (prog.loader.is_empty() && f.loader.starts_with(chip))));
        let donor = donor.with_context(|| {
            format!("{chip} holds no loader, and {} is a program alone. A whole image of such a chip (a -full.bin from a backup) must be in the same folder: the loader is taken from it", prog.origin)
        })?;
        let data = build_full(&donor.data, &prog.data)?;
        return Ok(ChipFile {
            origin: format!("{} with the loader of {}", prog.origin, donor.origin),
            name: format!("{}-{}-full.bin", donor.loader, prog.app),
            kind: Kind::Full,
            loader: donor.loader.clone(),
            app: prog.app.clone(),
            model: prog.model.clone(),
            data,
        });
    }
    Ok(prog.clone())
}

#[cfg(test)]
mod loaderless {
    use super::*;
    /// A whole-flash file of a chip without a loader in front and the program file of the same
    /// backup are one program, not two.
    #[test]
    fn full_without_loader_and_program_are_one() {
        let mut prog = vec![0u8; 0x400];
        prog[0x200..0x20c].copy_from_slice(b"noz0_003_000");
        let mut full = vec![0xffu8; 128 << 10];
        full[APP_OFF..APP_OFF + prog.len()].copy_from_slice(&prog);
        let a = describe("a", "noz0_120_G30-noz0_003_000-full.bin", full).unwrap();
        let mut padded = prog.clone();
        padded.extend_from_slice(&[0xff; 8]);
        let b = describe("b", "noz0_120_G30-noz0_003_000.bin", padded).unwrap();
        assert!(a.kind == Kind::Program && a.loader == "noz0_120_G30");
        let got = choose(&[a, b], "noz0", "noz0_120_G30", "", false, false).unwrap();
        assert_eq!(got.app, "noz0_003_000");
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn program(ver: &str, len: usize, fill: u8) -> Vec<u8> {
        let mut p = vec![fill; len];
        p[0x200..0x20c].copy_from_slice(ver.as_bytes());
        p
    }
    fn full(id: &str, ver: &str, kib: usize) -> Vec<u8> {
        let mut f = vec![0xffu8; kib << 10];
        f[..4].copy_from_slice(&0x2001_0000u32.to_le_bytes());
        f[4..8].copy_from_slice(&0x0800_0391u32.to_le_bytes());
        f[8..0x2f00].fill(0x11);
        f[0x2f80..0x2f8c].copy_from_slice(id.as_bytes());
        let p = program(ver, 20000, 0x22);
        f[APP_OFF..APP_OFF + p.len()].copy_from_slice(&p);
        f
    }
    fn file(name: &str, data: Vec<u8>) -> ChipFile {
        describe(name, name, data).unwrap()
    }

    #[test]
    fn program_ends_where_its_header_says() {
        // the rest of an earlier, longer program after it in the flash is not part of it
        let mut f = full("mcu0_120_G32", "mcu0_005_000", 64);
        f[APP_OFF + 0x20c..APP_OFF + 0x210].copy_from_slice(&((20000u32 << 16) | 0x73ff).to_le_bytes());
        f[APP_OFF + 20000..APP_OFF + 24000].fill(0x5a);
        assert_eq!(program_of(&f).unwrap().len(), 20000);
        // without a plausible length there, up to the erased end
        f[APP_OFF + 0x20c..APP_OFF + 0x210].copy_from_slice(&0x2222_2222u32.to_le_bytes());
        assert_eq!(program_of(&f).unwrap().len(), 24000);
    }

    #[test]
    fn tells_the_kinds_apart() {
        let f = file("mcu0_120_G32-mcu0_004_000-full.bin", full("mcu0_120_G32", "mcu0_004_000", 64));
        assert_eq!((f.kind, f.loader.as_str(), f.app.as_str()), (Kind::Full, "mcu0_120_G32", "mcu0_004_000"));
        let p = file("mcu0_120_G32-mcu0_004_000.bin", program("mcu0_004_000", 20000, 0x22));
        assert_eq!((p.kind, p.loader.as_str(), p.app.as_str()), (Kind::Program, "mcu0_120_G32", "mcu0_004_000"));
        assert!(describe("x", "x.bin", vec![0; 40000]).is_none());
        assert_eq!(program_of(&f.data).unwrap(), &p.data[..]);
    }

    #[test]
    fn prefers_the_whole_image_and_builds_one_when_the_chip_has_no_loader() {
        let files = vec![
            file("mcu0_120_G32-mcu0_004_000-full.bin", full("mcu0_120_G32", "mcu0_004_000", 64)),
            file("mcu0_120_G32-mcu0_004_000.bin", program("mcu0_004_000", 20000, 0x22)),
            file("noz0_120_G30-noz0_003_000.bin", program("noz0_003_000", 9000, 0x33)),
        ];
        assert_eq!(choose(&files, "mcu0", "mcu0_120_G32", "", true, false).unwrap().kind, Kind::Full);
        assert_eq!(choose(&files, "noz0", "noz0_120_G30", "", false, false).unwrap().kind, Kind::Program);
        assert!(choose(&files, "bed0", "bed0_110_G21", "", false, false).is_err());
        // a newer program beside an older whole image, for a chip without loader
        let files = vec![
            file("mcu0_120_G32-mcu0_004_000-full.bin", full("mcu0_120_G32", "mcu0_004_000", 64)),
            file("mcu0_120_G32-mcu0_005_000.bin", program("mcu0_005_000", 21000, 0x44)),
        ];
        let only_prog = vec![files[1].clone()];
        assert!(choose(&only_prog, "mcu0", "", "", true, true).is_err());
        let built = choose(&only_prog.iter().cloned().chain([files[0].clone()]).filter(|f| f.app != "mcu0_004_000" || f.kind == Kind::Full).collect::<Vec<_>>(), "mcu0", "", "", true, false).unwrap();
        assert_eq!(built.kind, Kind::Full); // the whole image is preferred when both are there
        let b = build_full(&files[0].data, &files[1].data).unwrap();
        assert_eq!(&b[..APP_OFF], &files[0].data[..APP_OFF]);
        assert_eq!(&b[APP_OFF..APP_OFF + 21000], &files[1].data[..]);
        assert!(b[APP_OFF + 21000..].iter().all(|x| *x == 0xff));
    }

    #[test]
    fn several_programs_need_the_model() {
        let mut a = file("mcu0_120_G32-mcu0_004_000.bin", program("mcu0_004_000", 20000, 0x22));
        a.model = "K1".into();
        let mut b = file("mcu0_120_G32-mcu0_001_000.bin", program("mcu0_001_000", 20000, 0x55));
        b.model = "F012".into();
        let files = vec![a, b];
        assert!(choose(&files, "mcu0", "mcu0_120_G32", "", false, false).is_err());
        assert_eq!(choose(&files, "mcu0", "mcu0_120_G32", "K1", false, false).unwrap().app, "mcu0_004_000");
    }

    #[test]
    fn never_writes_over_another_file() {
        let d = std::env::temp_dir().join(format!("nocry-mcu-test-{}", std::process::id()));
        std::fs::create_dir_all(&d).unwrap();
        let (p1, had) = keep(&d, "x", b"one").unwrap();
        assert!(!had && p1.ends_with("x.bin"));
        assert!(keep(&d, "x", b"one").unwrap().1);
        let (p2, _) = keep(&d, "x", b"two").unwrap();
        assert!(p2.ends_with("x-2.bin"));
        assert_eq!(std::fs::read(&p1).unwrap(), b"one");
        std::fs::remove_dir_all(&d).unwrap();
    }
}
