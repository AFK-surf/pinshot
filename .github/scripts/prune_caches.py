#!/usr/bin/env python3
"""Keeps the newest few of master's caches per key family; deletes the older ones.

Each master build of windows.yml / macos.yml saves a new pionc CAS snapshot under a key of its own (the sources'
hash), and GitHub only evicts by the repository's 10 GB quota, least recently used first: the older snapshots pile up
until the quota pushes out the caches a pull request needs. Only `ref=refs/heads/master` entries are listed, so
tag and pull-request caches are never touched; of each family below the newest KEEP by `created_at` stay (the one a
pull request restores by prefix, and the one before it), and the rest are deleted. A 404 on delete is a concurrent
run (or GitHub's own eviction) having removed it first: not a failure.

Environment: GITHUB_TOKEN (actions: write), GITHUB_REPOSITORY, GITHUB_API_URL (optional). `--dry-run` lists what
would go.
"""

import http.client
import json
import os
import sys
import urllib.error
import urllib.parse
import urllib.request

REF = "refs/heads/master"
KEEP = 2
# (key families, each the key up to the part that changes per build; the CAS keys first, so a toolchain key is never
# taken for a CAS one)
PREFIXES = (
    "pion-cas-macos-arm64-",
    "pion-cas-windows-",
    "pion-macos-arm64-",
    "pion-windows-x86_64-",
)


class ApiError(Exception):
    pass


def family(key):
    for p in PREFIXES:
        if key.startswith(p):
            return p
    return None


def plan(caches, keep=KEEP, ref=REF):
    """(delete, kept): caches (dicts with id, key, ref, created_at) to delete and to keep, per family."""
    groups = {}
    for c in caches:
        if c.get("ref") != ref:
            continue
        fam = family(str(c.get("key") or ""))
        if fam is None:
            continue
        groups.setdefault(fam, []).append(c)
    delete, kept = [], []
    for fam in PREFIXES:
        items = sorted(groups.get(fam, []), key=lambda c: (str(c.get("created_at") or ""), c.get("id") or 0),
                       reverse=True)
        kept.extend(items[:keep])
        delete.extend(items[keep:])
    return delete, kept


class GitHub:
    def __init__(self, repo, token, api="https://api.github.com", opener=urllib.request.urlopen):
        self.base = f"{api.rstrip('/')}/repos/{repo}/actions/caches"
        self.token = token
        self.opener = opener

    def _request(self, method, url):
        req = urllib.request.Request(url, method=method, headers={
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {self.token}",
            "X-GitHub-Api-Version": "2022-11-28",
            "User-Agent": "prune-caches",
        })
        return self.opener(req, timeout=30)

    def list_caches(self, ref=REF):
        # (ordered by created_at, which a restore does not change, so the pages do not shift under concurrent jobs the
        # way the default last_accessed_at order does; an id seen on two pages is counted once)
        caches, seen, page = [], set(), 1
        while True:
            q = urllib.parse.urlencode({"ref": ref, "sort": "created_at", "direction": "desc", "per_page": 100,
                                        "page": page})
            with self._request("GET", f"{self.base}?{q}") as r:
                doc = json.loads(r.read().decode("utf-8"))
            batch = doc.get("actions_caches")
            if not isinstance(batch, list):
                raise ApiError("listing caches returned no actions_caches")
            for c in batch:
                if c.get("id") not in seen:
                    seen.add(c.get("id"))
                    caches.append(c)
            if len(batch) < 100:
                return caches
            page += 1

    def delete(self, cache_id):
        """True when deleted, False when it was already gone (404)."""
        try:
            with self._request("DELETE", f"{self.base}/{int(cache_id)}") as r:
                status = r.status
        except urllib.error.HTTPError as e:
            e.close()
            if e.code == 404:
                return False
            raise ApiError(f"DELETE cache {cache_id}: HTTP {e.code}") from e
        if not 200 <= status < 300:
            raise ApiError(f"DELETE cache {cache_id}: HTTP {status}")
        return True


def mib(n):
    return f"{n / 1048576:.1f} MiB"


def run(gh, dry_run=False, out=print):
    caches = gh.list_caches()
    delete, kept = plan(caches)
    total = sum(int(c.get("size_in_bytes") or 0) for c in caches)
    for c in kept:
        out(f"keep   {c['key']} ({mib(int(c.get('size_in_bytes') or 0))}, {c.get('created_at')})")
    freed, gone, failed = 0, 0, []
    for c in delete:
        size = int(c.get("size_in_bytes") or 0)
        if dry_run:
            out(f"would delete {c['key']} ({mib(size)}, {c.get('created_at')})")
            freed += size
            continue
        try:
            if gh.delete(c["id"]):
                out(f"delete {c['key']} ({mib(size)}, {c.get('created_at')})")
                freed += size
            else:
                out(f"gone   {c['key']} (already deleted)")
                gone += 1
        except (ApiError, OSError, http.client.HTTPException) as e:
            # (one failed delete does not stop the others; the run still fails at the end. OSError covers URLError and
            # TimeoutError; HTTPException is a dropped or truncated answer: RemoteDisconnected, IncompleteRead)
            out(f"::error title=prune-caches::delete {c['key']}: {e}")
            failed.append(c)
    out(f"{REF}: {len(caches)} caches, {mib(total)}; deleted {len(delete) - gone - len(failed)} ({mib(freed)}), "
        f"already gone {gone}, failed {len(failed)}, kept {len(kept)} of {len(PREFIXES)} families x {KEEP}")
    return 1 if failed else 0


def main(argv=None):
    args = sys.argv[1:] if argv is None else argv
    dry_run = "--dry-run" in args
    repo = os.environ.get("GITHUB_REPOSITORY", "")
    token = os.environ.get("GITHUB_TOKEN", "")
    if not repo or not token:
        print("::error title=prune-caches::GITHUB_REPOSITORY and GITHUB_TOKEN must be set")
        return 2
    gh = GitHub(repo, token, os.environ.get("GITHUB_API_URL") or "https://api.github.com")
    try:
        return run(gh, dry_run=dry_run)
    except (ApiError, OSError, http.client.HTTPException, ValueError) as e:
        print(f"::error title=prune-caches::{e}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
