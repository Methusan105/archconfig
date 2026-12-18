# GitHub Release Uploader Pro

Desktop uploader for GitHub release assets. wxWidgets window with an embedded
WebKit UI, libcurl for the transfers.

## What it does

- Uploads a file selection or a whole folder into the release matching a tag,
  using N parallel HTTP/1.1 connections (Workers, 1–16).
- Shows one combined speed figure — the sum of every transfer in flight over a
  sliding window — plus per-file progress and an ETA for what is left.
- Re-uploads are handled: when GitHub answers `already_exists` the existing
  asset is deleted and the file is sent again.
- Draft releases work too; `/releases/tags/<tag>` only answers for published
  releases, so the lookup falls back to listing releases.

## GitHub session

The token is saved once in `~/.config/github-release-uploader/config.json`
(mode 0600, directory 0700) together with the repository, tag and worker count,
so nothing has to be typed again after the first launch.

Ways to sign in:

- **Sign in with gh CLI** — imports `gh auth token` (needs `gh auth login` once).
- Paste a fine-grained or classic token and press **Verify token**.
- On first start the app tries the `gh` CLI automatically.

**Sign out** deletes the stored token. **Remember this session** controls whether
the token is written at all.

## Build

```sh
./build.sh                 # regenerates ui_html.h and builds ./github-release-uploader
./github-release-uploader  # GUI
```

Run it headless against a release (used for testing):

```sh
./github-release-uploader --cli --repo owner/name --tag v1.2.0 --workers 8 FILE...
./github-release-uploader --cli --verify      # check the saved token
```

## Package

```sh
cd github-release-uploader && makepkg -si
```

Dependencies: `wxwidgets-gtk3`, `webkit2gtk-4.1`, `curl`, `nlohmann-json`.
