import os
from pathlib import Path
import plistlib
import re
import sys

from release_build import release_build

root = Path(__file__).resolve().parents[1]


def read_value(path, pattern):
    matches = re.findall(pattern, (root / path).read_text(encoding="utf-8"), re.MULTILINE)
    if len(matches) != 1:
        raise SystemExit(f"{path}: expected one match for {pattern}, found {len(matches)}")
    return matches[0]


version = r"([0-9]+\.[0-9]+\.[0-9]+)"
versions = {
    "app_version": read_value("src/main.pion", rf'^let app_version : String = "{version}"$'),
    "pion.toml": read_value("pion.toml", rf'^version = "{version}"$'),
    "MSIX": read_value("packaging/pack-msix.ps1", rf'^\s*\[string\]\$Version = "{version}\.[0-9]+",$'),
}
if len(set(versions.values())) != 1:
    raise SystemExit(f"Inconsistent release versions: {versions}")

expected_build = str(release_build(versions["app_version"]))

target = read_value(".github/workflows/macos.yml", r"^\s*MACOSX_DEPLOYMENT_TARGET: '([0-9]+\.[0-9]+)'$")
build = "scripts/build-mac.sh"
default = read_value(build, r'^export MACOSX_DEPLOYMENT_TARGET="\$\{MACOSX_DEPLOYMENT_TARGET:-([0-9]+\.[0-9]+)\}"$')
minimum = read_value(build, r"<key>LSMinimumSystemVersion</key><string>([^<]+)</string>")
if default != target or minimum != "$MACOSX_DEPLOYMENT_TARGET":
    raise SystemExit(f"macOS target {target}, build default {default}, plist template {minimum}")
for doc in ("README.md", "README.zh-CN.md"):
    major = read_value(doc, r"^(?:Requires|需要) macOS ([0-9]+)(?:\+| 或更新版本)")
    if major + ".0" != target:
        raise SystemExit(f"{doc}: macOS {major}+ differs from deployment target {target}")
entitlements_path = root / "packaging/macos/PinShot.entitlements"
if not entitlements_path.is_file():
    raise SystemExit("Missing packaging/macos/PinShot.entitlements")
ent = plistlib.loads(entitlements_path.read_bytes())
if ent.get("com.apple.security.device.audio-input") is not True:
    raise SystemExit("PinShot.entitlements must enable com.apple.security.device.audio-input")

if len(sys.argv) > 1:
    plist = plistlib.loads(Path(sys.argv[1]).read_bytes())
    if plist.get("CFBundleShortVersionString") != versions["app_version"]:
        raise SystemExit("Packaged CFBundleShortVersionString differs from the release version")
    actual_build = plist.get("CFBundleVersion")
    if actual_build != expected_build:
        raise SystemExit(f"Packaged CFBundleVersion {actual_build!r} must be the positive integer string {expected_build}")
    actual = plist["LSMinimumSystemVersion"]
    if actual != os.environ["MACOSX_DEPLOYMENT_TARGET"] or actual != target:
        raise SystemExit(f"Packaged LSMinimumSystemVersion {actual} differs from target {target}")
    mic_desc = plist.get("NSMicrophoneUsageDescription", "")
    if not isinstance(mic_desc, str) or not mic_desc.strip():
        raise SystemExit("Packaged Info.plist is missing NSMicrophoneUsageDescription")
print(f"PinShot {versions['app_version']}, macOS {target}, build {expected_build}")
