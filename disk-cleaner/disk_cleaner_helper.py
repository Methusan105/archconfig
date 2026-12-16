#!/usr/bin/env python3
"""Root side of Disk Cleaner.

Only two cleanups need root — the package cache and the system journal — so
this helper does nothing else. The window starts it once through pkexec and
speaks JSON lines with it:

    request  {"action": "cleanup", "target": "pacman"}
    reply    {"ok": true, "data": {"freed_kb": 4096, ...}}
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys

PACMAN_CACHE = "/var/cache/pacman/pkg"
JOURNAL_DIR = "/var/log/journal"


class Failure(Exception):
    pass


def run(argv, check=False, timeout=600):
    try:
        proc = subprocess.run(argv, capture_output=True, text=True, timeout=timeout)
    except FileNotFoundError:
        return 127, "", f"{argv[0]}: command not found"
    except subprocess.TimeoutExpired:
        return 124, "", f"{argv[0]}: gave up after {timeout}s"
    if check and proc.returncode != 0:
        detail = (proc.stderr or proc.stdout or "").strip()
        raise Failure(detail.splitlines()[-1] if detail else f"{argv[0]} exited {proc.returncode}")
    return proc.returncode, proc.stdout, proc.stderr


def tree_kb(path):
    total = 0
    for root, _dirs, files in os.walk(path, onerror=lambda _exc: None):
        for name in files:
            try:
                total += os.lstat(os.path.join(root, name)).st_size
            except OSError:
                continue
    return total // 1024


def reclaimable():
    return {"pacman_kb": tree_kb(PACMAN_CACHE), "journal_kb": tree_kb(JOURNAL_DIR)}


def cleanup(target):
    """Only the two caches whose contents are reproducible: packages and logs."""
    if target == "pacman":
        before = tree_kb(PACMAN_CACHE)
        if shutil.which("paccache"):
            run(["paccache", "-rk1"], check=True)
        else:
            run(["pacman", "-Sc", "--noconfirm"], check=True)
        after = tree_kb(PACMAN_CACHE)
    elif target == "journal":
        before = tree_kb(JOURNAL_DIR)
        run(["journalctl", "--vacuum-size=200M"], check=True)
        after = tree_kb(JOURNAL_DIR)
    else:
        raise Failure(f"unknown cleanup target {target!r}")
    return {"freed_kb": max(0, before - after), "before_kb": before, "after_kb": after}


def handle(request):
    action = request.get("action")
    if action == "reclaimable":
        return reclaimable()
    if action == "cleanup":
        return cleanup(request.get("target"))
    raise Failure(f"unknown action {action!r}")


def serve():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            reply = {"ok": True, "data": handle(json.loads(line))}
        except Failure as exc:
            reply = {"ok": False, "error": str(exc)}
        except Exception as exc:  # a broken request must not kill the session
            reply = {"ok": False, "error": f"{type(exc).__name__}: {exc}"}
        sys.stdout.write(json.dumps(reply) + "\n")
        sys.stdout.flush()


def main(argv):
    if len(argv) > 1 and argv[1] == "serve":
        if os.geteuid() != 0:
            print("this helper must run as root (start it through pkexec)", file=sys.stderr)
            return 1
        serve()
        return 0
    if len(argv) > 1 and argv[1] == "status":
        print(json.dumps(reclaimable(), indent=2))
        return 0
    print(__doc__.strip(), file=sys.stderr)
    print("usage: disk_cleaner_helper serve|status", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
