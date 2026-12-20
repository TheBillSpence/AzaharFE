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
        assert "AZNative." not in name and "AZNative-" not in name and not name.lower().endswith((".cci", ".3ds", ".cxi"))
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
    if int(number) >= 95:
        frontend = z.read(app + info["CFBundleExecutable"])
        for marker in (b"azahar_ios_jit_promote", b"AzaharAOTIndexed", b"AZNative-"):
            assert marker in frontend and marker in core, marker
        assert b"FLIGHT27 v8 gameID=" in frontend
    if int(number) == 91:
        frontend = z.read(app + info["CFBundleExecutable"])
        assert manifest["commit"] == "d49fe40efa94e58fb6067aed0a7b2d1d87860711"
        for marker in (b"METAL27 scheduled=", b"effectiveDepth=", b"Native ARM64 code ran"):
            assert marker in frontend, marker
        for marker in (b"gap_mpx=", b"compiler pipelines=", b"AZNative.dylib"):
            assert marker in core, marker
        for marker in (b"azahar_ios_vk_take_present_stats", b"AzaharPipelineBias"):
            assert marker in frontend and marker in core, marker
        import hashlib
        with open(sys.argv[1], "rb") as file:
            print("Verified base SHA256", hashlib.sha256(file.read()).hexdigest(), file=sys.stderr)
    print(number)
