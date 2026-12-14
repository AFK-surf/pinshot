#!/bin/bash
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
if [ -e native/moonbit.h ] || [ -e native/pion_ps_bridge.c ]; then
  echo "ERROR: forbidden MoonBit bridge file exists (native/moonbit.h or native/pion_ps_bridge.c)" >&2
  exit 1
fi
if git grep -niE 'moonbit|pion_mb_|pion_ps_bridge' -- src/ native/ pion.toml; then
  echo "ERROR: forbidden MoonBit bridge reference found in src/, native/, or pion.toml" >&2
  exit 1
fi
echo "check-no-moonbit-bridge: ok (0 matches)"
