#!/usr/bin/env python3
"""Disk Quotas — a window over the Linux quota tools.

Everything that touches root lives in disk_quota_helper, which this window
starts once through pkexec and then talks to over stdin/stdout.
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

APP_ID = "io.github.methusan105.DiskQuota"
HELPER_NAME = "disk_quota_helper"
INSTALLED_HELPER = "/usr/lib/disk-quota-gui"
KIB_PER_GIB = 1024 * 1024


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


class LimitDialog(Adw.Dialog):
    def __init__(self, window, user):
        super().__init__()
        self.window = window
        self.user = user
        self.set_title(f"Limits for {user['name']}")
        self.set_content_width(440)
        self.set_content_height(430)

        toolbar = Adw.ToolbarView()
        header = Adw.HeaderBar()
        header.set_show_end_title_buttons(False)
        close = Gtk.Button(label="Cancel")
        close.connect("clicked", lambda *_: self.close())
        header.pack_start(close)
        apply = Gtk.Button(label="Apply")
        apply.add_css_class("suggested-action")
        apply.connect("clicked", self.on_apply)
        header.pack_end(apply)
        toolbar.add_top_bar(header)

        fs = window.current_fs() or {"mountpoint": "/"}
        page = Adw.PreferencesPage()
        group = Adw.PreferencesGroup(
            title="Limits",
            description=f"{human_kb(user.get('used_kb'))} used on {fs['mountpoint']}",
        )
        page.add(group)

        self.limit_row = Adw.SwitchRow(title="Limit this user", subtitle="Off means no cap at all")
        self.limit_row.set_active(bool(user.get("hard_kb")))
        self.limit_row.connect("notify::active", lambda *_: self.sync())
        group.add(self.limit_row)

        hard_gib = (user.get("hard_kb") or 0) / KIB_PER_GIB
        soft_gib = (user.get("soft_kb") or 0) / KIB_PER_GIB
        self.hard_row = Adw.SpinRow(
            title="Hard limit (GiB)",
            subtitle="Writes are refused once this is reached",
            adjustment=Gtk.Adjustment(value=hard_gib, lower=0, upper=1000000, step_increment=1, page_increment=10),
            climb_rate=1,
            digits=1,
        )
        self.soft_row = Adw.SpinRow(
            title="Soft limit (GiB)",
            subtitle="Grace period before writes are refused",
            adjustment=Gtk.Adjustment(value=soft_gib or hard_gib, lower=0, upper=1000000, step_increment=1, page_increment=10),
            climb_rate=1,
            digits=1,
        )
        group.add(self.hard_row)
        group.add(self.soft_row)

        self.sync()
        toolbar.set_content(page)
        self.set_child(toolbar)

    def sync(self):
        enabled = self.limit_row.get_active()
        self.hard_row.set_sensitive(enabled)
        self.soft_row.set_sensitive(enabled)
        self.hard_row.set_subtitle(
            f"{human_kb(self.hard_row.get_value() * KIB_PER_GIB)} — writes are refused past this"
            if enabled
            else "Writes are refused past this"
        )
        self.soft_row.set_subtitle(
            f"{human_kb(self.soft_row.get_value() * KIB_PER_GIB)} — grace period before writes are refused"
            if enabled
            else "Grace period before writes are refused"
        )

    def on_apply(self, *_):
        fs = self.window.current_fs()
        if fs is None:
            self.close()
            return
        if self.limit_row.get_active():
            hard = int(round(self.hard_row.get_value() * KIB_PER_GIB))
            soft = int(round(self.soft_row.get_value() * KIB_PER_GIB))
            if hard <= 0:
                self.window.toast("Give the user a hard limit above zero")
                return
            soft = min(soft, hard) if soft > 0 else hard
        else:
            soft = hard = 0
        self.close()
        self.window.helper.call_async(
            "set",
            self.window.on_users,
            mountpoint=fs["mountpoint"],
            uid=self.user["uid"],
            soft_kb=soft,
            hard_kb=hard,
        )


class FreeSpaceDialog(Adw.Dialog):
    """Where the space went, and the few cleanups that are safe to offer."""

    def __init__(self, window):
        super().__init__()
        self.window = window
        self.set_title("Free up space")
        self.set_content_width(560)
        self.set_content_height(600)

        toolbar = Adw.ToolbarView()
        header = Adw.HeaderBar()
        refresh = Gtk.Button(icon_name="view-refresh-symbolic", tooltip_text="Rescan")
        refresh.connect("clicked", lambda *_: self.rescan())
        header.pack_start(refresh)
        toolbar.add_top_bar(header)

        page = Adw.PreferencesPage()
        toolbar.set_content(page)

        self.drive_group = Adw.PreferencesGroup(title="Drive")
        page.add(self.drive_group)

        self.free_row = Adw.ActionRow(title="Free space")
        self.free_value = Gtk.Label(label="scanning…")
        self.free_value.add_css_class("dim-label")
        self.free_row.add_suffix(self.free_value)
        self.drive_group.add(self.free_row)

        self.clean_group = Adw.PreferencesGroup(
            title="Safe to clear",
            description="These rebuild themselves. Nothing else on the drive is touched.",
        )
        page.add(self.clean_group)

        self.clean_rows = {}
        for key, title, subtitle in (
            ("trash", "Trash", "Files you already deleted"),
            ("thumbnails", "Thumbnail cache", "Regenerated as you browse"),
            ("cache", "App caches", "Everything else in ~/.cache"),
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

        self.app_group = Adw.PreferencesGroup(
            title="App folders",
            description="Each app's own folder under ~/.config and ~/.local/share. Read-only; tap one to open it.",
        )
        page.add(self.app_group)
        self.app_rows = []

        self.spinner_row = Adw.ActionRow(title="Measuring…")
        spinner = Gtk.Spinner(valign=Gtk.Align.CENTER)
        spinner.start()
        self.spinner_row.add_suffix(spinner)
        self.folder_rows = [self.spinner_row]
        self.folder_group.add(self.spinner_row)

        self.set_child(toolbar)
        self.rescan()

    def rescan(self):
        for row in self.folder_rows:
            self.folder_group.remove(row)
        self.folder_rows = [self.spinner_row]
        self.folder_group.add(self.spinner_row)
        self.spinner_row.set_visible(True)

        def work():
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
                sizes.update(self.window.helper.call("reclaimable"))
                error = None
            except Exception as exc:
                error = str(exc)
            folders = self.largest_folders()
            apps = app_dirs_with_sizes()
            on_main(lambda: self.render(folders, apps, sizes, error))

        threading.Thread(target=work, daemon=True).start()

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

    def render(self, folders, apps, sizes, error):
        self.folder_group.remove(self.spinner_row)
        self.folder_rows = []
        if not folders:
            row = Adw.ActionRow(title="Nothing to measure")
            self.folder_group.add(row)
            self.folder_rows.append(row)
        for name, kb in folders:
            row = Adw.ActionRow(title=name, subtitle=human_kb(kb), activatable=True)
            row.set_tooltip_text(f"Open {os.path.join(home_dir(), name)}")
            row.connect("activated", lambda _r, n=name: self.open_folder(n))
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

        fs = self.window.fs_state or {}
        total = fs.get("total_kb") or 0
        free = fs.get("free_kb") or 0
        for name in ("success", "warning", "error"):
            self.free_value.remove_css_class(name)
        if total:
            self.free_value.set_text(f"{human_kb(free)} free of {human_kb(total)}")
            share = free / total
            if share < 0.05:
                self.free_value.add_css_class("error")
            elif share < 0.10:
                self.free_value.add_css_class("warning")
        else:
            self.free_value.set_text("unknown")

        _stale, fresh = idle_worktree_dirs()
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
            self.window.toast(error)

    def open_folder(self, name):
        self.open_path(os.path.join(home_dir(), name))

    def open_path(self, path):
        Gtk.UriLauncher.new(Gio.File.new_for_path(path).get_uri()).launch(self, None, None, None)

    def confirm(self, key):
        row = self.clean_rows[key]
        body = f"{human_kb(row['kb'])} will be deleted. This cannot be undone."
        if key == "capy":
            body += " Idle worktrees lose their checkout; an open Capy thread rebuilds its own."
        if key == "browserdata":
            body += " Sites that keep their session in IndexedDB will ask you to sign in again."
        dialog = Adw.AlertDialog(
            heading=f"Clear {row['row'].get_title().lower()}?",
            body=body,
        )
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
                    freed = int(self.window.helper.call("cleanup", target=key).get("freed_kb", 0))
                error = None
            except Exception as exc:
                freed, error = 0, str(exc)
            on_main(lambda: self.cleared(key, freed, error))

        threading.Thread(target=work, daemon=True).start()

    def cleared(self, key, freed, error):
        if error:
            self.window.toast(error)
        else:
            self.window.toast(f"Freed {human_kb(freed)} from {self.clean_rows[key]['row'].get_title().lower()}")
        # Quota usage moves with these deletions, so the window behind it is stale.
        self.window.reload()
        self.rescan()


class QuotaWindow(Adw.ApplicationWindow):
    def __init__(self, app):
        super().__init__(application=app, title="Disk Quotas")
        self.set_default_size(820, 700)

        self.helper = Helper()
        self.fs_list = []
        self.fs_state = None
        self.users = []
        self.busy = False
        self.syncing = False
        self.loading_model = False
        self.user_widgets = []
        self.progress_toast = None

        self.toasts = Adw.ToastOverlay()
        self.set_content(self.toasts)
        toolbar = Adw.ToolbarView()
        self.toasts.set_child(toolbar)

        header = Adw.HeaderBar()
        self.title_widget = Adw.WindowTitle(title="Disk Quotas", subtitle="")
        header.set_title_widget(self.title_widget)
        self.reload_button = Gtk.Button(icon_name="view-refresh-symbolic", tooltip_text="Reload")
        self.reload_button.connect("clicked", lambda *_: self.reload())
        header.pack_start(self.reload_button)
        self.free_button = Gtk.Button(icon_name="user-trash-symbolic", tooltip_text="Free up space")
        self.free_button.connect("clicked", lambda *_: self.open_free_space())
        header.pack_start(self.free_button)
        about_button = Gtk.Button(icon_name="help-about-symbolic", tooltip_text="About")
        about_button.connect("clicked", lambda *_: self.show_about())
        header.pack_end(about_button)
        toolbar.add_top_bar(header)

        self.banner = Adw.Banner(title="The quota tools are not installed", button_label="Install", revealed=False)
        self.banner.connect("button-clicked", lambda *_: self.install_tools())
        toolbar.add_top_bar(self.banner)

        page = Adw.PreferencesPage()
        toolbar.set_content(page)

        self.fs_group = Adw.PreferencesGroup(
            title="Drive",
            description="Per-user limits need a quota-aware filesystem (ext4, XFS). NTFS and exFAT drives cannot hold quotas.",
        )
        page.add(self.fs_group)

        self.drive_row = Adw.ComboRow(title="Filesystem")
        self.drive_row.connect("notify::selected", self.on_drive_changed)
        self.fs_group.add(self.drive_row)

        self.state_row = Adw.ActionRow(title="Quota tracking")
        self.spinner = Gtk.Spinner(valign=Gtk.Align.CENTER, visible=False)
        self.state_row.add_suffix(self.spinner)
        self.state_label = Gtk.Label(label="Off")
        self.state_row.add_suffix(self.state_label)
        self.fs_group.add(self.state_row)

        self.free_row = Adw.ActionRow(title="Free space")
        self.free_value = Gtk.Label(label="—")
        self.free_row.add_suffix(self.free_value)
        self.fs_group.add(self.free_row)

        self.switch_row = Adw.SwitchRow(title="Enforce quotas", subtitle="Cap what each user may write to this drive")
        self.switch_row.connect("notify::active", self.on_switch)
        self.fs_group.add(self.switch_row)

        self.users_group = Adw.PreferencesGroup(title="Users")
        page.add(self.users_group)

        self.reload()

    def current_fs(self):
        if self.fs_state is not None:
            return self.fs_state
        index = self.drive_row.get_selected()
        if 0 <= index < len(self.fs_list):
            return self.fs_list[index]
        return self.fs_list[0] if self.fs_list else None

    def toast(self, message, timeout=4):
        item = Adw.Toast(title=message, timeout=timeout)
        self.toasts.add_toast(item)
        return item

    def set_progress(self, message):
        """Hold an operation on screen: quota checks scan the whole drive."""
        self.spinner.set_visible(True)
        self.spinner.start()
        self.set_state_label("scanning")
        self.progress_toast = self.toast(message, timeout=0)

    def clear_progress(self):
        self.spinner.stop()
        self.spinner.set_visible(False)
        if self.progress_toast is not None:
            self.progress_toast.dismiss()
            self.progress_toast = None

    def show_about(self):
        dialog = Adw.AboutDialog(
            application_name="Disk Quotas",
            application_icon="disk-quota-gui",
            developer_name="Methusan105",
            version="1.0.9",
            comments="Per-user disk quotas for GNOME, backed by the Linux quota tools.",
            license_type=Gtk.License.MIT_X11,
        )
        dialog.present(self)

    def reload(self):
        if self.busy:
            return
        self.busy = True
        self.reload_button.set_sensitive(False)
        self.helper.call_async("status", self.on_status)

    def install_tools(self):
        self.banner.set_revealed(False)
        self.toast("Installing quota-tools…")
        self.helper.call_async("install", self.on_installed)

    def on_installed(self, data, error):
        if error is not None:
            self.toast(str(error))
            self.banner.set_revealed(True)
            return
        self.busy = False
        self.on_status(data, None)

    def on_status(self, data, error):
        self.busy = False
        self.reload_button.set_sensitive(True)
        if error is not None:
            self.toast(str(error))
            return

        self.banner.set_revealed(not data.get("tools_installed", True))
        previous = None
        current = self.current_fs()
        if current is not None:
            previous = current["mountpoint"]

        self.fs_list = data.get("filesystems") or []
        labels = [f"{fs['mountpoint']} · {fs['device']} · {fs['fstype']}" for fs in self.fs_list]
        self.loading_model = True
        self.drive_row.set_model(Gtk.StringList(strings=labels))
        index = 0
        for position, fs in enumerate(self.fs_list):
            if fs["mountpoint"] == previous:
                index = position
                break
        self.drive_row.set_selected(index)
        self.loading_model = False
        self.fs_state = None

        if not self.fs_list:
            self.drive_row.set_sensitive(False)
            self.switch_row.set_sensitive(False)
            self.state_label.set_text("No manageable drive")
            self.show_users([])
            return

        self.drive_row.set_sensitive(True)
        self.switch_row.set_sensitive(True)
        self.load_fs()

    def on_drive_changed(self, *_args):
        if self.loading_model:
            return
        self.fs_state = None
        self.load_fs()

    def load_fs(self):
        fs = self.current_fs()
        if fs is None:
            return
        self.helper.call_async("fs", self.on_fs, mountpoint=fs["mountpoint"])

    def on_fs(self, data, error):
        if error is not None:
            self.toast(str(error))
            return
        self.fs_state = data
        self.title_widget.set_subtitle(f"{data['mountpoint']} · {data['fstype']}")

        self.update_free_space(data)
        self.syncing = True
        self.switch_row.set_active(bool(data.get("quota_on")))
        self.syncing = False
        self.set_state_label(data.get("quota_state", "off"))

        if data.get("quota_on"):
            self.load_users()
        else:
            self.show_users([])

    def update_free_space(self, fs):
        total = fs.get("total_kb") or 0
        free = fs.get("free_kb") or 0
        for name in ("success", "warning", "error"):
            self.free_value.remove_css_class(name)
        if not total:
            self.free_value.set_text("unknown")
            return
        self.free_value.set_text(f"{human_kb(free)} free of {human_kb(total)}")
        share = free / total
        if share < 0.05:
            self.free_value.add_css_class("error")
        elif share < 0.10:
            self.free_value.add_css_class("warning")

    def set_state_label(self, state):
        for name in ("success", "warning", "error", "dim-label"):
            self.state_label.remove_css_class(name)
        text, css = {
            "on": ("Active", "success"),
            "scanning": ("Rebuilding…", "warning"),
        }.get(state, ("Off", "error"))
        self.state_label.set_text(text)
        self.state_label.add_css_class(css)

    def on_switch(self, row, _pspec):
        if self.syncing:
            return
        fs = self.current_fs()
        if fs is None:
            return
        wanted = row.get_active()
        if wanted == bool(fs.get("quota_on")):
            return
        if wanted:
            self.confirm_enable(fs)
        else:
            self.apply_switch(fs, "disable")

    def confirm_enable(self, fs):
        dialog = Adw.AlertDialog(
            heading="Turn on quota tracking?",
            body=(
                f"This adds usrquota to {fs['mountpoint']} in /etc/fstab, remounts the "
                "filesystem, rebuilds the quota database and starts the service. "
                "Existing files keep working; users only gain limits once you set them."
            ),
        )
        dialog.add_response("cancel", "Cancel")
        dialog.add_response("enable", "Turn on")
        dialog.set_response_appearance("enable", Adw.ResponseAppearance.SUGGESTED)
        dialog.set_default_response("cancel")
        dialog.connect("response", lambda _d, response: self.apply_switch(fs, "enable") if response == "enable" else self.reload())
        dialog.present(self)

    def apply_switch(self, fs, action):
        self.switch_row.set_sensitive(False)
        self.set_progress(
            "Rebuilding the quota database — this scans the whole drive, so it can take a minute"
            if action == "enable"
            else "Turning quota tracking off…"
        )
        self.helper.call_async(action, self.on_switched, mountpoint=fs["mountpoint"])

    def on_switched(self, data, error):
        self.clear_progress()
        self.switch_row.set_sensitive(True)
        if error is not None:
            self.toast(str(error))
            self.fs_state = None
            self.load_fs()
            return
        self.fs_state = data
        self.update_free_space(data)
        self.syncing = True
        self.switch_row.set_active(bool(data.get("quota_on")))
        self.syncing = False
        self.set_state_label(data.get("quota_state", "off"))
        if data.get("quota_on"):
            self.toast("Quota tracking is on for this drive")
            self.load_users()
        else:
            self.toast("Quota tracking is off for this drive")
            self.show_users([])

    def load_users(self):
        fs = self.current_fs()
        if fs is None:
            return
        self.helper.call_async("users", self.on_users, mountpoint=fs["mountpoint"])

    def on_users(self, data, error):
        if error is not None:
            self.toast(str(error))
            self.show_users([])
            return
        self.users = data or []
        self.show_users(self.users)

    def show_users(self, rows):
        for widget in self.user_widgets:
            self.users_group.remove(widget)
        self.user_widgets = []

        if not rows:
            placeholder = Adw.ActionRow(
                title="No users to show",
                subtitle="Turn quota tracking on for this drive to list users and set limits.",
            )
            self.users_group.add(placeholder)
            self.user_widgets.append(placeholder)
            return

        capacity = 0
        if self.fs_state is not None:
            capacity = self.fs_state.get("total_kb") or 0
            self.users_group.set_description(
                f"{human_kb(self.fs_state.get('free_kb'))} free on {self.fs_state['mountpoint']}"
            )
        for user in rows:
            row = self.build_user_row(user, capacity)
            self.users_group.add(row)
            self.user_widgets.append(row)

    def build_user_row(self, user, capacity_kb):
        used_kb = user.get("used_kb") or 0
        hard_kb = user.get("hard_kb") or 0
        drive_free = (self.fs_state or {}).get("free_kb") or 0

        # Free space for this user is whatever runs out first: the quota, or
        # the drive itself. A 5 GiB headroom under a quota is worth nothing on a
        # drive with 200 MiB left, so the smaller number is the honest one.
        quota_free = max(0, hard_kb - used_kb) if hard_kb else None
        free_kb = drive_free if quota_free is None else min(quota_free, drive_free)
        bound_by = "the drive" if quota_free is None or drive_free < quota_free else "the quota"

        if hard_kb:
            subtitle = f"{human_kb(used_kb)} used of {human_kb(hard_kb)} · {human_kb(free_kb)} free"
        else:
            subtitle = f"{human_kb(used_kb)} used · no limit · {human_kb(free_kb)} free"

        row = Adw.ActionRow(title=user["name"], subtitle=subtitle, activatable=True)
        row.set_tooltip_text(f"Free space is limited by {bound_by}")

        if hard_kb and used_kb >= hard_kb:
            row.add_suffix(self.chip("Over limit", "error"))
        elif free_kb <= 0:
            row.add_suffix(self.chip("Drive full", "error"))
        elif capacity_kb and drive_free < capacity_kb * 0.05:
            row.add_suffix(self.chip("Drive nearly full", "warning"))
        elif hard_kb and used_kb >= hard_kb * 0.9:
            row.add_suffix(self.chip("Almost full", "warning"))

        bar = Gtk.LevelBar()
        bar.set_min_value(0)
        bar.set_max_value(1)
        bar.set_size_request(120, -1)
        bar.set_valign(Gtk.Align.CENTER)
        fraction = 0.0
        if hard_kb:
            fraction = used_kb / hard_kb
        elif capacity_kb:
            fraction = used_kb / capacity_kb
        if capacity_kb and drive_free < capacity_kb * 0.05:
            # A nearly full drive matters more than a comfortable quota.
            fraction = max(fraction, 0.9)
        bar.set_value(min(1.0, max(0.0, fraction)))
        if hard_kb and fraction >= 0.9:
            bar.add_css_class("error")
        row.add_suffix(bar)

        # The number the bar only hints at, in the row where the user is.
        percent = Gtk.Label(label=f"{fraction * 100:.0f}%", valign=Gtk.Align.CENTER)
        percent.add_css_class("caption")
        percent.add_css_class("dim-label")
        percent.set_size_request(38, -1)
        percent.set_xalign(1.0)
        row.add_suffix(percent)

        edit = Gtk.Button(icon_name="document-edit-symbolic", valign=Gtk.Align.CENTER)
        edit.add_css_class("flat")
        edit.set_tooltip_text(f"Set limits for {user['name']}")
        edit.connect("clicked", lambda *_: self.open_limits(user))
        row.add_suffix(edit)
        row.connect("activated", lambda *_: self.open_limits(user))
        return row

    def chip(self, text, style):
        label = Gtk.Label(label=text, valign=Gtk.Align.CENTER)
        label.add_css_class("caption")
        label.add_css_class(style)
        return label

    def open_free_space(self):
        FreeSpaceDialog(self).present(self)

    def open_limits(self, user):
        if self.fs_state is None or not self.fs_state.get("quota_on"):
            self.toast("Turn quota tracking on first")
            return
        LimitDialog(self, user).present(self)


class DiskQuotaApp(Adw.Application):
    def __init__(self):
        super().__init__(application_id=APP_ID, flags=Gio.ApplicationFlags.DEFAULT_FLAGS)
        self.window = None

    def do_activate(self):
        if self.window is None:
            self.window = QuotaWindow(self)
        self.window.present()


def main(argv):
    return DiskQuotaApp().run(argv)


if __name__ == "__main__":
    sys.exit(main(sys.argv))
