// SPDX-License-Identifier: GPL-3.0-or-later
// Built as an additional binary inside the pinned 3dsrecomp source tree.
use recomp3ds::{build, Mods};
use std::{env, fs, path::PathBuf, process::ExitCode};

fn generate() -> Result<(), String> {
    let mut args = env::args_os().skip(1);
    let input = PathBuf::from(args.next().ok_or("missing cartridge")?);
    let dir = PathBuf::from(args.next().ok_or("missing output directory")?);
    if let Some(raw) = args.next() {
        let path = PathBuf::from(raw);
        let meta = fs::metadata(&path).map_err(|e| e.to_string())?;
        if !meta.is_file() || meta.len() > 32 * 1024 * 1024 {
            return Err("choose an AzaharFE diagnostics text file up to 32 MiB".to_string());
        }
        recomp3ds::az_profile::LOG.set(path).map_err(|_| "profile already set")?;
    }
    if dir.exists() || args.next().is_some() {
        return Err("expected a new private output directory".to_owned());
    }
    println!("Looking for ARM, Thumb and floating-point code...");
    let generated = build::generate(&input, |_| dir.clone(), None, Mods::default(), &|event| {
        match event {
            build::Event::Note(n) => println!("{n}"),
            build::Event::Generated { files, bytes, .. } => println!("Generated {files} files ({bytes} bytes)"),
            _ => {}
        }
    })?;
    let title = generated.title;
    let id = title.program_id();
    let text = title.exheader.text;
    let (address, length) = (text.address, text.size);
    if id == 0 || length < 4 || address == 0 || address.checked_add(length).is_none() ||
       length as u64 > text.num_pages as u64 * 4096 {
        return Err("invalid title or executable range".to_string());
    }
    let code = title.code().map_err(|e| e.to_string())?;
    let bytes = code.get(..length as usize).ok_or("truncated executable")?;
    let hash = bytes.iter().fold(0xcbf29ce484222325u64, |h, b| (h ^ *b as u64).wrapping_mul(0x100000001b3));
    let entries = fs::read_to_string(dir.join("entries.c")).map_err(|e| e.to_string())?;
    let count = entries.lines().find_map(|l| l.strip_prefix("RECOMP_EXPORT const uint32_t recomp_entry_count = "))
        .and_then(|s| s.trim_end_matches(';').parse::<u32>().ok()).unwrap_or(0);
    if count == 0 {
        return Err("no executable entry points found".to_string());
    }
    println!("Title {id:016X} has {count} native entry points.");
    let report = recomp3ds::az_profile::summary(&entries);
    if !report.is_empty() { println!("{report}"); }
    fs::write(dir.join("coverage.txt"), report).map_err(|e| e.to_string())?;
    let manifest = format!(r#"#include "recomp.h"
#if RECOMP_ABI != 8
#error Unsupported interface
#endif
RECOMP_EXPORT const uint32_t az_layout[] = {{1, sizeof(Context), sizeof(Host), {address}u, {length}u}};
RECOMP_EXPORT const uint64_t az_title = 0x{id:016X}ULL;
RECOMP_EXPORT const uint64_t az_text_hash = 0x{hash:016X}ULL;
"#);
    fs::write(dir.join("az_native.c"), manifest).map_err(|e| e.to_string())?;
    fs::write(dir.join("AZNative.txt"), format!("{id:016X}")).map_err(|e| e.to_string())?;
    Ok(())
}

fn main() -> ExitCode {
    match generate() {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) => { eprintln!("{e}"); ExitCode::FAILURE }
    }
}
