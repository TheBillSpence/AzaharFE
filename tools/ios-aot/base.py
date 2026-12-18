"""Verify a workflow-produced base before including it in the test kit."""
import json
import plistlib
import re
import struct
import sys
import zipfile

app = "Payload/AzaharIOS.app/"
with zipfile.ZipFile(sys.argv[1]) as z:
    assert z.testzip() is None
    assert len(set(z.namelist())) == len(z.namelist())
    for name in z.namelist():
        assert name.startswith("Payload/") and ".." not in name.split("/")
        assert "AZNative." not in name and not name.lower().endswith((".cci", ".3ds", ".cxi"))
    manifest = json.loads(z.read(app + "AZBuildIdentity.json"))
    info = plistlib.loads(z.read(app + "Info.plist"))
    number = manifest["build"]
    assert re.fullmatch("[0-9]+", number)
    assert number == info["CFBundleVersion"] and int(number) >= 89
    assert manifest["repository"] == "TheBillSpence/AzaharFE"
    assert manifest["ref"] == "refs/heads/experiment/arm64-aot"
    core = z.read(app + "Frameworks/azahar_libretro.dylib")
    for image in [z.read(app + info["CFBundleExecutable"]), core]:
        assert struct.unpack_from("<II", image) == (0xfeedfacf, 0x0100000c)
    assert b"AOT27 status=" in core
    if int(number) >= 90:
        assert b"AOT27 hints1=" in core
    print(number)
