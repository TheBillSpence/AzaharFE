#!/usr/bin/env python3
"""Stamp public build identity; GitHub signs the final IPA separately."""
import hashlib
import json
import os
import plistlib
import sys
import tempfile
from pathlib import Path

IDENTITY = "AZBuildIdentity.json"
ENV_FIELDS = {
    "repository": "GITHUB_REPOSITORY",
    "ref": "GITHUB_REF",
    "commit": "GITHUB_SHA",
    "run_id": "GITHUB_RUN_ID",
    "run_attempt": "GITHUB_RUN_ATTEMPT",
}

def sha(data):
    return hashlib.sha256(data).hexdigest()

def stamp(app, env=os.environ):
    info_path = app / "Info.plist"
    info = plistlib.loads(info_path.read_bytes())
    metadata = {key: env.get(var, "") for key, var in ENV_FIELDS.items()}
    metadata.update(schema=1, version=info["CFBundleShortVersionString"],
                    build=info["CFBundleVersion"])
    if not all(metadata[k] for k in ENV_FIELDS):
        raise ValueError("Missing build identity environment fields")
    data = (json.dumps(metadata, sort_keys=True, separators=(",", ":")) + "\n").encode()
    (app / IDENTITY).write_bytes(data)
    info["AZBuildKey"] = sha(data)
    info_path.write_bytes(plistlib.dumps(info))
    return info["AZBuildKey"]

def verify(app):
    info = plistlib.loads((app / "Info.plist").read_bytes())
    data = (app / IDENTITY).read_bytes()
    metadata = json.loads(data)
    if (info.get("AZBuildKey") != sha(data)
            or metadata.get("schema") != 1
            or metadata.get("version") != info.get("CFBundleShortVersionString")
            or metadata.get("build") != info.get("CFBundleVersion")):
        raise ValueError("Build identity mismatch")
    return info["AZBuildKey"]

def self_test():
    with tempfile.TemporaryDirectory() as tmp:
        app = Path(tmp)
        (app / "Info.plist").write_bytes(plistlib.dumps({
            "CFBundleShortVersionString": "1.1.0", "CFBundleVersion": "18"}))
        env = {var: "test-" + key for key, var in ENV_FIELDS.items()}
        key = stamp(app, env)
        assert len(key) == 64 and verify(app) == key
        data = (app / IDENTITY).read_bytes()
        (app / IDENTITY).write_bytes(data + b" ")
        try:
            verify(app)
        except ValueError:
            pass
        else:
            raise AssertionError("Modified manifest was accepted")
        (app / IDENTITY).write_bytes(data)
        assert verify(app) == key
        info = plistlib.loads((app / "Info.plist").read_bytes())
        info["CFBundleVersion"] = "19"
        (app / "Info.plist").write_bytes(plistlib.dumps(info))
        try:
            verify(app)
        except ValueError:
            pass
        else:
            raise AssertionError("Changed build number was accepted")
    print("Build identity regression passed")

if __name__ == "__main__":
    if sys.argv[1:] == ["self-test"]:
        self_test()
    elif len(sys.argv) == 3 and sys.argv[1] in ("stamp", "verify"):
        print(f"Build key: {globals()[sys.argv[1]](Path(sys.argv[2]))}")
    else:
        raise SystemExit("Usage: release-identity.py stamp|verify APP or self-test")
