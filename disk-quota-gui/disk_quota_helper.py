#!/usr/bin/env python3
"""Root side of the Disk Quotas window.

The GUI runs as the desktop user and cannot read /aquota.user or call
setquota, so it starts this helper once through pkexec and then speaks JSON
lines with it:

    request  {"action": "users", "mountpoint": "/"}
    reply    {"ok": true, "data": [...]}

One password per session instead of one per click, and everything that needs
root is in this file rather than in the window.
"""

from __future__ import annotations

import json
import os
import pwd
import re
import shutil
import subprocess
import sys
import time

QUOTA_FSTYPES = {"ext2", "ext3", "ext4", "xfs"}
QUOTA_OPTIONS = {"usrquota", "userquota", "grpquota", "quota"}
QUOTA_TOOLS = ("quota", "quotaon", "quotaoff", "quotacheck", "repquota", "setquota")
FSTAB = "/etc/fstab"
NO_LOGIN_SHELLS = {"/usr/bin/nologin", "/sbin/nologin", "/usr/sbin/nologin", "/bin/false"}


class Failure(Exception):
    pass


def run(argv, check=False, timeout=900):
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


def tools_installed():
    return all(shutil.which(tool) for tool in QUOTA_TOOLS)


def install_tools():
    if tools_installed():
        return True
    run(["pacman", "-S", "--needed", "--noconfirm", "quota-tools"], check=True, timeout=1800)
    if not tools_installed():
        raise Failure("pacman finished but the quota tools are still missing")
    return True


def filesystems():
    rc, out, err = run(["findmnt", "--json", "--list", "--output", "TARGET,SOURCE,FSTYPE,OPTIONS"])
    if rc != 0:
        raise Failure(f"findmnt failed: {(err or out).strip()}")
    try:
        listing = json.loads(out or "{}")
    except json.JSONDecodeError as exc:
        raise Failure(f"cannot read findmnt output: {exc}")
    found = []
    for entry in listing.get("filesystems", []):
        fstype = (entry.get("fstype") or "").lower()
        target = entry.get("target") or ""
        if fstype not in QUOTA_FSTYPES or not target:
            continue
        found.append(
            {
                "mountpoint": target,
                "device": entry.get("source") or "",
                "fstype": fstype,
            }
        )
    found.sort(key=lambda fs: (fs["mountpoint"] != "/", fs["mountpoint"]))
    return found


def fstab_line(mountpoint):
    try:
        with open(FSTAB, encoding="utf-8", errors="replace") as handle:
            lines = handle.readlines()
    except OSError as exc:
        raise Failure(f"cannot read {FSTAB}: {exc}")
    for index, line in enumerate(lines):
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        fields = stripped.split()
        if len(fields) < 4:
            continue
        if fields[1].replace("\\040", " ") == mountpoint:
            return index, lines, fields[0], fields[3].split(",")
    return None, lines, None, []


def fstab_has_quota(mountpoint):
    _, _, _, options = fstab_line(mountpoint)
    return bool(QUOTA_OPTIONS & {option.lower() for option in options})


def is_scanning():
    try:
        pids = [entry for entry in os.listdir("/proc") if entry.isdigit()]
    except OSError:
        return False
    for pid in pids:
        try:
            with open(f"/proc/{pid}/comm", encoding="utf-8", errors="replace") as handle:
                if handle.read().strip() == "quotacheck":
                    return True
        except OSError:
            continue
    return False


def quota_on(mountpoint):
    if not shutil.which("quotaon"):
        return False
    _, out, _ = run(["quotaon", "-p", "-u", mountpoint])
    # quotaon -p exits 1 while any quota type is off on that filesystem, so its
    # exit code says nothing about the user quota it just printed.
    return re.search(r"\bis on\b", out) is not None


def fs_status(mountpoint):
    fs = None
    for candidate in filesystems():
        if candidate["mountpoint"] == mountpoint:
            fs = candidate
            break
    if fs is None:
        raise Failure(f"{mountpoint} is not a filesystem that can hold quotas")
    state = "off"
    on = False
    if tools_installed():
        on = quota_on(mountpoint)
        state = "on" if on else ("scanning" if is_scanning() and fstab_has_quota(mountpoint) else "off")
    fs["quota_state"] = state
    fs["quota_on"] = on
    fs["fstab_option"] = fstab_has_quota(mountpoint)
    fs["quota_files"] = any(
        os.path.exists(os.path.join(mountpoint, name))
        for name in ("aquota.user", "quota.user")
    )
    try:
        stats = os.statvfs(mountpoint)
        fs["total_kb"] = stats.f_blocks * stats.f_frsize // 1024
        fs["free_kb"] = stats.f_bavail * stats.f_frsize // 1024
    except OSError:
        fs["total_kb"] = 0
        fs["free_kb"] = 0
    return fs


def human_users():
    users = {}
    for record in pwd.getpwall():
        if record.pw_uid < 1000 or record.pw_uid >= 60000:
            continue
        if record.pw_shell in NO_LOGIN_SHELLS:
            continue
        users[record.pw_uid] = record.pw_name
    return users


def parse_repquota(text, names):
    """repquota -n output -> {uid: limits}. Grace columns are text, so only digits count."""
    rows = {}
    for line in text.splitlines():
        fields = line.split()
        if len(fields) < 5:
            continue
        # -n asks for numeric ids and repquota marks them: the first column is
        # "#1000", not "1000", and dropping the hash silently loses every row.
        uid_field = fields[0].lstrip("#")
        if not uid_field.isdigit():
            continue
        uid = int(uid_field)
        numbers = [int(token) for token in fields[1:] if re.fullmatch(r"-?\d+", token)]
        if len(numbers) < 6:
            continue
        rows[uid] = {
            "uid": uid,
            "name": names.get(uid) or pwd_name(uid),
            "used_kb": numbers[0],
            "soft_kb": numbers[1],
            "hard_kb": numbers[2],
            "used_inodes": numbers[3],
        }
    return rows


def users(mountpoint):
    if not tools_installed():
        raise Failure("the quota tools are not installed yet")
    if not quota_on(mountpoint):
        return []

    rc, out, err = run(["repquota", "-n", "-u", mountpoint])
    if rc != 0:
        detail = (err or out).strip()
        raise Failure(detail.splitlines()[0] if detail else "repquota failed")

    names = human_users()
    rows = parse_repquota(out, names)
    for uid, name in names.items():
        rows.setdefault(uid, {"uid": uid, "name": name, "used_kb": 0, "soft_kb": 0, "hard_kb": 0, "used_inodes": 0})
    return sorted(rows.values(), key=lambda row: (-row["used_kb"], row["name"]))


def pwd_name(uid):
    try:
        return pwd.getpwuid(uid).pw_name
    except KeyError:
        return str(uid)


def set_limits(mountpoint, uid, soft_kb, hard_kb):
    if not tools_installed():
        raise Failure("the quota tools are not installed yet")
    if not quota_on(mountpoint):
        raise Failure(f"quota tracking is off on {mountpoint}")
    soft_kb = max(0, int(soft_kb))
    hard_kb = max(0, int(hard_kb))
    if hard_kb and soft_kb > hard_kb:
        soft_kb = hard_kb
    run(
        ["setquota", "-u", str(int(uid)), str(soft_kb), str(hard_kb), "0", "0", mountpoint],
        check=True,
    )
    return users(mountpoint)


def add_fstab_quota(mountpoint):
    index, lines, device, options = fstab_line(mountpoint)
    if index is None:
        raise Failure(f"{mountpoint} is not listed in {FSTAB}, so the option cannot survive a reboot")
    if QUOTA_OPTIONS & {option.lower() for option in options}:
        return False
    extra = [option for option in options if option]
    extra.append("usrquota")
    fields = lines[index].split()
    indent = lines[index][: len(lines[index]) - len(lines[index].lstrip())]
    trailing = lines[index][len(lines[index].rstrip("\n")) :]
    fields[3] = ",".join(extra)
    lines[index] = indent + " ".join(fields) + trailing
    backup = f"{FSTAB}.diskquota-{int(time.time())}.bak"
    shutil.copy2(FSTAB, backup)
    tmp = f"{FSTAB}.diskquota.new"
    with open(tmp, "w", encoding="utf-8") as handle:
        handle.writelines(lines)
    shutil.copymode(FSTAB, tmp)
    os.replace(tmp, FSTAB)
    if not fstab_has_quota(mountpoint):
        shutil.copy2(backup, FSTAB)
        raise Failure(f"could not add usrquota to {FSTAB} (wrote {backup} back)")
    return True


def enable(mountpoint):
    install_tools()
    run(["modprobe", "quota_v2"])
    changed = add_fstab_quota(mountpoint)
    rc, out, err = run(["mount", "-o", "remount", mountpoint])
    if rc != 0:
        if changed:
            _drop_fstab_quota(mountpoint)
        raise Failure(f"remounting {mountpoint} failed: {(err or out).strip()}")
    rc, out, err = run(["quotacheck", "-c", "-u", "-m", mountpoint], timeout=3600)
    if rc != 0:
        raise Failure(f"quotacheck on {mountpoint} failed: {(err or out).strip()}")
    rc, out, err = run(["quotaon", "-u", mountpoint])
    if rc != 0:
        raise Failure(f"turning quotas on for {mountpoint} failed: {(err or out).strip()}")
    return fs_status(mountpoint)


def _drop_fstab_quota(mountpoint):
    index, lines, _, options = fstab_line(mountpoint)
    if index is None:
        return
    kept = [option for option in options if option.lower() not in QUOTA_OPTIONS]
    fields = lines[index].split()
    indent = lines[index][: len(lines[index]) - len(lines[index].lstrip())]
    trailing = lines[index][len(lines[index].rstrip("\n")) :]
    fields[3] = ",".join(kept) or "defaults"
    lines[index] = indent + " ".join(fields) + trailing
    with open(FSTAB, "w", encoding="utf-8") as handle:
        handle.writelines(lines)


def disable(mountpoint):
    if not shutil.which("quotaoff"):
        raise Failure("the quota tools are not installed yet")
    rc, out, err = run(["quotaoff", "-u", mountpoint])
    if rc != 0:
        raise Failure(f"turning quotas off failed: {(err or out).strip()}")
    return fs_status(mountpoint)


PACMAN_CACHE = "/var/cache/pacman/pkg"
JOURNAL_DIR = "/var/log/journal"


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
            run(["paccache", "-rk1"], check=True, timeout=600)
        else:
            run(["pacman", "-Sc", "--noconfirm"], check=True, timeout=600)
        after = tree_kb(PACMAN_CACHE)
    elif target == "journal":
        before = tree_kb(JOURNAL_DIR)
        run(["journalctl", "--vacuum-size=200M"], check=True, timeout=600)
        after = tree_kb(JOURNAL_DIR)
    else:
        raise Failure(f"unknown cleanup target {target!r}")
    return {"freed_kb": max(0, before - after), "before_kb": before, "after_kb": after}


def status():
    return {
        "tools_installed": tools_installed(),
        "filesystems": filesystems(),
        "scanning": is_scanning(),
    }


def handle(request):
    action = request.get("action")
    mountpoint = request.get("mountpoint") or "/"
    if action == "status":
        return status()
    if action == "fs":
        return fs_status(mountpoint)
    if action == "users":
        return users(mountpoint)
    if action == "set":
        return set_limits(mountpoint, request["uid"], request["soft_kb"], request["hard_kb"])
    if action == "enable":
        return enable(mountpoint)
    if action == "disable":
        return disable(mountpoint)
    if action == "reclaimable":
        return reclaimable()
    if action == "cleanup":
        return cleanup(request.get("target"))
    if action == "install":
        install_tools()
        return status()
    raise Failure(f"unknown action {action!r}")


def serve():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            request = json.loads(line)
            reply = {"ok": True, "data": handle(request)}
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
        print(json.dumps(status(), indent=2))
        return 0
    print(__doc__.strip(), file=sys.stderr)
    print("usage: disk_quota_helper serve|status", file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
