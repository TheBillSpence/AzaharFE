#!/usr/bin/env python3
"""Stamp and sign public build metadata; Sigstore separately attests exact IPA bytes."""
import hashlib
import json
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEY_HEADER = ROOT / "ios-app/AzaharIOS/AZPublisherKey.h"
IDENTITY = "AZBuildIdentity.json"
SIGNATURE = "AZBuildIdentity.sig"
SECRET = "AZAHARFE_ED25519_PRIVATE_KEY"
REPO = "TheBillSpence/AzaharFE"
REF = "refs/heads/SUPER-EXPERIMENTAL-DISPLAY"
DER_PREFIX = bytes.fromhex("302a300506032b6570032100")
ENV_FIELDS = {
    "repository": "GITHUB_REPOSITORY", "ref": "GITHUB_REF",
    "commit": "GITHUB_SHA", "run_id": "GITHUB_RUN_ID", "run_attempt": "GITHUB_RUN_ATTEMPT",
}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def openssl(*args):
    return subprocess.run([os.environ.get("AZ_OPENSSL", "openssl"), *map(str, args)],
                          check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE).stdout


def pinned_key():
    m = re.search(r'^#define AZ_PUBLISHER_PUBLIC_KEY_HEX "([0-9a-f]*)"$',
                  KEY_HEADER.read_text(), re.M)
    if not m or len(m[1]) not in (0, 64):
        raise ValueError("Malformed pinned Ed25519 public key")
    return bytes.fromhex(m[1])


def public_key(private_path):
    der = openssl("pkey", "-in", private_path, "-pubout", "-outform", "DER")
    if len(der) != len(DER_PREFIX) + 32 or not der.startswith(DER_PREFIX):
        raise ValueError("Private key must be Ed25519")
    return der[len(DER_PREFIX):]


def keygen(path):
    if path.resolve().is_relative_to(ROOT):
        raise ValueError("Private key must be created outside the repository")
    with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as output:
        output.write(openssl("genpkey", "-algorithm", "ED25519"))
    print("Public key (safe to share):", public_key(path).hex())
    print("Private PEM saved locally. Never commit, upload to chat, or print it.")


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
    (app / SIGNATURE).unlink(missing_ok=True)
    info["AZBuildKey"] = sha(data)
    info_path.write_bytes(plistlib.dumps(info))
    return info["AZBuildKey"]


def verify(app):
    info = plistlib.loads((app / "Info.plist").read_bytes())
    data = (app / IDENTITY).read_bytes()
    metadata = json.loads(data)
    if (info.get("AZBuildKey") != sha(data) or metadata.get("schema") != 1
            or metadata.get("version") != info.get("CFBundleShortVersionString")
            or metadata.get("build") != info.get("CFBundleVersion")
            or any(not isinstance(metadata.get(k), str) or not metadata[k] for k in ENV_FIELDS)):
        raise ValueError("Build identity mismatch")
    return info["AZBuildKey"]


def canonical(app):
    verify(app)
    m = json.loads((app / IDENTITY).read_bytes())
    if m["repository"] != REPO or m["ref"] != REF:
        raise ValueError("Publisher signing requires canonical repository and branch")
    return m


def verify_publisher(app, key):
    canonical(app)
    signature = app / SIGNATURE
    if len(key) != 32 or signature.stat().st_size != 64:
        raise ValueError("Missing or invalid publisher key/signature")
    with tempfile.TemporaryDirectory() as tmp:
        public = Path(tmp) / "public.der"
        public.write_bytes(DER_PREFIX + key)
        openssl("pkeyutl", "-verify", "-pubin", "-keyform", "DER", "-inkey", public,
                "-rawin", "-in", app / IDENTITY, "-sigfile", signature)


def sign(app, pem, key):
    canonical(app)
    signature = app / SIGNATURE
    signature.unlink(missing_ok=True)
    if not key or not pem:
        if key or pem:
            raise ValueError("Publisher key configuration incomplete; configure both public pin and private secret")
        print("Publisher key not provisioned: building unsigned metadata (unverified in app)")
        return False
    with tempfile.TemporaryDirectory() as tmp:
        private = Path(tmp) / "private.pem"
        with os.fdopen(os.open(private, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "wb") as output:
            output.write(pem.encode())
        if public_key(private) != key:
            raise ValueError("Private signing key does not match pinned public key")
        try:
            raw = openssl("pkeyutl", "-sign", "-inkey", private, "-rawin", "-in", app / IDENTITY)
            if len(raw) != 64:
                raise ValueError("Unexpected Ed25519 signature length")
            signature.write_bytes(raw)
            verify_publisher(app, key)
        except Exception:
            signature.unlink(missing_ok=True)
            raise
    print("Ed25519 publisher manifest signature verified")
    return True


def rejected(fn):
    try:
        fn()
    except (ValueError, OSError, subprocess.CalledProcessError):
        return
    raise AssertionError("Invalid build identity/signature accepted")


def self_test(fixture=None):
    with tempfile.TemporaryDirectory() as tmp:
        app = Path(tmp) / "app"
        app.mkdir()
        info_path = app / "Info.plist"
        info_path.write_bytes(plistlib.dumps({
            "CFBundleShortVersionString": "1.1.0", "CFBundleVersion": "18"}))
        env = dict(GITHUB_REPOSITORY=REPO, GITHUB_REF=REF, GITHUB_SHA="test-commit",
                   GITHUB_RUN_ID="123", GITHUB_RUN_ATTEMPT="1")
        fingerprint = stamp(app, env)
        assert len(fingerprint) == 64 and verify(app) == fingerprint
        private = Path(tmp) / "test.pem"
        pem = openssl("genpkey", "-algorithm", "ED25519").decode()
        private.write_text(pem)
        pub = public_key(private)
        assert sign(app, pem, pub)
        verify_publisher(app, pub)
        if fixture:
            fixture.mkdir(parents=True, exist_ok=True)
            for name in ("Info.plist", IDENTITY, SIGNATURE):
                shutil.copyfile(app / name, fixture / name)
            (fixture / "test-public-key.raw").write_bytes(pub)
        manifest = (app / IDENTITY).read_bytes()
        sig = (app / SIGNATURE).read_bytes()
        (app / IDENTITY).write_bytes(manifest + b" ")
        rejected(lambda: verify(app))
        info = plistlib.loads(info_path.read_bytes())
        info["AZBuildKey"] = sha(manifest + b" ")
        info_path.write_bytes(plistlib.dumps(info))
        verify(app)
        rejected(lambda: verify_publisher(app, pub))
        stamp(app, env)
        assert sign(app, pem, pub)
        (app / SIGNATURE).write_bytes(bytes([sig[0] ^ 1]) + sig[1:])
        rejected(lambda: verify_publisher(app, pub))
        rejected(lambda: sign(app, pem, bytes(32)))
        assert not (app / SIGNATURE).exists()
        assert not sign(app, "", b"")
        rejected(lambda: sign(app, "", pub))
        rejected(lambda: sign(app, pem, b""))
        info = plistlib.loads(info_path.read_bytes())
        info["CFBundleVersion"] = "19"
        info_path.write_bytes(plistlib.dumps(info))
        rejected(lambda: verify(app))
    print("Build identity and Ed25519 regression passed")


if __name__ == "__main__":
    try:
        if len(sys.argv) in (2, 3) and sys.argv[1] == "self-test":
            self_test(Path(sys.argv[2]) if len(sys.argv) == 3 else None)
        elif len(sys.argv) == 3:
            cmd, arg = sys.argv[1], Path(sys.argv[2])
            if cmd in ("stamp", "verify"):
                print(f"Build key: {globals()[cmd](arg)}")
            elif cmd == "keygen":
                keygen(arg)
            elif cmd == "sign":
                sign(arg, os.environ.get(SECRET, ""), pinned_key())
            elif cmd == "verify-publisher":
                verify_publisher(arg, pinned_key())
                print("Pinned publisher manifest signature verified")
            else:
                raise ValueError("Unknown command")
        else:
            raise ValueError("Usage: release-identity.py stamp|verify|sign|verify-publisher APP; keygen PRIVATE_PEM; self-test [FIXTURE]")
    except subprocess.CalledProcessError:
        raise SystemExit("OpenSSL Ed25519 operation failed") from None
