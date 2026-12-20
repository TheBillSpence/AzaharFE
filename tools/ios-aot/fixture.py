"""A tiny original ARM test program. No proprietary code, assets or firmware."""
import struct
import sys
import zipfile
from pathlib import Path

title = 0x00040000ABCDEF00
words = [
    0xE3A00000,  # mov r0, #0
    0xE3A01005,  # mov r1, #5
    0xEB000003,  # bl sum
    0xEF000028,  # svc 0x28
    0xEAFFFFFE,  # b .
    0xE1A00000, 0xE1A00000,
    0xE0800001,  # sum: add r0,r0,r1
    0xE2511001,  # subs r1,r1,#1
    0x1AFFFFFC,  # bne sum
    0xE12FFF1E,  # bx lr
]
code = struct.pack("<%dI" % len(words), *words)
data = bytearray(0x800)
data[256:260] = b"NCCH"
struct.pack_into("<Q", data, 0x118, title)
data[0x18F] = 4
struct.pack_into("<I", data, 0x1A0, 3)
data[0x200:0x204] = b"test"
struct.pack_into("<3I", data, 0x210, 0x100000, 1, len(code))
data[0x600:0x605] = b".code"
struct.pack_into("<I", data, 0x60C, len(code))
cart = bytearray(0x4000)
cart[256:260] = b"NCSD"
struct.pack_into("<I", cart, 0x120, 32)
cart += data + code
Path("test.abi").write_bytes(code)
Path("test game.cci").write_bytes(cart)

# VFP memory operations, direct BLX from ARM, return through BX from Thumb.
mixed = struct.pack("<8I",
    0xED920A00,  # vldr s0, [r2]
    0xEE300A00,  # vadd.f32 s0, s0, s0
    0xED820A01,  # vstr s0, [r2, #4]
    0xE5923004,  # ldr r3, [r2, #4]
    0xFA000001,  # blx thumb
    0xEF000028,  # svc 0x28
    0xEAFFFFFE,  # b .
    0x47703301,  # thumb: adds r3, #1 / bx lr
)
mixed_cart = cart[:-len(code)]
struct.pack_into("<I", mixed_cart, 0x4000 + 0x218, len(mixed))
struct.pack_into("<I", mixed_cart, 0x4000 + 0x60C, len(mixed))
Path("mixed.abi").write_bytes(mixed)
Path("mixed.cci").write_bytes(mixed_cart + mixed)
# A computed branch with a destination known only at runtime. The second
# instruction of the first block is also a valid resumable PC.
indirect = struct.pack("<9I", 0xE3A00003, 0xE2800002, 0xE12FFF12, 0, 0, 0, 0, 0, 0x47703025)
image = cart[:-len(code)]
struct.pack_into("<I", image, 0x4000 + 0x218, len(indirect))
struct.pack_into("<I", image, 0x4000 + 0x60C, len(indirect))
Path("indirect.abi").write_bytes(indirect)
Path("indirect.cci").write_bytes(image + indirect)
fingerprint = 0xcbf29ce484222325
for byte in indirect:
    fingerprint = ((fingerprint ^ byte) * 0x100000001b3) & 0xffffffffffffffff
header = f"AOT27 hints1={title:016X}.{fingerprint:016X}"
Path("fixture-log.txt").write_text(
    f"0.000 {header} 00100021/7 00100004/3 00100021/2 00100002/12 FFF00008/90 bad\n"
    f"0.100 AOT27 hints1={title+1:016X}.{fingerprint:016X} 00100010/80\n"
    f"0.200 AOT27 hints1={title:016X}.{fingerprint+1:016X} 00100014/90\n")
with zipfile.ZipFile("test base.ipa", "w") as ipa:
    ipa.writestr("Payload/AzaharIOS.app/Frameworks/azahar_libretro.dylib", bytes(65534) + b"AOT27 status= AzaharAOTIndexed")
    ipa.writestr("Payload/AzaharIOS.app/Info.plist", b"fixture")
if len(sys.argv) > 1:
    with zipfile.ZipFile(sys.argv[1]) as z:
        assert z.testzip() is None
        if len(sys.argv) == 2:
            assert len(z.namelist()) == 4
        else:
            with zipfile.ZipFile(sys.argv[2]) as base:
                assert len(z.namelist()) == len(base.namelist()) + 2
                for name in base.namelist():
                    assert z.read(name) == base.read(name), name
                print("Preserved all", len(base.namelist()), "original app entries")
        assert z.read("Payload/AzaharIOS.app/AZNative.txt") == f"{title:016X}".encode()
        lib = z.read("Payload/AzaharIOS.app/Frameworks/AZNative.dylib")
        assert struct.unpack_from("<4I", lib) == (0xfeedfacf, 0x0100000c, 0, 6)
        assert all(s in lib for s in [b"_az_layout", b"_az_text_hash", b"_az_title", b"_recomp_entries"])
        assert cart not in lib and mixed_cart not in lib
        pos = 32
        for _ in range(struct.unpack_from("<I", lib, 16)[0]):
            cmd, size = struct.unpack_from("<II", lib, pos)
            if cmd == 0x32:
                assert struct.unpack_from("<I", lib, pos+8)[0] == 2  # PLATFORM_IOS
                break
            pos += size
        else:
            raise AssertionError("missing iPhone platform command")
        print("Verified ARM64 iOS game library and title manifest in packed test IPA")

# Run on the selected real workflow IPA. Both the native library and the
# title below originate from the synthetic ARM programs above.
if len(sys.argv) == 3 and sys.platform == "win32":
    import subprocess
    import tempfile

    builder = Path("portable/AzaharFE-Native-Builder.exe").resolve()
    app = "Payload/AzaharIOS.app/"
    code_name = app + "Frameworks/AZNative.dylib"
    tag_name = app + "AZNative.txt"
    with tempfile.TemporaryDirectory() as work:
        out = Path(work) / "updated app.ipa"
        old = Path(work) / "previous app.ipa"
        def make_previous(tag, code):
            with zipfile.ZipFile(old, "w", compression=zipfile.ZIP_DEFLATED) as p:
                p.writestr(tag_name, tag)
                p.writestr(code_name, code)
                p.writestr(app + "Info.plist", b"old metadata")
                p.writestr(app + "Other.txt", b"must not be carried forward")
        def run_update(good):
            before = old.read_bytes()
            result = subprocess.run([str(builder), "--bundled", str(old), str(out)],
                                    cwd=work, timeout=120)
            assert (result.returncode == 0) == good, result.returncode
            assert out.exists() == good and before == old.read_bytes()
        tag = f"{title:016X}".encode()
        make_previous(tag, lib)
        run_update(True)
        with zipfile.ZipFile(out) as updated, zipfile.ZipFile(sys.argv[2]) as original:
            assert updated.testzip() is None
            assert len(updated.namelist()) == len(original.namelist()) + 2
            assert updated.read(code_name) == lib
            assert updated.read(tag_name) == tag
            assert updated.getinfo(code_name).external_attr >> 16 == 0o100755
            for filename in original.namelist():
                assert original.read(filename) == updated.read(filename), filename
        out.unlink()
        make_previous(f"{title+1:016X}".encode(), lib)
        run_update(False)
        make_previous(tag, lib[:48])
        run_update(False)
        print("Native update preserved the real base and matched library, rejected wrong title and truncated input")
