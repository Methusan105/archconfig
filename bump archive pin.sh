#!/usr/bin/env bash
set -Eeuo pipefail

# Moves the Arch Linux Archive pin in the archinstall configuration files to a
# new date. Arch has no stable branch, so "stable" here means: every package
# comes from one dated snapshot of the official repos, and the snapshot is old
# enough to have settled but recent enough to carry security fixes.
#
# Usage:
#   ./bump\ archive\ pin.sh              # newest snapshot at least 14 days old
#   ./bump\ archive\ pin.sh 2026/11/17   # a specific date
#   MIN_AGE_DAYS=30 ./bump\ archive\ pin.sh

CONFIG_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
MIN_AGE_DAYS="${MIN_AGE_DAYS:-14}"

TARGET="${1:-$(date -d "$MIN_AGE_DAYS days ago" +%Y/%m/%d)}"

if [[ ! "$TARGET" =~ ^[0-9]{4}/[0-9]{2}/[0-9]{2}$ ]]; then
    echo "ERROR: '$TARGET' is not a YYYY/MM/DD date."
    exit 1
fi

if ! curl -fsI --max-time 20 \
    "https://archive.archlinux.org/repos/$TARGET/core/os/x86_64/core.db" >/dev/null; then
    echo "ERROR: no snapshot at $TARGET"
    echo "Pick one from https://archive.archlinux.org/repos/"
    exit 1
fi

changed=0

for cfg in "$CONFIG_DIR"/user_configuration*.json; do
    [[ -f "$cfg" ]] || continue

    if grep -q 'archive\.archlinux\.org/repos/' "$cfg"; then
        sed -i \
            "s|https://archive\.archlinux\.org/repos/[0-9]\{4\}/[0-9]\{2\}/[0-9]\{2\}/|https://archive.archlinux.org/repos/$TARGET/|" \
            "$cfg"
        printf 'pinned  %-34s -> %s\n' "$(basename -- "$cfg")" "$TARGET"
        changed=1
    fi
done

if [[ $changed -eq 0 ]]; then
    echo "No archive pin found. These configs use whatever the mirrorlist offers."
    exit 0
fi

cat <<EOF

Snapshot $TARGET is now the package source for the next install.

After bumping the pin on a running system, do the same three steps every time:

  1. sudo pacman -Syu
     Full upgrade only. A pinned core with a live extra is how systems break.

  2. Rebuild the AUR packages - they are prebuilt against a newer Arch:
       yay -S --rebuild --answerclean None \$(pacman -Qm)

  3. Reboot on linux-lts once if the new kernel is suspect, then back to
     linux-zen when you are satisfied. Both are installed.
EOF
