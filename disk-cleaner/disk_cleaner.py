#!/usr/bin/env python3
"""Disk Cleaner — where the space on a drive went, and what is safe to delete.

The three cleanups that need root (package cache, journal, and nothing else)
run through disk_cleaner_helper, which this window starts once through pkexec
and then feeds JSON lines. Everything else here is your own files, deleted by
this process with your confirmation.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import threading
import time

import gi

gi.require_version("Gtk", "4.0")
gi.require_version("Adw", "1")

from gi.repository import Adw, Gio, GLib, Gtk

APP_ID = "io.github.methusan105.DiskCleaner"
HELPER_NAME = "disk_cleaner_helper"
INSTALLED_HELPER = "/usr/lib/disk-cleaner"


def human_kb(kb):
    value = float(kb or 0)
    for unit in ("KiB", "MiB", "GiB", "TiB"):
        if value < 1024 or unit == "TiB":
            return f"{value:.0f} {unit}" if unit == "KiB" else f"{value:.1f} {unit}"
        value /= 1024
    return f"{value:.1f} TiB"


def on_main(callback):
    GLib.idle_add(lambda: (callback(), False)[1])


def path_size_kb(path):
    """Total size of everything under path, in KiB. Symlinks are not followed."""
    total = 0
    stack = [path]
    while stack:
        current = stack.pop()
        try:
            with os.scandir(current) as entries:
                for entry in entries:
                    try:
                        if entry.is_dir(follow_symlinks=False):
                            stack.append(entry.path)
                        elif entry.is_file(follow_symlinks=False):
                            total += entry.stat(follow_symlinks=False).st_size
                    except OSError:
                        continue
        except OSError:
            continue
    return total // 1024


def clear_directory(path):
    """Delete everything inside path but keep the directory. Returns KiB freed."""
    freed = 0
    try:
        entries = list(os.scandir(path))
    except OSError:
        return 0
    for entry in entries:
        try:
            if entry.is_dir(follow_symlinks=False):
                freed += path_size_kb(entry.path)
                shutil.rmtree(entry.path, ignore_errors=True)
            else:
                freed += entry.stat(follow_symlinks=False).st_size // 1024
                os.unlink(entry.path)
        except OSError:
            continue
    return freed


def home_dir():
    return os.path.expanduser("~")


def cache_dir():
    return os.path.join(home_dir(), ".cache")


def trash_dirs():
    base = os.path.join(home_dir(), ".local", "share", "Trash")
    return [os.path.join(base, "files"), os.path.join(base, "info")]


# Chromium-family browsers keep their profile in ~/.config, and everything worth
# reclaiming there is inside the profile rather than in ~/.cache.
BROWSER_DIRS = (
    "net.imput.helium",
    "chromium",
    "google-chrome",
    "google-chrome-beta",
    "vivaldi",
    "BraveSoftware",
    "microsoft-edge",
    "Microsoft Edge",
)
BROWSER_CACHES = (
    "Cache",
    "Code Cache",
    "GPUCache",
    "GPUPersistentCache",
    "GrShaderCache",
    "ShaderCache",
    "DawnGraphiteCache",
    "DawnWebGPUCache",
    "Shared Dictionary",
)
BROWSER_SITE_DATA = ("Service Worker", "IndexedDB", "Session Storage")


def browser_profiles():
    """Every Chromium profile directory under ~/.config, one level of vendor dirs deep."""
    found = []
    for name in BROWSER_DIRS:
        base = os.path.join(home_dir(), ".config", name)
        if not os.path.isdir(base):
            continue
        candidates = [base]
        try:
            candidates += [entry.path for entry in os.scandir(base) if entry.is_dir(follow_symlinks=False)]
        except OSError:
            continue
        for candidate in candidates:
            try:
                children = [entry.name for entry in os.scandir(candidate) if entry.is_dir(follow_symlinks=False)]
            except OSError:
                continue
            if "Default" in children or any(child.startswith("Profile ") for child in children):
                for child in children:
                    if child == "Default" or child.startswith("Profile "):
                        found.append(os.path.join(candidate, child))
    return found


def browser_data_kb(names):
    return sum(path_size_kb(os.path.join(profile, name)) for profile in browser_profiles() for name in names)


def clear_browser_data(names):
    freed = 0
    for profile in browser_profiles():
        for name in names:
            freed += clear_directory(os.path.join(profile, name))
    return freed


# Electron and Qt apps keep their caches inside their own folder rather than in
# ~/.cache, so the caches have to be found by name next to the data.
APP_ROOTS = (".config", ".local/share")
APP_CACHE_NAMES = (
    "Cache",
    "cache",
    "CachedData",
    "Code Cache",
    "GPUCache",
    "GrShaderCache",
    "ShaderCache",
    "DawnCache",
    "logs",
    "Logs",
    "Crashpad",
    "Crash Reports",
)


def app_dirs():
    """Every application folder directly under ~/.config and ~/.local/share."""
    found = []
    for root in APP_ROOTS:
        base = os.path.join(home_dir(), root)
        try:
            with os.scandir(base) as entries:
                for entry in entries:
                    if entry.is_dir(follow_symlinks=False):
                        found.append(entry.path)
        except OSError:
            continue
    return found


def app_dirs_with_sizes(limit=8):
    sized = [(path, path_size_kb(path)) for path in app_dirs()]
    sized.sort(key=lambda item: -item[1])
    return [(path, kb) for path, kb in sized if kb][:limit]


def app_caches_kb():
    return sum(path_size_kb(os.path.join(app, name)) for app in app_dirs() for name in APP_CACHE_NAMES)


def clear_app_caches():
    return sum(clear_directory(os.path.join(app, name)) for app in app_dirs() for name in APP_CACHE_NAMES)


# Capy keeps a checkout per thread under ~/.capy, which no cache row would ever
# find. A worktree still in use has to survive, so only idle ones are removed.
CAPY_HOME = os.path.join(home_dir(), ".capy")
CAPY_SCRATCH = (".capy/work", ".capy/tool-outputs")
WORKTREE_IDLE_SECONDS = 3600


def capy_scratch_kb():
    return sum(path_size_kb(os.path.join(home_dir(), rel)) for rel in CAPY_SCRATCH)


def worktree_dirs():
    try:
        with os.scandir(os.path.join(CAPY_HOME, "worktrees")) as entries:
            return [entry.path for entry in entries if entry.is_dir(follow_symlinks=False)]
    except OSError:
        return []


def idle_worktree_dirs(idle=WORKTREE_IDLE_SECONDS):
    """Worktrees nothing has touched for a while; an open thread keeps its own busy."""
    cutoff = time.time() - idle
    fresh = []
    for path in worktree_dirs():
        try:
            if os.path.getmtime(path) >= cutoff:
                fresh.append(path)
        except OSError:
            continue
    return [path for path in worktree_dirs() if path not in fresh], fresh


def capy_reclaimable_kb():
    """Only what Clear would actually remove: scratch plus the idle worktrees."""
    stale, _fresh = idle_worktree_dirs()
    return capy_scratch_kb() + sum(path_size_kb(path) for path in stale)


def clear_capy():
    freed = sum(clear_directory(os.path.join(home_dir(), rel)) for rel in CAPY_SCRATCH)
    stale, _fresh = idle_worktree_dirs()
    for path in stale:
        freed += path_size_kb(path)
        shutil.rmtree(path, ignore_errors=True)
    return freed


def running_browsers():
    names = set()
    wanted = ("helium", "chrome", "chromium", "brave", "vivaldi", "msedge")
    try:
        pids = [entry for entry in os.listdir("/proc") if entry.isdigit()]
    except OSError:
        return ""
    for pid in pids:
        try:
            with open(f"/proc/{pid}/comm", encoding="utf-8", errors="replace") as handle:
                comm = handle.read().strip().lower()
        except OSError:
            continue
        if "crashpad" in comm:
            continue
        for name in wanted:
            if comm == name or comm.startswith(name + "-"):
                names.add(name.capitalize())
    return ", ".join(sorted(names))


class HelperError(Exception):
    pass


class Helper:
    """A single privileged helper process, started on first use."""

    def __init__(self):
        self.proc = None
        self.lock = threading.Lock()

    def path(self):
        override = os.environ.get("DISK_QUOTA_HELPER")
        if override:
            return override
        here = os.path.dirname(os.path.abspath(__file__))
        for candidate in (
            os.path.join(INSTALLED_HELPER, HELPER_NAME),
            os.path.join(here, HELPER_NAME),
            os.path.join(here, HELPER_NAME + ".py"),
        ):
            if os.path.exists(candidate):
                return candidate
        return None

    def _start(self):
        if self.proc is not None and self.proc.poll() is None:
            return
        path = self.path()
        if path is None:
            raise HelperError("disk_quota_helper is missing; reinstall the package")
        pkexec = shutil.which("pkexec")
        if os.environ.get("DISK_QUOTA_HELPER"):
            argv = [sys.executable, path, "serve"]
        elif os.geteuid() == 0:
            argv = [sys.executable, path, "serve"]
        elif pkexec:
            argv = [pkexec, path, "serve"]
        else:
            raise HelperError("pkexec is missing, so the helper cannot become root")
        self.proc = subprocess.Popen(
            argv,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )

    def _stop_reason(self):
        detail = ""
        code = None
        if self.proc is not None and self.proc.stderr is not None:
            code = self.proc.poll()
            try:
                detail = self.proc.stderr.read() or ""
            except (OSError, ValueError):
                detail = ""
        self.proc = None
        lines = [line.strip() for line in detail.splitlines() if line.strip()]
        if lines:
            return lines[-1]
        if code in (126, 127):
            return "authentication was cancelled, or polkit refused to start the helper"
        return "the helper stopped without saying why"

    def call(self, action, **kwargs):
        request = dict(kwargs, action=action)
        with self.lock:
            self._start()
            proc = self.proc
            try:
                proc.stdin.write(json.dumps(request) + "\n")
                proc.stdin.flush()
                line = proc.stdout.readline()
            except (BrokenPipeError, ValueError, AttributeError):
                raise HelperError(self._stop_reason())
            if not line:
                raise HelperError(self._stop_reason())
        try:
            reply = json.loads(line)
        except json.JSONDecodeError:
            raise HelperError("the helper sent something that is not JSON")
        if not reply.get("ok"):
            raise HelperError(reply.get("error") or "the helper failed without a reason")
        return reply.get("data")

    def call_async(self, action, done, **kwargs):
        def work():
            try:
                data = self.call(action, **kwargs)
            except Exception as exc:  # surfaced in the window, never fatal
                failure = exc
                on_main(lambda: done(None, failure))
                return
            on_main(lambda: done(data, None))

        threading.Thread(target=work, daemon=True).start()




class CleanerWindow(Adw.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="Disk Cleaner")
        self.set_default_size(820, 780)

        self.helper = Helper()
        self.clean_rows = {}
        self.folder_rows = []
        self.app_rows = []
        self.fs_rows = []

        self.toasts = Adw.ToastOverlay()
        self.set_content(self.toasts)
        toolbar = Adw.ToolbarView()
        self.toasts.set_child(toolbar)

        header = Adw.HeaderBar()
        header.set_title_widget(Adw.WindowTitle(title="Disk Cleaner", subtitle=""))
        self.reload_button = Gtk.Button(icon_name="view-refresh-symbolic", tooltip_text="Rescan")
        self.reload_button.connect("clicked", lambda *_: self.rescan())
        header.pack_start(self.reload_button)
        about = Gtk.Button(icon_name="help-about-symbolic", tooltip_text="About")
        about.connect("clicked", lambda *_: self.show_about())
        header.pack_end(about)
        toolbar.add_top_bar(header)

        page = Adw.PreferencesPage()
        toolbar.set_content(page)

        self.drive_group = Adw.PreferencesGroup(
            title="Drives",
            description="Space already in use on every mounted drive.",
        )
        page.add(self.drive_group)
        self.drive_spinner = Adw.ActionRow(title="Measuring…")
        spinner = Gtk.Spinner(valign=Gtk.Align.CENTER)
        spinner.start()
        self.drive_spinner.add_suffix(spinner)
        self.drive_group.add(self.drive_spinner)
        self.fs_rows = [self.drive_spinner]

        self.clean_group = Adw.PreferencesGroup(
            title="Safe to clear",
            description="These rebuild themselves. Each one asks before it deletes and reports what it freed.",
        )
        page.add(self.clean_group)

        for key, title, subtitle in (
            ("trash", "Trash", "Files you already deleted"),
            ("thumbnails", "Thumbnail cache", "Regenerated as you browse"),
            ("cache", "App caches in ~/.cache", "Everything apps drop in the cache directory"),
            ("capy", "Capy scratch and worktrees", "Scratch files, tool output, and worktrees idle for over an hour"),
            ("apps", "App caches", "Cache and log folders inside app folders in your home"),
            ("browser", "Browser caches", "Cache, code cache and shaders in every profile"),
            ("browserdata", "Browser site data", "Service Worker and IndexedDB; some sites ask you to sign in again"),
            ("pacman", "Package cache", "/var/cache/pacman/pkg, keeps the newest version"),
            ("journal", "System journal", "/var/log/journal, cut back to 200 MiB"),
        ):
            row = Adw.ActionRow(title=title, subtitle=subtitle)
            size = Gtk.Label(label="—")
            size.add_css_class("dim-label")
            row.add_suffix(size)
            button = Gtk.Button(label="Clear", valign=Gtk.Align.CENTER)
            button.add_css_class("flat")
            button.set_sensitive(False)
            button.connect("clicked", lambda _b, k=key: self.confirm(k))
            row.add_suffix(button)
            self.clean_group.add(row)
            self.clean_rows[key] = {"row": row, "size": size, "button": button, "kb": 0}

        self.folder_group = Adw.PreferencesGroup(
            title="Largest folders in your home",
            description="Read-only. Tap one to open it and delete what you no longer need.",
        )
        page.add(self.folder_group)
        self.folder_spinner = Adw.ActionRow(title="Measuring…")
        folder_spinner = Gtk.Spinner(valign=Gtk.Align.CENTER)
        folder_spinner.start()
        self.folder_spinner.add_suffix(folder_spinner)
        self.folder_group.add(self.folder_spinner)
        self.folder_rows = [self.folder_spinner]

        self.app_group = Adw.PreferencesGroup(
            title="App folders",
            description="Each app's own folder under ~/.config and ~/.local/share. Read-only; tap one to open it.",
        )
        page.add(self.app_group)

        self.rescan()

    def toast(self, message):
        self.toasts.add_toast(Adw.Toast(title=message, timeout=4))

    def show_about(self):
        dialog = Adw.AboutDialog(
            application_name="Disk Cleaner",
            application_icon="disk-cleaner",
            developer_name="Methusan105",
            version="1.0.0",
            comments="Find out where the space went, and clear the things that come back on their own.",
            license_type=Gtk.License.MIT_X11,
        )
        dialog.present(self)

    def rescan(self):
        self.reload_button.set_sensitive(False)
        for row in self.folder_rows:
            self.folder_group.remove(row)
        self.folder_rows = [self.folder_spinner]
        self.folder_group.add(self.folder_spinner)

        def work():
            drives = self.drives()
            sizes = {
                "trash": sum(path_size_kb(path) for path in trash_dirs()),
                "thumbnails": path_size_kb(os.path.join(cache_dir(), "thumbnails")),
                "cache": path_size_kb(cache_dir()),
                "capy": capy_reclaimable_kb(),
                "apps": app_caches_kb(),
                "browser": browser_data_kb(BROWSER_CACHES),
                "browserdata": browser_data_kb(BROWSER_SITE_DATA),
            }
            try:
                sizes.update(self.helper.call("reclaimable"))
                error = None
            except Exception as exc:
                error = str(exc)
            folders = self.largest_folders()
            apps = app_dirs_with_sizes()
            on_main(lambda: self.render(drives, folders, apps, sizes, error))

        threading.Thread(target=work, daemon=True).start()

    def drives(self):
        rc, out, err = subprocess.run(
            ["findmnt", "--json", "--list", "--output", "TARGET,SOURCE,FSTYPE"],
            capture_output=True, text=True,
        ), "", ""
        try:
            listing = json.loads(rc.stdout or "{}")
        except json.JSONDecodeError:
            return []
        skip = {"proc", "sysfs", "devtmpfs", "tmpfs", "cgroup2", "overlay", "squashfs", "nsfs", "fuse.gvfsd-fuse", "fuse.portal", "efivarfs", "bpf", "autofs", "ramfs", "debugfs", "tracefs", "securityfs", "pstore", "configfs", "fusectl", "mqueue", "hugetlbfs"}
        found = []
        seen = set()
        for entry in listing.get("filesystems", []):
            fstype = (entry.get("fstype") or "").lower()
            target = entry.get("target") or ""
            if fstype in skip or not target or target in seen:
                continue
            try:
                stats = os.statvfs(target)
            except OSError:
                continue
            total = stats.f_blocks * stats.f_frsize // 1024
            free = stats.f_bavail * stats.f_frsize // 1024
            if not total:
                continue
            seen.add(target)
            found.append({"target": target, "device": entry.get("source") or "", "fstype": fstype,
                          "total_kb": total, "free_kb": free})
        found.sort(key=lambda fs: fs["target"] != "/")
        return found

    def largest_folders(self, limit=6):
        found = []
        try:
            with os.scandir(home_dir()) as entries:
                for entry in entries:
                    if entry.is_dir(follow_symlinks=False):
                        found.append((entry.name, path_size_kb(entry.path)))
        except OSError:
            return []
        found.sort(key=lambda item: -item[1])
        return [item for item in found if item[1]][:limit]

    def render(self, drives, folders, apps, sizes, error):
        self.reload_button.set_sensitive(True)

        for row in self.fs_rows:
            self.drive_group.remove(row)
        self.fs_rows = []
        for fs in drives:
            row = Adw.ActionRow(title=fs["target"], subtitle=f"{fs['device']} · {fs['fstype']}")
            value = Gtk.Label(label=f"{human_kb(fs['free_kb'])} free of {human_kb(fs['total_kb'])}")
            for name in ("success", "warning", "error"):
                value.remove_css_class(name)
            share = fs["free_kb"] / fs["total_kb"]
            if share < 0.05:
                value.add_css_class("error")
            elif share < 0.10:
                value.add_css_class("warning")
            row.add_suffix(value)
            self.drive_group.add(row)
            self.fs_rows.append(row)
        if not drives:
            row = Adw.ActionRow(title="No mounted drive could be measured")
            self.drive_group.add(row)
            self.fs_rows.append(row)

        self.folder_group.remove(self.folder_spinner)
        self.folder_rows = []
        if not folders:
            row = Adw.ActionRow(title="Nothing to measure")
            self.folder_group.add(row)
            self.folder_rows.append(row)
        for name, kb in folders:
            row = Adw.ActionRow(title=name, subtitle=human_kb(kb), activatable=True)
            row.set_tooltip_text(f"Open {os.path.join(home_dir(), name)}")
            row.connect("activated", lambda _r, n=name: self.open_path(os.path.join(home_dir(), n)))
            self.folder_group.add(row)
            self.folder_rows.append(row)

        for row in self.app_rows:
            self.app_group.remove(row)
        self.app_rows = []
        for path, kb in apps:
            row = Adw.ActionRow(title=os.path.basename(path), subtitle=human_kb(kb), activatable=True)
            row.set_tooltip_text(f"Open {path}")
            row.connect("activated", lambda _r, p=path: self.open_path(p))
            self.app_group.add(row)
            self.app_rows.append(row)

        stale, fresh = idle_worktree_dirs()
        if fresh:
            self.clean_rows["capy"]["row"].set_subtitle(
                f"Scratch and tool output; skips {len(fresh)} worktree(s) used in the last hour"
            )
        running = running_browsers()
        if running:
            self.clean_rows["browser"]["row"].set_subtitle(
                f"Cache, code cache and shaders — quit {running} first"
            )
            self.clean_rows["browserdata"]["row"].set_subtitle(
                f"Service Worker and IndexedDB — quit {running} first, signs you out of some sites"
            )

        for key in ("pacman", "journal"):
            if error:
                self.clean_rows[key]["size"].set_text("unavailable")
            else:
                self.clean_rows[key]["size"].set_text(human_kb(sizes.get(f"{key}_kb", 0)))
        for key in ("trash", "thumbnails", "cache", "capy", "apps", "browser", "browserdata"):
            self.clean_rows[key]["size"].set_text(human_kb(sizes.get(key, 0)))

        for key, row in self.clean_rows.items():
            kb = int(sizes.get(key, 0) or 0)
            row["kb"] = kb
            row["button"].set_sensitive(kb >= 1024)
        if error:
            self.toast(error)

    def open_path(self, path):
        Gtk.UriLauncher.new(Gio.File.new_for_path(path).get_uri()).launch(self, None, None, None)

    def confirm(self, key):
        row = self.clean_rows[key]
        body = f"{human_kb(row['kb'])} will be deleted. This cannot be undone."
        if key == "capy":
            body += " Idle worktrees lose their checkout; an open Capy thread rebuilds its own."
        if key == "browserdata":
            body += " Sites that keep their session in IndexedDB will ask you to sign in again."
        dialog = Adw.AlertDialog(heading=f"Clear {row['row'].get_title().lower()}?", body=body)
        dialog.add_response("cancel", "Cancel")
        dialog.add_response("clear", "Clear")
        dialog.set_response_appearance("clear", Adw.ResponseAppearance.DESTRUCTIVE)
        dialog.set_default_response("cancel")
        dialog.set_close_response("cancel")
        dialog.connect("response", lambda _d, response: self.clear(key) if response == "clear" else None)
        dialog.present(self)

    def clear(self, key):
        for row in self.clean_rows.values():
            row["button"].set_sensitive(False)

        def work():
            try:
                if key == "trash":
                    freed = sum(clear_directory(path) for path in trash_dirs())
                elif key == "thumbnails":
                    freed = clear_directory(os.path.join(cache_dir(), "thumbnails"))
                elif key == "cache":
                    freed = clear_directory(cache_dir())
                elif key == "capy":
                    freed = clear_capy()
                elif key == "apps":
                    freed = clear_app_caches()
                elif key == "browser":
                    freed = clear_browser_data(BROWSER_CACHES)
                elif key == "browserdata":
                    freed = clear_browser_data(BROWSER_SITE_DATA)
                else:
                    freed = int(self.helper.call("cleanup", target=key).get("freed_kb", 0))
                error = None
            except Exception as exc:
                freed, error = 0, str(exc)
            on_main(lambda: self.cleared(key, freed, error))

        threading.Thread(target=work, daemon=True).start()

    def cleared(self, key, freed, error):
        if error:
            self.toast(error)
        else:
            self.toast(f"Freed {human_kb(freed)} from {self.clean_rows[key]['row'].get_title().lower()}")
        self.rescan()


class CleanerApp(Adw.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID, flags=Gio.ApplicationFlags.DEFAULT_FLAGS)
        self.window = None

    def do_activate(self):
        if self.window is None:
            self.window = CleanerWindow(self)
        self.window.present()


def main(argv):
    return CleanerApp().run(argv)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
