"""Inject the published Ed25519 verification key into a release build."""
import base64
import binascii
import os
from pathlib import Path

key = os.environ.get("PION_RELEASE_PUBKEY", "")
if not key:
    raise SystemExit("PION_RELEASE_PUBKEY is required for release builds")
try:
    raw = base64.b64decode(key, validate=True)
except (ValueError, binascii.Error):
    raise SystemExit("PION_RELEASE_PUBKEY must be a base64 Ed25519 public key")
if len(raw) != 32 or not any(raw) or base64.b64encode(raw).decode() != key:
    raise SystemExit("PION_RELEASE_PUBKEY must be a canonical base64 Ed25519 public key")
path = Path(__file__).resolve().parents[1] / "src/release_config.pion"
source = path.read_text(encoding="utf-8")
default = 'let release_public_key : String = ""'
if source.count(default) != 1:
    raise SystemExit("Expected one empty release public key declaration")
path.write_text(source.replace(default, f'let release_public_key : String = "{key}"'), encoding="utf-8")
