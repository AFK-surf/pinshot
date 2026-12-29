import base64
import hashlib
import itertools
import json
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch
from urllib.error import HTTPError

import publish_feeds as feeds

WORKFLOW = (Path(__file__).resolve().parents[1] / ".github/workflows/release.yml").read_text()
VERSION = "1.2.3"
BUILD = feeds.release_build(VERSION)
MAC = "PinShot-mac.zip"
WIN = "pinshot.exe"


class PublishFeedsTest(unittest.TestCase):
    def setUp(self):
        folder = TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.assets = self.root / "assets"
        self.assets.mkdir()
        self.public_key = self.make_key("current")
        self.previous_key = self.make_key("previous")
        self.archive(MAC)
        self.archive(WIN)
        self.env = {
            "PION_RELEASE_CONFIG": json.dumps(dict(
                kind="pinshot", channel="stable", backend="s3", region="auto",
                bucket="pinshot", public_base=feeds.PUBLIC_BASE,
            )),
            "PION_RELEASE_ED25519_SEED": "test-seed",
            "PION_RELEASE_PUBKEY": self.public_key,
        }

    def make_key(self, name):
        path = self.root / name
        subprocess.run(["openssl", "genpkey", "-algorithm", "ED25519", "-out", path], check=True)
        der = subprocess.check_output(["openssl", "pkey", "-in", path, "-pubout", "-outform", "DER"])
        return base64.b64encode(der[-32:]).decode()

    def manifest(self, archive, *, version=VERSION, build=BUILD, artifact=None, key_name="current", extra_signed=None, extra_outer=None):
        artifact = archive.read_bytes() if artifact is None else artifact
        platform = "macos-aarch64" if archive.name == MAC else "windows-x86_64"
        signed = dict(kind="pinshot", channel="stable", version=version, build=build,
                      file=f"{platform}-{build}-{archive.name}", size=len(artifact),
                      sha256=hashlib.sha256(artifact).hexdigest())
        if extra_signed:
            signed.update(extra_signed)
        payload = json.dumps(signed, separators=(",", ":"), sort_keys=True).encode()
        payload_path = self.root / "payload"
        payload_path.write_bytes(payload)
        signature = subprocess.check_output(
            ["openssl", "pkeyutl", "-sign", "-rawin", "-inkey", self.root / key_name, "-in", payload_path],
        )
        key = self.public_key if key_name == "current" else self.previous_key
        manifest = {field: signed[field] for field in ("file", "version", "sha256", "size")}
        manifest.update(versionCode=build, signed={
            "key": hashlib.sha256(base64.b64decode(key)).hexdigest()[:16],
            "release": base64.b64encode(payload).decode(),
            "signature": base64.b64encode(signature).decode(),
        })
        if extra_outer:
            manifest.update(extra_outer)
        return json.dumps(manifest).encode()

    def archive(self, name):
        archive = self.assets / name
        archive.write_bytes(name.encode())
        return archive

    def publish(self):
        feeds.publish_feeds(Path("pion-release"), self.assets, f"v{VERSION}", self.env)

    def test_configuration(self):
        check = WORKFLOW.split("        id: configured\n", 1)[1]
        check = check.split("        run: |\n", 1)[1].split("      - uses:", 1)[0]
        names = (
            "SIGNING_SEED", "PION_RELEASE_PUBKEY", "PION_RELEASE_CONFIG",
            "R2_ACCESS_KEY", "R2_SECRET_KEY", "PION_RELEASE_PREV_PUBKEY",
        )
        with TemporaryDirectory() as directory:
            output = Path(directory) / "output"
            for enabled in itertools.product((False, True), repeat=len(names)):
                with self.subTest(enabled=enabled):
                    output.write_text("")
                    env = dict(zip(names, ("set" if value else "" for value in enabled)))
                    result = subprocess.run(
                        ["bash", "-e", "-c", check],
                        env={**os.environ, **env, "GITHUB_OUTPUT": str(output), "FREEZE_LEGACY_FEED": ""},
                        capture_output=True,
                    )
                    if all(enabled[:5]):
                        self.assertEqual((result.returncode, output.read_text()), (0, "ready=true\n"))
                    elif any(enabled):
                        self.assertEqual((result.returncode, output.read_text()), (1, ""))
                    else:
                        self.assertEqual((result.returncode, output.read_text()), (0, "ready=false\n"))

    def test_legacy_publish_waits_for_unified(self):
        self.assertIn(
            "  publish:\n"
            "    needs: [release, publish-unified]\n"
            "    if: needs.publish-unified.outputs.ready == 'true' || "
            "needs.publish-unified.outputs.legacy_frozen == 'true'\n",
            WORKFLOW,
        )
        self.assertIn("ready: ${{ steps.configured.outputs.ready }}", WORKFLOW)

    def test_retry_after_windows_fails(self):
        live = {}
        attempts = []
        real_run = subprocess.run

        def run(command, **kwargs):
            if command[0] != "pion-release":
                return real_run(command, **kwargs)
            platform = f"{command[3]}-{command[4]}"
            self.assertIn("--initial", command)
            self.assertNotIn("--delta-mode", command)
            self.assertNotIn("--prev-pubkey", command)
            metadata = json.loads(Path(command[5]).read_text())
            self.assertEqual(metadata["build"], BUILD)
            attempts.append(platform)
            if len(attempts) == 2:
                raise subprocess.CalledProcessError(1, command)
            archive = Path(command[command.index("--archive") + 1])
            self.assertEqual(metadata["file"], archive.name)
            live[f"latest-{platform}.json"] = self.manifest(archive)

        with patch.object(feeds, "read_manifest", side_effect=lambda url: live.get(url.rsplit("/", 1)[1])):
            with patch.object(feeds.subprocess, "run", side_effect=run):
                with self.assertRaisesRegex(ValueError, "windows-x86_64: publisher failed"):
                    self.publish()
                self.publish()
                self.publish()
        self.assertEqual(attempts, ["macos-aarch64", "windows-x86_64", "windows-x86_64"])
        self.assertEqual(len(live), 2)

    def test_reject_same_build_with_different_bytes(self):
        archive = self.assets / MAC
        with patch.object(feeds, "read_manifest", return_value=self.manifest(archive, artifact=b"other")):
            with self.assertRaisesRegex(ValueError, "different artifact"):
                self.publish()

    def test_reject_tampered_signature_and_public_fields(self):
        archive = self.assets / MAC
        for field, value, error in (
            ("versionCode", 100, "public fields"),
            ("sha256", "0" * 64, "public fields"),
            ("signature", base64.b64encode(bytes(64)).decode(), "Invalid manifest signature"),
        ):
            with self.subTest(field=field):
                body = json.loads(self.manifest(archive))
                target = body["signed"] if field == "signature" else body
                target[field] = value
                with patch.object(feeds, "read_manifest", return_value=json.dumps(body).encode()):
                    with self.assertRaisesRegex(ValueError, error):
                        self.publish()

    def test_refuse_newer_live_build(self):
        archive = self.assets / MAC
        with patch.object(feeds, "read_manifest", return_value=self.manifest(archive, build=BUILD + 1)):
            with self.assertRaisesRegex(ValueError, "newer than build"):
                self.publish()

    def test_rotation_updates_older_manifest(self):
        archive = self.assets / MAC
        body = self.manifest(archive, build=BUILD - 1, key_name="previous")
        real_run = subprocess.run
        calls = []

        def dispatch(command, **kwargs):
            if command[0] == "pion-release":
                calls.append(command)
                return
            return real_run(command, **kwargs)

        with patch.object(feeds, "read_manifest", side_effect=[body, body, None]):
            with patch.object(feeds.subprocess, "run", side_effect=dispatch):
                with self.assertRaisesRegex(ValueError, "Untrusted manifest key"):
                    self.publish()
                self.env["PION_RELEASE_PREV_PUBKEY"] = self.previous_key
                self.publish()
        self.assertEqual(len(calls), 2)
        self.assertEqual(
            calls[0][-6:],
            ["--prev-pubkey", self.previous_key, "--delta-mode", "mac-zip", "--delta-deadline-sec", "15"],
        )
        self.assertEqual(calls[1][-3:], ["--prev-pubkey", self.previous_key, "--initial"])
        self.assertNotIn("--initial", calls[0])
        self.assertNotIn("--delta-mode", calls[1])

    def test_invalid_or_duplicate_keys(self):
        for key in (self.public_key, base64.b64encode(b"short").decode()):
            with self.subTest(key=key):
                self.env["PION_RELEASE_PREV_PUBKEY"] = key
                with patch.object(feeds, "read_manifest") as read:
                    with self.assertRaisesRegex(ValueError, "distinct 32-byte"):
                        self.publish()
                    read.assert_not_called()

    def test_only_404_means_initial(self):
        url = "https://updates.example.com/latest-linux-x86_64.json"
        for code in (404, 503):
            with self.subTest(code=code):
                with patch.object(feeds, "urlopen", side_effect=HTTPError(url, code, "", None, None)) as open_manifest:
                    if code == 404:
                        self.assertIsNone(feeds.read_manifest(url))
                    else:
                        with self.assertRaisesRegex(ValueError, "HTTP 503"):
                            feeds.read_manifest(url)
                    self.assertEqual(open_manifest.call_args.args[0].get_header("User-agent"), "pinshot-release/1.0")

    def test_incremental_publish_enables_platform_delta_modes(self):
        prev_version, next_version = "1.0.69", "1.0.70"
        prev_build = feeds.release_build(prev_version)
        next_build = feeds.release_build(next_version)
        self.assertGreater(prev_build, 2**31 - 1)
        self.assertGreater(next_build, prev_build)
        self.assertEqual((prev_build, next_build), (10_000_000_069, 10_000_000_070))

        live = {
            "latest-macos-aarch64.json": self.manifest(
                self.assets / MAC,
                version=prev_version,
                build=prev_build,
                extra_signed={
                    "raw": {"size": 100, "sha256": "a" * 64},
                    "deltas": [{
                        "from": prev_build - 1,
                        "file": f"macos-aarch64-{prev_build}-from-{prev_build - 1}.sfdelta",
                        "size": 10,
                        "sha256": "b" * 64,
                    }],
                },
                extra_outer={
                    "raw": {"size": 100, "sha256": "a" * 64},
                    "deltas": [{
                        "from": prev_build - 1,
                        "file": f"macos-aarch64-{prev_build}-from-{prev_build - 1}.sfdelta",
                        "size": 10,
                        "sha256": "b" * 64,
                    }],
                },
            ),
            "latest-windows-x86_64.json": self.manifest(
                self.assets / WIN,
                version=prev_version,
                build=prev_build,
                extra_signed={
                    "raw": {"size": 100, "sha256": "a" * 64},
                    "deltas": [{
                        "from": prev_build - 1,
                        "file": f"windows-x86_64-{prev_build}-from-{prev_build - 1}.sfdelta",
                        "size": 10,
                        "sha256": "b" * 64,
                    }],
                },
                extra_outer={
                    "raw": {"size": 100, "sha256": "a" * 64},
                    "deltas": [{
                        "from": prev_build - 1,
                        "file": f"windows-x86_64-{prev_build}-from-{prev_build - 1}.sfdelta",
                        "size": 10,
                        "sha256": "b" * 64,
                    }],
                },
            ),
        }
        calls = []
        real_run = subprocess.run

        def dispatch(command, **kwargs):
            if command[0] == "pion-release":
                calls.append(command)
                return
            return real_run(command, **kwargs)

        with patch.object(feeds, "read_manifest", side_effect=lambda url: live[url.rsplit("/", 1)[1]]):
            with patch.object(feeds.subprocess, "run", side_effect=dispatch):
                feeds.publish_feeds(Path("pion-release"), self.assets, f"v{next_version}", self.env)

        self.assertEqual(len(calls), 2)
        self.assertNotIn("--initial", calls[0])
        self.assertEqual(calls[0][-4:], ["--delta-mode", "mac-zip", "--delta-deadline-sec", "15"])
        self.assertNotIn("--initial", calls[1])
        self.assertEqual(calls[1][-4:], ["--delta-mode", "binary", "--delta-deadline-sec", "15"])

    def test_verify_manifest_accepts_raw_and_deltas(self):
        version = "1.0.70"
        build = feeds.release_build(version)
        self.assertEqual(build, 10_000_000_070)
        self.assertGreater(build, 2**31 - 1)
        keys = {hashlib.sha256(base64.b64decode(self.public_key)).hexdigest()[:16]: base64.b64decode(self.public_key)}
        live = {}
        for platform, filename in (
            ("macos-aarch64", MAC),
            ("windows-x86_64", WIN),
        ):
            extra = {
                "raw": {"size": 100, "sha256": "a" * 64},
                "deltas": [{
                    "from": build - 1,
                    "file": f"{platform}-{build}-from-{build - 1}.sfdelta",
                    "size": 12,
                    "sha256": "c" * 64,
                }],
            }
            body = self.manifest(
                self.assets / filename,
                version=version,
                build=build,
                extra_signed=extra,
                extra_outer=extra,
            )
            signed = feeds.verify_manifest(body, platform, keys)
            self.assertEqual(signed["build"], build)
            self.assertEqual(signed["raw"], extra["raw"])
            self.assertEqual(signed["deltas"], extra["deltas"])
            live[f"latest-{platform}.json"] = body

        real_run = subprocess.run

        def no_publish(command, **kwargs):
            if command[0] == "pion-release":
                raise AssertionError("should not republish")
            return real_run(command, **kwargs)

        with patch.object(feeds, "read_manifest", side_effect=lambda url: live[url.rsplit("/", 1)[1]]):
            with patch.object(feeds.subprocess, "run", side_effect=no_publish):
                feeds.publish_feeds(Path("pion-release"), self.assets, f"v{version}", self.env)


if __name__ == "__main__":
    unittest.main()
