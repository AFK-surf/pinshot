#!/usr/bin/env bash
set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
publisher=$1
assets=$2
tag=$3
metadata=$(mktemp -d)
trap 'rm -r -- "$metadata"' EXIT
printf '%s\n' "$PION_RELEASE_CONFIG" > "$metadata/release.json"

[[ "$tag" == v* ]]
build=$(python3 "$script_dir/release_build.py" "${tag#v}")
public_base=$(python3 - "$metadata/release.json" <<'PY'
import json
import sys

with open(sys.argv[1], encoding="utf-8") as source:
    config = json.load(source)
if (
    config.get("kind") != "pinshot" or config.get("channel") != "stable"
    or config.get("allow_http", False) is not False
    or config.get("backend") != "s3" or config.get("region") != "auto"
    or config.get("bucket") != "pinshot" or config.get("prefix", "") != ""
    or config.get("public_base") != "https://pin-shot.pages.dev/dl"
):
    raise SystemExit("Expected the PinShot stable HTTPS feed at the root of the pinshot R2 bucket")
print(config["public_base"])
PY
)

publish() {
    local os=$1 arch=$2 file=$3 min_os=$4
    local input="$metadata/build-$os-$arch.json"
    printf '{"version":"%s","build":%s,"file":"%s","min_os":"%s","notes_url":"https://github.com/AFK-surf/pinshot/releases/tag/%s"}\n' \
        "${tag#v}" "$build" "$file" "$min_os" "$tag" > "$input"
    local initial=()
    if [[ ${PION_RELEASE_INITIAL:-} == true ]]; then
        local receipt="$metadata/latest-$os-$arch.json" status
        status=$(curl -sS --max-time 10 --output "$receipt" --write-out '%{http_code}' "$public_base/latest-$os-$arch.json")
        case "$status" in
            404) initial=(--initial) ;;
            200)
                if python3 "$script_dir/check-published-feed.py" "$receipt" "$assets/$file" "$os-$arch" "$build" "${tag#v}"; then
                    echo "Verified existing publication for $os/$arch (build $build)"
                    return
                fi
                ;;
            *) echo "Could not check $os/$arch feed (HTTP $status)" >&2; return 1 ;;
        esac
    fi
    "$publisher" publish "$metadata/release.json" "$os" "$arch" "$input" \
        --archive "$assets/$file" --expected-pubkey "$PION_RELEASE_PUBKEY" "${initial[@]}"
}
publish macos aarch64 PinShot-mac.zip 15.0
publish windows x86_64 pinshot.exe 10.0.19041
