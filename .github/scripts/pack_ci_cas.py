#!/usr/bin/env python3
"""Shrinks pionc's CAS to this job's working set before master saves it, fail-closed.

Runs `pionc cache pack-ci` (AFK-surf/pion SPEC.md: the first-class way to prune a CAS; no script of ours deletes
CAS or git-cache directories itself) on $PION_CACHE_DIR and its git cache (pionc's own resolution:
$PION_GIT_CACHE_DIR, else $PION_DEP_CACHE_DIR/git, else <cache dir>/git, where `pionc fetch` put Invar's checkouts),
keeping:
  - the rows this job's pionc runs used (`--used-since` the job's start: restoring the cache does not touch them, every
    pionc run that used a row does), so a snapshot no longer carries every older commit's objects forward;
  - ssa/ and the package objects (warm compiles), dropping bin/ (`--drop-bin`) and testbin/ with its testmeta/
    (`--drop-testbin`): linked programs, which a commit whose sources differ links again anyway;
  - the git checkouts the lockfile (and the lockfiles inside those checkouts) pin.

Prints `ok=true` to $GITHUB_OUTPUT only when pack-ci exited 0 and reported `"ok": true`, every `failed_evictions` in
its report (the top-level one required) is 0, it kept a non-empty working set (`after_bytes` and
`working_set.kept_entries` positive), and the CAS still holds a non-empty object under obj/ or ssa/. Anything else,
an exception included, prints a `::warning::` and `ok=false`, so the save step is skipped (the previous master cache
stays) and the job is not failed by it.
"""

import json
import os
import subprocess
import sys

PACK_TIMEOUT_S = 50
OBJECT_BUCKETS = ("obj", "ssa")


def is_pos_int(v):
    return isinstance(v, int) and not isinstance(v, bool) and v > 0


def bad_failed_evictions(doc):
    """Number of `failed_evictions` fields, at any depth, that are not exactly the integer 0."""
    bad = 0
    if isinstance(doc, dict):
        for k, v in doc.items():
            if k == "failed_evictions":
                if not (isinstance(v, int) and not isinstance(v, bool) and v == 0):
                    bad += 1
            else:
                bad += bad_failed_evictions(v)
    elif isinstance(doc, list):
        for v in doc:
            bad += bad_failed_evictions(v)
    return bad


def has_cached_object(cas_dir):
    """True when obj/ or ssa/ (followed by no symlink) holds at least one non-empty regular file."""
    for bucket in OBJECT_BUCKETS:
        root = os.path.join(cas_dir, bucket)
        stack = [] if os.path.islink(root) else [root]
        while stack:
            d = stack.pop()
            try:
                with os.scandir(d) as it:
                    for e in it:
                        if e.is_dir(follow_symlinks=False):
                            stack.append(e.path)
                        elif e.is_file(follow_symlinks=False) and e.stat(follow_symlinks=False).st_size > 0:
                            return True
            except OSError:
                continue
    return False


def validate(returncode, stdout, cas_dir):
    """(ok, reason, report): whether the packed CAS may be saved."""
    if returncode != 0:
        return False, f"pionc cache pack-ci exited {returncode}", None
    lines = [ln for ln in (stdout or "").splitlines() if ln.strip()]
    if not lines:
        return False, "pionc cache pack-ci printed no JSON report", None
    try:
        doc = json.loads(lines[-1])
    except ValueError as e:
        return False, f"pionc cache pack-ci printed no valid JSON report ({e})", None
    if not isinstance(doc, dict) or doc.get("ok") is not True:
        return False, "pionc cache pack-ci did not report ok", doc
    if "failed_evictions" not in doc:
        return False, "pionc cache pack-ci reported no failed_evictions", doc
    bad = bad_failed_evictions(doc)
    if bad:
        return False, f"pionc cache pack-ci reported failed evictions ({bad} non-zero field(s))", doc
    if not is_pos_int(doc.get("after_bytes")):
        return False, f"pionc cache pack-ci left after_bytes={doc.get('after_bytes')!r}", doc
    ws = doc.get("working_set")
    if not isinstance(ws, dict) or not is_pos_int(ws.get("kept_entries")):
        return False, f"pionc cache pack-ci kept no working set ({ws!r})", doc
    if not os.path.isdir(cas_dir) or os.path.islink(cas_dir):
        return False, f"the packed CAS {cas_dir} is missing or not a directory", doc
    if not has_cached_object(cas_dir):
        return False, f"the packed CAS {cas_dir} holds no object under {' or '.join(OBJECT_BUCKETS)}/", doc
    return True, "", doc


def pack_argv(pionc, cas_dir, git_dir, locks, used_since):
    argv = [pionc, "cache", "pack-ci", "--cache-dir", cas_dir]
    if git_dir:
        argv += ["--git-dir", git_dir]
    return argv + [
        "--locks", ",".join(locks),
        "--used-since", str(used_since),
        "--drop-bin", "--drop-testbin",
        "--json",
    ]


def mib(n):
    return f"{n / 1048576:.1f} MiB" if isinstance(n, int) else "?"


def write_output(ok):
    line = f"ok={'true' if ok else 'false'}\n"
    path = os.environ.get("GITHUB_OUTPUT")
    if path:
        with open(path, "a", encoding="utf-8") as f:
            f.write(line)
    else:
        sys.stdout.write(line)


def pack(locks, run):
    """(ok, reason): runs pack-ci and checks its report."""
    pionc = os.environ.get("PIONC", "")
    cas_dir = os.environ.get("PION_CACHE_DIR", "")
    start = os.environ.get("JOB_START_EPOCH", "")
    if not pionc or not cas_dir or not start.isdigit():
        return False, "PIONC, PION_CACHE_DIR and JOB_START_EPOCH must be set"
    # (only an explicit PION_GIT_CACHE_DIR is passed on; otherwise pionc resolves the git cache itself)
    argv = pack_argv(pionc, cas_dir, os.environ.get("PION_GIT_CACHE_DIR", ""), locks, int(start))
    print("+ " + " ".join(argv), flush=True)
    try:
        r = run(argv, capture_output=True, text=True, errors="replace", timeout=PACK_TIMEOUT_S)
    except (OSError, subprocess.SubprocessError) as e:
        return False, f"pionc cache pack-ci did not run: {e}"
    if r.stderr:
        sys.stdout.write(r.stderr)
    if r.stdout:
        sys.stdout.write(r.stdout if r.stdout.endswith("\n") else r.stdout + "\n")
    ok, reason, doc = validate(r.returncode, r.stdout, cas_dir)
    if ok:
        ws = doc["working_set"]
        print(
            f"pack-ci: {mib(doc.get('before_bytes'))} -> {mib(doc.get('after_bytes'))}; "
            f"working set kept {ws.get('kept_entries')} rows, dropped {ws.get('removed_entries', '?')}; "
            f"git revs kept {doc.get('kept_git_revs', '?')}, pruned {doc.get('pruned_git_revs', '?')}"
        )
    return ok, reason


def main(argv=None, run=subprocess.run):
    args = list(sys.argv[1:] if argv is None else argv)
    try:
        ok, reason = pack(args or ["pion.lock"], run)
    except Exception as e:  # (fail-closed: whatever went wrong, nothing is saved and the job goes on)
        ok, reason = False, f"checking pionc cache pack-ci failed: {type(e).__name__}: {e}"
    if not ok:
        print(f"::warning title=pionc CAS not saved::{reason}; keeping the previous master cache")
    try:
        write_output(ok)
    except OSError as e:  # (no output at all: the save step's `ok == 'true'` is false just the same)
        print(f"::warning title=pionc CAS not saved::cannot write GITHUB_OUTPUT: {e}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
