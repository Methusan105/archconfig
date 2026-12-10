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
            version="1.0.5",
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
