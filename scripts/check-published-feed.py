"""Recognize an already-published artifact during a retry of the first release."""

import base64
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

feed, archive, platform, build, version = sys.argv[1:]
try:
    outer = json.loads(Path(feed).read_bytes())
    envelope = outer["signed"]
    payload = base64.b64decode(envelope["release"], validate=True)
    signature = base64.b64decode(envelope["signature"], validate=True)
    key = base64.b64decode(os.environ["PION_RELEASE_PUBKEY"], validate=True)
    signed = json.loads(payload)
    file = Path(archive)
    with file.open("rb") as stream:
        sha256 = hashlib.file_digest(stream, "sha256").hexdigest()
    if (
        signed["kind"] != "pinshot" or signed["channel"] != "stable"
        or signed["version"] != version or signed["build"] != int(build)
        or signed["file"] != f"{platform}-{build}-{file.name}"
        or signed["sha256"] != sha256 or signed["size"] != file.stat().st_size
        or any(outer[field] != signed[field] for field in ("file", "sha256", "size", "version"))
        or outer["versionCode"] != signed["build"]
        or len(key) != 32 or len(signature) != 64
        or envelope["key"] != hashlib.sha256(key).hexdigest()[:16]
    ):
        raise ValueError("Existing receipt does not identify this release")

    with TemporaryDirectory() as folder:
        scratch = Path(folder)
        (scratch / "key").write_bytes(bytes.fromhex("302a300506032b6570032100") + key)
        (scratch / "signature").write_bytes(signature)
        (scratch / "payload").write_bytes(payload)
        result = subprocess.run(
            ["openssl", "pkeyutl", "-verify", "-pubin", "-keyform", "DER", "-rawin",
             "-inkey", str(scratch / "key"), "-sigfile", str(scratch / "signature"), "-in", str(scratch / "payload")],
            capture_output=True, check=False,
        )
        sys.exit(result.returncode)
except (KeyError, TypeError, ValueError, OSError):
    sys.exit(1)
