# Disk Quotas

A GNOME window for per-user disk quotas — the Linux equivalent of the Windows
"Quota" tab, which Arch does not ship. `quota-tools` is CLI only, so this puts a
window over it: pick a drive, see the traffic light, and set a cap per user.

The status label next to the drive goes **red** when quotas are off, **amber**
while `quotacheck` is rebuilding the database, and **green** once limits are
being enforced.

## What it can and cannot manage

Quotas are a filesystem feature. Only ext4, XFS and other quota-aware Linux
filesystems appear in the drive list; **NTFS and exFAT drives cannot hold
quotas**, and for those the only option is a read-only mount
(`GNOME Disks → Edit Mount Options → add ,ro`).

## Install

```sh
git clone https://github.com/Methusan105/archconfig
cd archconfig/disk-quota-gui
makepkg -si
```

The package depends on `quota-tools`, so the commands are there from the start.
The window itself is also in your app grid as **Disk Quotas**.

## Use

1. Pick the drive.
2. Flip **Enforce quotas** on. This adds `usrquota` to `/etc/fstab` for that
   mountpoint (a timestamped `fstab.diskquota-*.bak` is written first), remounts
   the filesystem, runs `quotacheck` and starts the quota service. It is
   idempotent — turning it on when it is already on does nothing.
3. Tap a user to set a **soft** limit (grace period) and a **hard** limit
   (writes are refused past it). Zero means no limit.

The trash button in the header opens **Free up space**: the drive's free space,
the largest folders in your home, and the cleanups whose contents come back on
their own — trash, thumbnails, app caches, browser caches, browser site data,
package cache and the system journal. Each asks before deleting and reports what
it freed. Browser site data is the one that signs you out of sites that keep
their session in IndexedDB.

Turning **Enforce quotas** off stops tracking with `quotaoff`; the `usrquota`
option stays in fstab, so tracking comes back on the next boot.

## How it works

`disk_quota_gui.py` is the window and runs as you. Everything that needs root
lives in `disk_quota_helper.py`: the window starts it once through `pkexec`
(the polkit action is `io.github.methusan105.DiskQuota.manage`, `auth_admin_keep`
so it is one password per session, not per click) and then exchanges JSON lines
with it over stdin/stdout. Nothing listens on a port.

The helper writes nothing but quota limits and the `usrquota` option; usage is
read from `repquota`, which is parsed by uid so grace columns cannot shift the
numbers.

## Uninstall

```sh
sudo pacman -Rns disk-quota-gui
```

Then remove `usrquota` from `/etc/fstab` and run `sudo quotaoff -u /` if you no
longer want tracking at all.
