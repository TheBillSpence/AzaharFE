// SPDX-License-Identifier: GPL-3.0-or-later
// Compiled into the offline generator. Read only the log the player selected.
use crate::discover::{Analysis, Mode};
use std::{collections::BTreeMap, fs, ops::Range, path::PathBuf, sync::OnceLock};

pub static LOG: OnceLock<PathBuf> = OnceLock::new();
static SEEDS: OnceLock<Vec<u32>> = OnceLock::new();

fn parse(data: &[u8], id: u64, hash: u64, text: Range<u32>) -> Vec<u32> {
    let signature = format!("AOT27 hints1={id:016X}.{hash:016X} ");
    let mut counts = BTreeMap::<u32,u32>::new();
    for raw in data.split(|b| *b == b'\n') {
        if raw.len() > 512 { continue; }
        let Ok(line) = std::str::from_utf8(raw) else { continue; };
        let Some((_, values)) = line.split_once(&signature) else { continue; };
        for pair in values.split_ascii_whitespace().take(8) {
            let Some((pc, n)) = pair.split_once('/') else { continue; };
            if pc.len() != 8 || !pc.bytes().all(|b| b.is_ascii_hexdigit()) { continue; }
            let (Ok(addr), Ok(hits)) = (u32::from_str_radix(pc, 16), n.parse::<u32>()) else { continue; };
            let at = addr & !1;
            let thumb = addr & 1 == 1;
            if hits == 0 || !text.contains(&at) || (!thumb && at & 3 != 0) ||
                text.end - at < if thumb { 2 } else { 4 } { continue; }
            if counts.len() == 4096 && !counts.contains_key(&addr) { continue; }
            let peak = counts.entry(addr).or_default();
            *peak = (*peak).max(hits); // periodic snapshots are cumulative
        }
    }
    let mut ranked: Vec<_> = counts.into_iter().collect();
    ranked.sort_unstable_by_key(|&(address, count)| (std::cmp::Reverse(count), address));
    let mut addresses: Vec<_> = ranked.into_iter().take(256).map(|(a, _)| a).collect();
    addresses.sort_unstable();
    addresses
}

pub fn import(id: u64, hash: u64, text: Range<u32>) -> Vec<u32> {
    let Some(path) = LOG.get() else { return Vec::new() };
    let Ok(data) = fs::read(path) else { return Vec::new() };
    let seeds = parse(&data, id, hash, text);
    println!("Matched {} unique missing addresses for this executable.", seeds.len());
    let _ = SEEDS.set(seeds.clone());
    seeds
}

// Discovery starts new functions for addresses it did not find. If a PC was
// already an instruction inside a known function, give it a re-entry label
// before register hoisting and budget calculation. Do not split a Thumb pair.
pub fn expose(analysis: &mut Analysis) {
    let Some(seeds) = SEEDS.get() else { return };
    if seeds.is_empty() { return; }
    let mut added = 0;
    for f in analysis.functions.values_mut() {
        let (Some(&first), Some(&last)) = (f.instructions.first(), f.instructions.last()) else { continue; };
        let mode = (f.mode == Mode::Thumb) as u32;
        let start = seeds.partition_point(|&a| a < first);
        for &tag in &seeds[start..] {
            let at = tag & !1;
            if at > last { break; }
            if (tag & 1) == mode && f.instructions.binary_search(&at).is_ok() && f.labels.insert(at) {
                added += 1;
            }
        }
    }
    println!("Added {added} internal dispatch labels.");
}

pub fn summary(entries: &str) -> String {
    let Some(seeds) = SEEDS.get() else { return String::new(); };
    let body = entries.split_once("RECOMP_EXPORT const Entry recomp_entries[]")
        .map(|(_, s)| s.split_once("};").map_or(s, |(array,_)| array)).unwrap_or("");
    let found = body.lines().filter_map(|line| line.trim_start().strip_prefix("{0x"))
        .filter_map(|s| s.get(..8)).filter_map(|s| u32::from_str_radix(s,16).ok())
        .filter(|a| seeds.binary_search(a).is_ok()).count();
    format!("{found} of {} logged targets are in this build's entry table.", seeds.len())
}
