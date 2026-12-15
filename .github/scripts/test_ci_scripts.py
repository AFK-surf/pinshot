#!/usr/bin/env python3
"""Unit tests of pack_ci_cas.py and prune_caches.py: `python3 -m unittest discover -s .github/scripts -p 'test_*.py'`."""

import http.client
import io
import json
import os
import stat
import subprocess
import sys
import tempfile
import unittest
import urllib.error
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import pack_ci_cas  # noqa: E402
import prune_caches  # noqa: E402


def report(**over):
    doc = {
        "ok": True, "action": "pack-ci", "before_bytes": 100, "after_bytes": 40, "failed_evictions": 0,
        "working_set": {"kept_entries": 3, "kept_bytes": 40, "removed_entries": 5, "removed_bytes": 60},
        "kept_git_revs": 7, "pruned_git_revs": 1,
    }
    doc.update(over)
    return json.dumps(doc)


class Done:
    def __init__(self, returncode=0, stdout="", stderr=""):
        self.returncode, self.stdout, self.stderr = returncode, stdout, stderr


class PackValidate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.cas = os.path.join(self.tmp.name, "pion-cas")
        os.makedirs(os.path.join(self.cas, "obj", "ab"))
        with open(os.path.join(self.cas, "index.tsv"), "w") as f:
            f.write("k\t1\t2\n")
        with open(os.path.join(self.cas, "obj", "ab", "unit.o"), "wb") as f:
            f.write(b"\x7fobj")

    def tearDown(self):
        for root, dirs, _ in os.walk(self.tmp.name):
            for d in dirs:
                os.chmod(os.path.join(root, d), 0o755)
        self.tmp.cleanup()

    def test_ok(self):
        ok, reason, doc = pack_ci_cas.validate(0, "log line\n" + report() + "\n", self.cas)
        self.assertTrue(ok, reason)
        self.assertEqual(doc["after_bytes"], 40)

    def test_nonzero_exit(self):
        ok, reason, _ = pack_ci_cas.validate(1, '{"ok":false,"error":"boom"}', self.cas)
        self.assertFalse(ok)
        self.assertIn("exited 1", reason)

    def test_not_ok(self):
        self.assertFalse(pack_ci_cas.validate(0, report(ok=False), self.cas)[0])
        self.assertFalse(pack_ci_cas.validate(0, report(ok="true"), self.cas)[0])

    def test_no_or_bad_json(self):
        self.assertFalse(pack_ci_cas.validate(0, "", self.cas)[0])
        self.assertFalse(pack_ci_cas.validate(0, "pack-ci: 4 lines of text\n", self.cas)[0])
        self.assertFalse(pack_ci_cas.validate(0, "[1, 2]", self.cas)[0])

    def test_failed_evictions_anywhere(self):
        self.assertFalse(pack_ci_cas.validate(0, report(failed_evictions=2), self.cas)[0])
        nested = report(working_set={"kept_entries": 1, "detail": [{"failed_evictions": 1}]})
        ok, reason, _ = pack_ci_cas.validate(0, nested, self.cas)
        self.assertFalse(ok)
        self.assertIn("failed evictions", reason)
        for v in (None, True, False, 0.0, "0", -1):
            self.assertFalse(pack_ci_cas.validate(0, report(failed_evictions=v), self.cas)[0], v)
        # (no sum: a -1 somewhere does not cancel a 1 elsewhere)
        cancel = report(failed_evictions=-1, working_set={"kept_entries": 1, "failed_evictions": 1})
        self.assertFalse(pack_ci_cas.validate(0, cancel, self.cas)[0])
        self.assertEqual(pack_ci_cas.bad_failed_evictions({"a": [{"failed_evictions": 0}], "failed_evictions": 0}), 0)

    def test_failed_evictions_required(self):
        doc = json.loads(report())
        del doc["failed_evictions"]
        ok, reason, _ = pack_ci_cas.validate(0, json.dumps(doc), self.cas)
        self.assertFalse(ok)
        self.assertIn("no failed_evictions", reason)

    def test_empty_working_set(self):
        for over in ({"after_bytes": 0}, {"after_bytes": None}, {"after_bytes": True}, {"after_bytes": "40"},
                     {"working_set": {"kept_entries": 0}}, {"working_set": {}}, {"working_set": None},
                     {"working_set": [1]}, {"working_set": "kept"}, {"working_set": {"kept_entries": True}}):
            self.assertFalse(pack_ci_cas.validate(0, report(**over), self.cas)[0], over)

    def test_empty_or_missing_cas(self):
        empty = os.path.join(self.tmp.name, "empty")
        os.makedirs(empty)
        self.assertFalse(pack_ci_cas.validate(0, report(), empty)[0])
        only_lock = os.path.join(self.tmp.name, "only-lock")
        os.makedirs(only_lock)
        open(os.path.join(only_lock, "index.tsv.lock"), "w").close()
        self.assertFalse(pack_ci_cas.validate(0, report(), only_lock)[0])
        self.assertFalse(pack_ci_cas.validate(0, report(), os.path.join(self.tmp.name, "absent"))[0])
        index_only = os.path.join(self.tmp.name, "index-only")
        os.makedirs(os.path.join(index_only, "obj", "ab"))
        os.makedirs(os.path.join(index_only, "ssa"))
        with open(os.path.join(index_only, "index.tsv"), "w") as f:
            f.write("k\t1\t2\n")
        open(os.path.join(index_only, "obj", "ab", "empty.o"), "w").close()
        with open(os.path.join(index_only, "bin"), "w") as f:
            f.write("not an object bucket")
        ok, reason, _ = pack_ci_cas.validate(0, report(), index_only)
        self.assertFalse(ok)
        self.assertIn("no object", reason)
        with open(os.path.join(index_only, "ssa", "k.ssa"), "w") as f:
            f.write("function $f() {}")
        self.assertTrue(pack_ci_cas.validate(0, report(), index_only)[0])
        afile = os.path.join(self.tmp.name, "afile")
        open(afile, "w").close()
        self.assertFalse(pack_ci_cas.validate(0, report(), afile)[0])

    @unittest.skipIf(os.name == "nt", "symlinks need privileges on Windows")
    def test_symlinks_not_followed(self):
        link = os.path.join(self.tmp.name, "link")
        os.symlink(self.cas, link)
        self.assertFalse(pack_ci_cas.validate(0, report(), link)[0])
        other = os.path.join(self.tmp.name, "other")
        os.makedirs(other)
        os.symlink(os.path.join(self.cas, "obj"), os.path.join(other, "obj"))
        self.assertFalse(pack_ci_cas.validate(0, report(), other)[0])

    @unittest.skipIf(os.name == "nt" or (hasattr(os, "geteuid") and os.geteuid() == 0), "POSIX modes, not root")
    def test_read_only_cas(self):
        ro = os.path.join(self.cas, "obj", "ab", "unit.o")
        os.chmod(ro, stat.S_IRUSR)
        os.chmod(os.path.join(self.cas, "obj", "ab"), stat.S_IRUSR | stat.S_IXUSR)
        os.chmod(os.path.join(self.cas, "obj"), stat.S_IRUSR | stat.S_IXUSR)
        os.chmod(self.cas, stat.S_IRUSR | stat.S_IXUSR)
        self.assertTrue(pack_ci_cas.validate(0, report(), self.cas)[0])
        os.chmod(self.cas, 0)
        self.assertFalse(pack_ci_cas.validate(0, report(), self.cas)[0])


class PackMain(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.cas = os.path.join(self.tmp.name, "pion-cas")
        os.makedirs(os.path.join(self.cas, "obj"))
        open(os.path.join(self.cas, "index.tsv"), "w").close()
        with open(os.path.join(self.cas, "obj", "unit.o"), "wb") as f:
            f.write(b"\x7fobj")
        self.out = os.path.join(self.tmp.name, "github_output")
        self.env = dict(os.environ)
        os.environ.update(PIONC="/opt/pion/bin/pionc", PION_CACHE_DIR=self.cas, JOB_START_EPOCH="1700000000",
                          GITHUB_OUTPUT=self.out)
        for name in ("PION_GIT_CACHE_DIR", "PION_DEP_CACHE_DIR"):
            os.environ.pop(name, None)

    def tearDown(self):
        os.environ.clear()
        os.environ.update(self.env)
        self.tmp.cleanup()

    def output(self):
        with open(self.out) as f:
            return f.read()

    def call(self, run, argv=("pinshot/pion.lock",)):
        stdout = io.StringIO()
        old = sys.stdout
        sys.stdout = stdout
        try:
            code = pack_ci_cas.main(list(argv), run=run)
        finally:
            sys.stdout = old
        return code, stdout.getvalue()

    def test_argv_and_ok(self):
        seen = {}

        def run(argv, **kw):
            seen["argv"], seen["kw"] = argv, kw
            return Done(0, report() + "\n")

        code, log = self.call(run)
        self.assertEqual(code, 0)
        self.assertEqual(self.output(), "ok=true\n")
        self.assertEqual(seen["argv"], [
            "/opt/pion/bin/pionc", "cache", "pack-ci", "--cache-dir", self.cas, "--locks", "pinshot/pion.lock",
            "--used-since", "1700000000", "--drop-bin", "--drop-testbin", "--json",
        ])
        self.assertNotIn("--drop-ssa", seen["argv"])
        self.assertEqual(seen["kw"]["timeout"], pack_ci_cas.PACK_TIMEOUT_S)
        self.assertEqual(seen["kw"]["errors"], "replace")
        self.assertIn("pack-ci: 0.0 MiB -> 0.0 MiB", log)

    def test_git_cache_override(self):
        os.environ["PION_GIT_CACHE_DIR"] = "/elsewhere/git"
        seen = {}

        def run(argv, **kw):
            seen["argv"] = argv
            return Done(0, report())

        self.call(run)
        self.assertEqual(seen["argv"][seen["argv"].index("--git-dir") + 1], "/elsewhere/git")

    def test_failure_writes_false_and_exits_zero(self):
        code, log = self.call(lambda argv, **kw: Done(1, '{"ok":false,"error":"lockfile missing"}'))
        self.assertEqual(code, 0)
        self.assertEqual(self.output(), "ok=false\n")
        self.assertIn("::warning title=pionc CAS not saved::", log)

    def test_any_exception_writes_false(self):
        for run in (lambda argv, **kw: Done(0, 12345),
                    lambda argv, **kw: (_ for _ in ()).throw(RuntimeError("boom")),
                    lambda argv, **kw: Done(0, report(working_set=[{"kept_entries": 1}]))):
            if os.path.exists(self.out):
                os.remove(self.out)
            code, log = self.call(run)
            self.assertEqual(code, 0)
            self.assertEqual(self.output(), "ok=false\n")
            self.assertIn("::warning title=pionc CAS not saved::", log)

    def test_unwritable_output_exits_zero(self):
        os.environ["GITHUB_OUTPUT"] = os.path.join(self.tmp.name, "no", "such", "dir", "out")
        code, log = self.call(lambda argv, **kw: Done(0, report()))
        self.assertEqual(code, 0)
        self.assertIn("cannot write GITHUB_OUTPUT", log)

    def test_failed_evictions_writes_false(self):
        self.call(lambda argv, **kw: Done(0, report(failed_evictions=3)))
        self.assertEqual(self.output(), "ok=false\n")

    def test_timeout_and_missing_binary(self):
        def timeout(argv, **kw):
            raise subprocess.TimeoutExpired(argv, kw["timeout"])

        def missing(argv, **kw):
            raise FileNotFoundError(argv[0])

        for run in (timeout, missing):
            os.remove(self.out) if os.path.exists(self.out) else None
            code, log = self.call(run)
            self.assertEqual(code, 0)
            self.assertEqual(self.output(), "ok=false\n")
            self.assertIn("did not run", log)

    def test_missing_env(self):
        for name in ("PIONC", "PION_CACHE_DIR", "JOB_START_EPOCH"):
            saved = os.environ.pop(name)
            if os.path.exists(self.out):
                os.remove(self.out)
            code, _ = self.call(lambda argv, **kw: self.fail("must not run pack-ci"))
            self.assertEqual(code, 0)
            self.assertEqual(self.output(), "ok=false\n")
            os.environ[name] = saved
        os.environ["JOB_START_EPOCH"] = "soon"
        os.remove(self.out)
        self.call(lambda argv, **kw: self.fail("must not run pack-ci"))
        self.assertEqual(self.output(), "ok=false\n")


def cache(i, key, created, ref=prune_caches.REF, size=1048576):
    return {"id": i, "key": key, "ref": ref, "created_at": created, "size_in_bytes": size}


class PrunePlan(unittest.TestCase):
    def test_keeps_newest_two_per_family(self):
        caches = [cache(i, f"pion-cas-macos-arm64-sha-mt15.0-{i}", f"2026-12-{10 + i:02d}T00:00:00Z") for i in range(5)]
        caches += [cache(10 + i, f"pion-cas-windows-sha-{i}", f"2026-12-{10 + i:02d}T00:00:00Z") for i in range(3)]
        caches += [cache(20, "pion-macos-arm64-sha-mt15.0", "2026-12-01T00:00:00Z")]
        delete, kept = prune_caches.plan(caches)
        self.assertEqual(sorted(c["id"] for c in kept), [3, 4, 11, 12, 20])
        self.assertEqual(sorted(c["id"] for c in delete), [0, 1, 2, 10])

    def test_cas_and_toolchain_families_are_apart(self):
        caches = [cache(1, "pion-macos-arm64-a-mt15.0", "2026-12-01T00:00:00Z"),
                  cache(2, "pion-macos-arm64-b-mt15.0", "2026-12-02T00:00:00Z"),
                  cache(3, "pion-macos-arm64-c-mt15.0", "2026-12-03T00:00:00Z"),
                  cache(4, "pion-cas-macos-arm64-a", "2026-12-04T00:00:00Z"),
                  cache(5, "pion-cas-macos-arm64-b", "2026-12-05T00:00:00Z"),
                  cache(6, "pion-windows-x86_64-a", "2026-12-06T00:00:00Z")]
        delete, kept = prune_caches.plan(caches)
        self.assertEqual([c["id"] for c in delete], [1])
        self.assertEqual(prune_caches.family("pion-cas-macos-arm64-x"), "pion-cas-macos-arm64-")
        self.assertIsNone(prune_caches.family("pion-cas-linux-x"))

    def test_never_other_refs_or_keys(self):
        caches = [cache(i, f"pion-cas-windows-{i}", f"2026-12-0{i}T00:00:00Z", ref="refs/pull/104/merge")
                  for i in range(1, 6)]
        caches += [cache(10 + i, f"pion-cas-windows-{i}", f"2026-12-0{i}T00:00:00Z", ref="refs/tags/v1.0.4{i}")
                   for i in range(1, 6)]
        caches += [cache(20 + i, f"msys2-pkgs-{i}", f"2026-12-0{i}T00:00:00Z") for i in range(1, 6)]
        caches += [cache(30, "pion-cas-windows-x", "2026-12-01T00:00:00Z", ref="refs/heads/master-old")]
        self.assertEqual(prune_caches.plan(caches), ([], []))

    def test_two_or_fewer_kept_whole(self):
        caches = [cache(1, "pion-cas-windows-a", "2026-12-01T00:00:00Z"),
                  cache(2, "pion-cas-windows-b", "2026-12-02T00:00:00Z")]
        delete, kept = prune_caches.plan(caches)
        self.assertEqual(delete, [])
        self.assertEqual(len(kept), 2)
        self.assertEqual(prune_caches.plan([]), ([], []))


class FakeResponse:
    def __init__(self, status=200, body=b""):
        self.status, self.body = status, body

    def read(self):
        return self.body

    def __enter__(self):
        return self

    def __exit__(self, *a):
        return False


class FakeApi:
    """GET pages of caches; DELETE answers from `delete_status` by id (default 204)."""

    def __init__(self, caches, delete_status=None, pages=None, transport=None):
        self.caches, self.delete_status, self.calls = caches, delete_status or {}, []
        self.pages, self.transport = pages, transport or {}

    def __call__(self, req, timeout=None):
        self.calls.append((req.get_method(), req.full_url))
        assert req.get_header("Authorization") == "Bearer t0ken"
        if req.get_method() == "GET":
            q = dict(p.split("=", 1) for p in req.full_url.split("?", 1)[1].split("&"))
            assert q["ref"] == "refs%2Fheads%2Fmaster", q
            assert (q["sort"], q["direction"]) == ("created_at", "desc"), q
            page, per = int(q["page"]), int(q["per_page"])
            batch = self.pages[page - 1] if self.pages is not None else self.caches[(page - 1) * per:page * per]
            return FakeResponse(200, json.dumps({"total_count": len(self.caches), "actions_caches": batch}).encode())
        cid = int(req.full_url.rsplit("/", 1)[1])
        if cid in self.transport:
            raise self.transport[cid]
        status = self.delete_status.get(cid, 204)
        if status >= 400:
            raise urllib.error.HTTPError(req.full_url, status, "err", {}, io.BytesIO(b"{}"))
        return FakeResponse(status)


class PruneRun(unittest.TestCase):
    def gh(self, api):
        return prune_caches.GitHub("AFK-surf/pinshot", "t0ken", "https://api.example.test/", opener=api)

    def test_deletes_old_and_ignores_404(self):
        caches = [cache(i, f"pion-cas-windows-{i}", f"2026-12-{i:02d}T00:00:00Z") for i in range(1, 6)]
        api = FakeApi(caches, delete_status={1: 404})
        lines = []
        self.assertEqual(prune_caches.run(self.gh(api), out=lines.append), 0)
        deleted = sorted(int(u.rsplit("/", 1)[1]) for m, u in api.calls if m == "DELETE")
        self.assertEqual(deleted, [1, 2, 3])
        self.assertTrue(all(u.startswith("https://api.example.test/repos/AFK-surf/pinshot/actions/caches")
                            for _, u in api.calls))
        self.assertIn("deleted 2 (2.0 MiB), already gone 1, failed 0", lines[-1])

    def test_other_errors_fail_after_trying_all(self):
        caches = [cache(i, f"pion-cas-windows-{i}", f"2026-12-{i:02d}T00:00:00Z") for i in range(1, 6)]
        api = FakeApi(caches, delete_status={1: 403})
        lines = []
        self.assertEqual(prune_caches.run(self.gh(api), out=lines.append), 1)
        self.assertEqual(sum(1 for m, _ in api.calls if m == "DELETE"), 3)
        self.assertTrue(any("HTTP 403" in ln for ln in lines))

    def test_non_2xx_success_status_fails(self):
        api = FakeApi([cache(i, f"pion-cas-windows-{i}", f"2026-12-{i:02d}T00:00:00Z") for i in range(1, 4)],
                      delete_status={1: 302})
        self.assertEqual(prune_caches.run(self.gh(api), out=lambda s: None), 1)

    def test_paginates(self):
        caches = [cache(i, f"pion-cas-macos-arm64-{i}", f"2026-12-01T00:{i // 60:02d}:{i % 60:02d}Z")
                  for i in range(250)]
        api = FakeApi(caches)
        self.assertEqual(prune_caches.run(self.gh(api), out=lambda s: None), 0)
        self.assertEqual(sum(1 for m, _ in api.calls if m == "GET"), 3)
        deleted = {int(u.rsplit("/", 1)[1]) for m, u in api.calls if m == "DELETE"}
        self.assertEqual(deleted, set(range(248)))

    def test_duplicate_ids_across_pages(self):
        # (page 2 repeats the newest entry, as a shifted listing would: it must not push the second newest out)
        caches = [cache(i, f"pion-cas-windows-{i}", f"2026-12-01T{i // 60:02d}:{i % 60:02d}:00Z") for i in range(100)]
        caches.sort(key=lambda c: c["created_at"], reverse=True)
        pages = [caches, [caches[0], cache(500, "pion-cas-windows-old", "2026-11-01T00:00:00Z")]]
        api = FakeApi([], pages=pages)
        self.assertEqual(prune_caches.run(self.gh(api), out=lambda s: None), 0)
        deleted = {int(u.rsplit("/", 1)[1]) for m, u in api.calls if m == "DELETE"}
        self.assertEqual(deleted, set(range(98)) | {500})
        self.assertEqual(sum(1 for m, u in api.calls if m == "DELETE"), 99)

    def test_transport_error_keeps_going(self):
        caches = [cache(i, f"pion-cas-windows-{i}", f"2026-12-{i:02d}T00:00:00Z") for i in range(1, 7)]
        api = FakeApi(caches, transport={1: urllib.error.URLError("reset"), 2: TimeoutError("slow"),
                                         3: ConnectionResetError("rst")})
        lines = []
        self.assertEqual(prune_caches.run(self.gh(api), out=lines.append), 1)
        self.assertEqual(sorted(int(u.rsplit("/", 1)[1]) for m, u in api.calls if m == "DELETE"), [1, 2, 3, 4])
        self.assertIn("deleted 1 (1.0 MiB), already gone 0, failed 3", lines[-1])

    def test_http_protocol_error_keeps_going(self):
        # (a peer that drops the connection or truncates the answer raises http.client.HTTPException, which is not an
        # OSError: one such delete must not stop the others)
        caches = [cache(i, f"pion-cas-windows-{i}", f"2026-12-{i:02d}T00:00:00Z") for i in range(1, 6)]
        api = FakeApi(caches, transport={1: http.client.RemoteDisconnected("remote closed"),
                                         2: http.client.IncompleteRead(b"partial")})
        lines = []
        self.assertEqual(prune_caches.run(self.gh(api), out=lines.append), 1)
        self.assertEqual(sorted(int(u.rsplit("/", 1)[1]) for m, u in api.calls if m == "DELETE"), [1, 2, 3])
        self.assertEqual(sum(1 for ln in lines if ln.startswith("::error")), 2)
        self.assertIn("deleted 1 (1.0 MiB), already gone 0, failed 2", lines[-1])

    def test_dry_run_deletes_nothing(self):
        api = FakeApi([cache(i, f"pion-cas-windows-{i}", f"2026-12-{i:02d}T00:00:00Z") for i in range(1, 6)])
        lines = []
        self.assertEqual(prune_caches.run(self.gh(api), dry_run=True, out=lines.append), 0)
        self.assertFalse([1 for m, _ in api.calls if m == "DELETE"])
        self.assertEqual(sum(1 for ln in lines if ln.startswith("would delete")), 3)

    def test_main_needs_token(self):
        env = dict(os.environ)
        try:
            os.environ.pop("GITHUB_TOKEN", None)
            os.environ["GITHUB_REPOSITORY"] = "AFK-surf/pinshot"
            old, sys.stdout = sys.stdout, io.StringIO()
            try:
                self.assertEqual(prune_caches.main([]), 2)
            finally:
                sys.stdout = old
        finally:
            os.environ.clear()
            os.environ.update(env)

    def test_main_listing_errors_exit_one(self):
        env = dict(os.environ)
        try:
            os.environ["GITHUB_TOKEN"] = "t0ken"
            os.environ["GITHUB_REPOSITORY"] = "AFK-surf/pinshot"
            for err in (http.client.RemoteDisconnected("remote closed"), http.client.IncompleteRead(b"partial"),
                        ConnectionResetError("rst"), TimeoutError("slow"), urllib.error.URLError("down")):
                with self.subTest(err=type(err).__name__), \
                        mock.patch.object(prune_caches.GitHub, "list_caches", side_effect=err):
                    old, sys.stdout = sys.stdout, io.StringIO()
                    try:
                        self.assertEqual(prune_caches.main([]), 1)
                        printed = sys.stdout.getvalue()
                    finally:
                        sys.stdout = old
                    self.assertTrue(printed.startswith("::error title=prune-caches::"), printed)
        finally:
            os.environ.clear()
            os.environ.update(env)


if __name__ == "__main__":
    unittest.main()
