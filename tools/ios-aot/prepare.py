"""Prepare a disposable, pinned checkout. No game or generated files in the tree."""
from pathlib import Path
import shutil
import sys

root = Path(sys.argv[1])
here = Path(__file__).resolve().parent

# Leave the host loader, network-fetched verification engine and desktop CLI
# out of this build. The emitter uses only the standard library and the ABI.
(root / "Cargo.toml").write_text("""[package]
name = "recomp3ds"
version = "0.1.0"
edition = "2021"
autobins = false
[[bin]]
name = "emit"
path = "src/az_emit.rs"
[workspace]
members = ["abi"]
[features]
verify = []
host = []
[dependencies]
recomp-abi = { path = "abi", default-features = false }
""")
(root / "abi/Cargo.toml").write_text("""[package]
name = "recomp-abi"
version = "0.1.0"
edition = "2021"
[features]
load = []
""")
shutil.copyfile(here / "emit.rs", root / "src/az_emit.rs")

def change(file, old, replacement):
    p = root / "src" / file
    s = p.read_text(encoding="utf-8")
    assert s.count(old) == 1
    p.write_text(s.replace(old, replacement), encoding="utf-8")

# Keep module references for discovery. Relocatable CROs use the emulator
# until the host has a relocation and invalidation observer.
change("build.rs", "    let dir = pick(&title);",
       "    programs.truncate(1);\n    let dir = pick(&title);")
# The unused desktop compiler's Unix-only priority helper is its one libc use.
change("compile.rs", "libc::setpriority(libc::PRIO_PROCESS, 0, 10);", "let _ = ();")

# The command-line builder uses the player's explicitly chosen diagnostics
# and the compiler's built-in title/hash list. Do not read desktop caches.
shutil.copyfile(here / "hints.rs", root / "src/az_profile.rs")
change("lib.rs", "pub mod build;", "pub mod build;\npub mod az_profile;")
change("build.rs", "    let mut hinted = hints(title.program_id());",
       "    let mut hinted = crate::az_profile::import(title.program_id(), code_hash(program), text.clone());")
change("build.rs", "    let functions = apply_hints(&title, &mut programs, &mut analyses);",
       "    let functions = apply_hints(&title, &mut programs, &mut analyses);\n    crate::az_profile::expose(&mut analyses[0]);")
change("build.rs", "{functions} of the places Zakuro interpreted start new functions",
       "Discovery tried {functions} extra function starts")
