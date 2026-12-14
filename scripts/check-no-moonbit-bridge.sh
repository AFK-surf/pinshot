#!/bin/bash
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
if git grep -nE 'moonbit|pion_mb_|Moonbit_array_length' -- src/ native/ pion.toml; then
  echo "ERROR: forbidden MoonBit bridge reference found in src/, native/, or pion.toml" >&2
  exit 1
fi
echo "check-no-moonbit-bridge: ok (0 matches)"
