"""Publish and verify PinShot's signed platform update feeds."""

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
from urllib.error import HTTPError
from urllib.parse import urlsplit
from urllib.request import Request, urlopen

from release_build import release_build

MANIFEST_LIMIT = 1024 * 1024
MAX_BUILD = 2**53 - 1
PUBLIC_BASE = "https://pin-shot.pages.dev/dl"
PLATFORMS = (
    ("macos", "aarch64", "PinShot-mac.zip", "15.0", "mac-zip"),
    ("windows", "x86_64", "pinshot.exe", "10.0.19041", "binary"),
)


def read_manifest(url):
    try:
        with urlopen(Request(url, headers={"Cache-Control": "no-cache", "User-Agent": "pinshot-release/1.0"}), timeout=10) as response:
            if response.status != 200 or urlsplit(response.url).scheme != "https":
                raise ValueError("Expected an HTTP 200 manifest over HTTPS")
            body = response.read(MANIFEST_LIMIT + 1)
            if len(body) > MANIFEST_LIMIT:
                raise ValueError("Public manifest exceeds the size limit")
            return body
    except HTTPError as error:
        error.close()
        if error.code == 404 and urlsplit(error.url).scheme == "https":
            return None
        raise ValueError(f"Public manifest request failed (HTTP {error.code})") from error


def verify_manifest(body, platform, keys):
    outer = json.loads(body)
    envelope = outer["signed"]
    key = keys.get(envelope["key"])
    payload = base64.b64decode(envelope["release"], validate=True)
    signature = base64.b64decode(envelope["signature"], validate=True)
    if key is None or len(signature) != 64:
        raise ValueError("Untrusted manifest key or invalid signature")
    with TemporaryDirectory() as directory:
        scratch = Path(directory)
        # DER SubjectPublicKeyInfo header for a raw Ed25519 public key.
        (scratch / "key").write_bytes(bytes.fromhex("302a300506032b6570032100") + key)
        (scratch / "signature").write_bytes(signature)
        (scratch / "payload").write_bytes(payload)
        result = subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-pubin", "-keyform", "DER", "-rawin",
             "-inkey", "key", "-sigfile", "signature", "-in", "payload"],
            cwd=scratch, capture_output=True,
        )
        if result.returncode:
            raise ValueError("Invalid manifest signature")
    signed = json.loads(payload)
    build = signed["build"]
    if (
        signed["kind"] != "pinshot" or signed["channel"] != "stable"
        or type(build) is not int or not 0 < build <= MAX_BUILD
        or type(outer["versionCode"]) is not int or outer["versionCode"] != build
        or not signed["file"].startswith(f"{platform}-{build}-")
        or not re.fullmatch(r"[a-f0-9]{64}", signed["sha256"])
        or any(outer[field] != signed[field] for field in ("version", "file", "sha256", "size"))
    ):
        raise ValueError("Signed manifest does not match the platform or public fields")
    return signed


def publish_feeds(publisher, assets, tag, env):
    config = json.loads(env["PION_RELEASE_CONFIG"])
    if (
        not isinstance(config, dict)
        or config.get("kind") != "pinshot" or config.get("channel") != "stable"
        or config.get("allow_http", False) is not False
        or config.get("backend") != "s3" or config.get("region") != "auto"
        or config.get("bucket") != "pinshot" or config.get("prefix", "") != ""
        or config.get("public_base") != PUBLIC_BASE
    ):
        raise ValueError("Expected the PinShot stable HTTPS feed at the root of the pinshot R2 bucket")
    if not tag.startswith("v"):
        raise ValueError("Expected a release tag starting with v")
    version = tag[1:]
    build = release_build(version)
    expected = env["PION_RELEASE_PUBKEY"]
    previous = env.get("PION_RELEASE_PREV_PUBKEY")
    keys = {}
    for value in (expected, previous) if previous else (expected,):
        key = base64.b64decode(value, validate=True)
        if len(key) != 32 or key in keys.values():
            raise ValueError("Update public keys must be distinct 32-byte Ed25519 keys")
        keys[hashlib.sha256(key).hexdigest()[:16]] = key


    for _, _, name, _, _ in PLATFORMS:
        if not (assets / name).is_file():
            raise ValueError(f"Missing release asset {name}")

    with TemporaryDirectory() as directory:
        config_path = Path(directory) / "release.json"
        config_path.write_text(json.dumps(config), encoding="utf-8")
        metadata = Path(directory) / "build.json"
        for os_name, arch, name, min_os, delta_mode in PLATFORMS:
            platform = f"{os_name}-{arch}"
            archive = assets / name
            try:
                body = read_manifest(f"{PUBLIC_BASE}/latest-{platform}.json")
                if body is not None:
                    live = verify_manifest(body, platform, keys)
                    if live["build"] > build:
                        raise ValueError(f"Live build {live['build']} is newer than build {build}")
                    if live["build"] == build:
                        with archive.open("rb") as stream:
                            digest = hashlib.file_digest(stream, "sha256").hexdigest()
                        if (
                            live["sha256"] != digest or live["size"] != archive.stat().st_size
                            or live["version"] != version or live["file"] != f"{platform}-{build}-{name}"
                        ):
                            raise ValueError(f"Live build {build} identifies a different artifact")
                        print(f"Verified existing publication for {platform} (build {build})", flush=True)
                        continue
            except (OSError, KeyError, TypeError, ValueError) as error:
                raise ValueError(f"{platform}: {error}") from error

            metadata.write_text(json.dumps({
                "version": version, "build": build, "file": name, "min_os": min_os,
                "notes_url": f"https://github.com/AFK-surf/pinshot/releases/tag/{tag}",
            }), encoding="utf-8")
            command = [str(publisher), "publish", str(config_path), os_name, arch, str(metadata),
                       "--archive", str(archive), "--expected-pubkey", expected]
            if previous:
                command.extend(["--prev-pubkey", previous])
            if body is None:
                command.append("--initial")
            else:
                command.extend(["--delta-mode", delta_mode, "--delta-deadline-sec", "15"])
            try:
                subprocess.run(command, env=env, check=True)
            except subprocess.CalledProcessError as error:
                raise ValueError(f"{platform}: publisher failed (exit {error.returncode})") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("publisher", type=Path)
    parser.add_argument("assets", type=Path)
    parser.add_argument("tag")
    args = parser.parse_args()
    try:
        publish_feeds(args.publisher, args.assets, args.tag, os.environ)
    except (KeyError, TypeError, ValueError, OSError) as error:
        sys.exit(f"Update publishing: {error}")


if __name__ == "__main__":
    main()
