# Disk Cleaner

A GNOME window that answers "what is eating my disk, and what can I delete
without thinking about it". Quotas live in the separate `disk-quota-gui`
package; this one only cleans.

## What it shows

- **Drives** — used and free on every mounted filesystem, coloured once a drive
  drops under 10% or 5% free.
- **Largest folders in your home** — read-only, tap one to open it.
- **App folders** — the biggest app directories under `~/.config` and
  `~/.local/share`, also read-only.

## What it deletes, with a confirmation each time

| Row | What goes |
|---|---|
| Trash | files you already deleted |
| Thumbnail cache | `~/.cache/thumbnails` |
| App caches in `~/.cache` | the rest of the cache directory |
| Capy scratch and worktrees | `~/.capy/work`, `~/.capy/tool-outputs`, and worktrees idle for over an hour |
| App caches | `Cache`, `cache`, `CachedData`, `Code Cache`, `GPUCache`, shader caches, `logs`, `Crashpad` inside app folders |
| Browser caches | the same set inside every Chromium-family profile |
| Browser site data | `Service Worker`, `IndexedDB`, `Session Storage` — signs you out of sites that keep a session there |
| Package cache | `paccache -rk1`, keeping the newest version |
| System journal | `journalctl --vacuum-size=200M` |

`Cookies`, `Login Data` and `Local Storage` are never touched: clearing them is
a different act from clearing caches.

## Install

```sh
git clone https://github.com/Methusan105/archconfig
cd archconfig/disk-cleaner
makepkg -si
```

The two system-wide rows need root and go through `pkexec` with the polkit
action `io.github.methusan105.DiskCleaner.manage`; the rest runs as you.
