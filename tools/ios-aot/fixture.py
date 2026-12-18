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
with zipfile.ZipFile("test base.ipa", "w") as ipa:
    ipa.writestr("Payload/AzaharIOS.app/Frameworks/azahar_libretro.dylib", b"AOT27 status=")
    ipa.writestr("Payload/AzaharIOS.app/Info.plist", b"fixture")
if len(sys.argv) > 1:
    with zipfile.ZipFile(sys.argv[1]) as z:
        assert z.testzip() is None and len(z.namelist()) == 4
        assert z.read("Payload/AzaharIOS.app/AZNative.txt") == f"{title:016X}".encode()
        lib = z.read("Payload/AzaharIOS.app/Frameworks/AZNative.dylib")
        assert struct.unpack_from("<4I", lib) == (0xfeedfacf, 0x0100000c, 0, 6)
        assert all(s in lib for s in [b"_az_layout", b"_az_text_hash", b"_az_title", b"_recomp_entries"])
        assert cart not in lib
        print("Verified ARM64 iOS game library and title manifest in packed test IPA")
