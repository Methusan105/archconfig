# GitHub Release Download/Uploader

One window for both directions of a GitHub release: download its assets, or
upload new ones. wxWidgets window with an embedded WebKit UI, libcurl for the
transfers.

## Download

- Pick a repository and a release (drafts included), tick the assets you want,
  choose a destination folder and pull them with N parallel HTTP/1.1
  connections (Workers, 1–16).
- Progress shows one combined speed for everything in flight, an ETA for the
  batch, and a bar per asset.
- Files already on disk with the right size are skipped, and an interrupted
  `.part` file resumes with a range request.

## Upload

- Upload a file selection or a whole folder into the release matching a tag.
- Re-uploads are handled: when GitHub answers `already_exists` the existing
  asset is deleted and the file is sent again.
- Draft releases work: `/releases/tags/<tag>` only answers for published
  releases, so the lookup falls back to listing releases.

## GitHub session

The token is saved once in `~/.config/github-release-download-uploader/config.json`
(mode 0600, directory 0700) with the repository, tag, destination and worker
count, so nothing has to be typed again after the first launch. A config from
the older `github-release-uploader` package is read automatically.

Ways to sign in:

- **Sign in with gh CLI** — imports `gh auth token` (needs `gh auth login` once).
- Paste a token and press **Verify token**.
- On first start the app tries the `gh` CLI automatically.

**Sign out** deletes the stored token; **Remember this session** controls whether
the token is written at all.

## Build

The package is built by `build-package.yml` in this repository (`packages/` is
picked up by the workflow). Locally:

```sh
cd packages/github-release-download-uploader
makepkg -si
```

Headless modes used for testing:

```sh
github-release-download-uploader --cli --repo owner/name --tag v1.3.0 --workers 8 FILE...
github-release-download-uploader --cli --download --repo owner/name --tag v1.3.0 --dest DIR
github-release-download-uploader --cli --verify
GHRU_SELFTEST=1 github-release-download-uploader   # page wiring check, exits after reporting
```

Dependencies: `wxwidgets-gtk3`, `webkit2gtk-4.1`, `curl`, `nlohmann-json`.
