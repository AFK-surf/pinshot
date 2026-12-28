#!/bin/bash
set -eu
# Keep bundle permissions independent of the invoking shell's umask.
umask 022
export MACOSX_DEPLOYMENT_TARGET="${MACOSX_DEPLOYMENT_TARGET:-15.0}"
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
mkdir -p out/Release out/build
PIONC="${PIONC:-pionc}"
"$PIONC" build --release . -o out/Release/PinShot
echo "build-mac.sh: out/Release/PinShot"

ver=$(sed -n 's/^let app_version : String = "\(.*\)"$/\1/p' "$root/src/main.pion")
build=$(python3 "$root/scripts/release_build.py" "$ver")
app="$root/out/build/PinShot.app"
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
cp "$root/out/Release/PinShot" "$app/Contents/MacOS/PinShot"
chmod 755 "$app/Contents/MacOS/PinShot"
cat > "$app/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleExecutable</key><string>PinShot</string>
  <key>CFBundleIdentifier</key><string>io.github.pengx17.PinShot</string>
  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
  <key>CFBundleName</key><string>PinShot</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>${ver}</string>
  <key>CFBundleVersion</key><string>${build}</string>
  <key>LSMinimumSystemVersion</key><string>$MACOSX_DEPLOYMENT_TARGET</string>
  <key>NSMicrophoneUsageDescription</key><string>录屏时录下你的讲解。只在你打开麦克风并开始录制后使用。</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST

export PINSHOT_ROOT="$root"
# shellcheck source=packaging/macos/bundle.sh
source "$root/packaging/macos/bundle.sh"
app_bundle "$app"
codesign --force --deep --entitlements "$PINSHOT_ROOT/packaging/macos/PinShot.entitlements" --sign - "$app"
rm -f "$root/out/build/PinShot-mac.zip" "$root/out/build/PinShot-mac.dmg"
# Archive only signed payload files, in a fixed order with ZIP epoch timestamps.
python3 - "$app" "$root/out/build/PinShot-mac.zip" <<'PY'
import os
from pathlib import Path
import sys
import zipfile

app = Path(sys.argv[1])
with zipfile.ZipFile(sys.argv[2], "w") as archive:
    for path in sorted(app.rglob("*")):
        if path.is_symlink() or path.is_file():
            entry = zipfile.ZipInfo(path.relative_to(app.parent).as_posix())
            entry.create_system = 3
            if path.is_symlink():
                entry.external_attr = 0o120777 << 16
                archive.writestr(entry, os.fsencode(os.readlink(path)))
            else:
                entry.external_attr = (0o100755 if path.stat().st_mode & 0o111 else 0o100644) << 16
                archive.writestr(entry, path.read_bytes(), zipfile.ZIP_DEFLATED)
PY
dmg_work=$(mktemp -d "${TMPDIR:-/tmp}/pinshot-dmg.XXXXXX")
trap 'rm -rf "$dmg_work"' EXIT
dmg_stage="$dmg_work/stage"
mkdir "$dmg_stage"
ditto "$app" "$dmg_stage/PinShot.app"
ln -s /Applications "$dmg_stage/Applications"
python3 "$root/packaging/macos/dmg.py" "$dmg_stage" "$root/out/build/PinShot-mac.dmg"
echo "build-mac.sh: out/build/PinShot-mac.dmg ($(wc -c < "$root/out/build/PinShot-mac.dmg") bytes), PinShot-mac.zip ($(wc -c < "$root/out/build/PinShot-mac.zip") bytes)"
