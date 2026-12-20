"""Exercise the Windows packager with ten copies of our original ARM fixture.
The retail identifiers test routing only. No retail code is used.
"""
import struct
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

exe = Path("portable/AzaharFE-Native-Builder.exe").resolve()
base = Path(sys.argv[1]).resolve()
source = Path("test game.cci").read_bytes()
ids = [0x081E00, 0x060200, 0x126300, 0x187000, 0x0F700100,
       0x17EA00, 0x055F00, 0x0EDF00, 0x030100, 0x1B5000]
titles = [0x0004000000000000 | x for x in ids]
app = "Payload/AzaharIOS.app/"
fw = app + "Frameworks/"


def name(title):
    return fw + f"AZNative-{title:016X}.dylib"


with tempfile.TemporaryDirectory() as temp:
    work = Path(temp)
    games = []
    for i, title in enumerate(titles):
        cart = bytearray(source)
        struct.pack_into("<Q", cart, 0x4118, title)
        path = work / f"sample game {i}.cci"
        path.write_bytes(cart)
        games.append(path)

    def run(args, accepted=True):
        result = subprocess.run(list(map(str, [exe, *args])), cwd=work, timeout=180)
        assert (result.returncode == 0) == accepted, args

    def batch(output, *inputs, accepted=True):
        run(["--multi", base, output, *inputs], accepted)
        assert output.exists() == accepted

    previous, merged, update = [work / n for n in ("first.ipa", "combined.ipa", "update.ipa")]
    run([base, games[0], previous])
    batch(merged, previous, *games[1:])
    run([base, merged, update])
    with zipfile.ZipFile(base) as clean, zipfile.ZipFile(previous) as old, zipfile.ZipFile(merged) as full, zipfile.ZipFile(update) as newer:
        assert full.testzip() is None and newer.testzip() is None
        assert set(full.namelist()) == set(old.namelist()) | set(map(name, titles[1:]))
        assert set(newer.namelist()) == set(full.namelist())
        for key in full.namelist():
            assert full.read(key) == newer.read(key)
            if key in old.namelist():
                assert full.read(key) == old.read(key)
            if key in clean.namelist():
                assert full.read(key) == clean.read(key)
        for title in titles[1:]:
            key = name(title)
            lib = full.read(key)
            assert struct.unpack_from("<4I", lib) == (0xfeedfacf, 0x0100000C, 0, 6)
            assert full.getinfo(key).external_attr >> 16 == 0o100755
            assert b"@rpath/" + Path(key).name.encode() + b"\0" in lib
            assert struct.pack("<Q", title) in lib and source not in lib
        invalid = work / "wrong title.ipa"
        with zipfile.ZipFile(invalid, "w") as wrong:
            wrong.writestr(name(titles[1]), full.read(name(titles[2])))
    failed = work / "failed.ipa"
    batch(failed, previous, games[0], accepted=False)
    batch(failed, invalid, accepted=False)
    batch(failed, merged, games[0], accepted=False)
    only_named = work / "named.ipa"
    batch(only_named, games[1], games[2])
    with zipfile.ZipFile(only_named) as pack:
        assert pack.testzip() is None
        assert app + "AZNative.txt" not in pack.namelist()
        assert name(titles[1]) in pack.namelist() and name(titles[2]) in pack.namelist()
    assert not list(work.glob("*.tmp"))
    print("PASS ten titles, distinct iOS install names, clean base, legacy and named imports, duplicate and mismatch rejection")
