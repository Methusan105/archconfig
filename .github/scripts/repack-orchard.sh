#!/usr/bin/env bash
set -Eeuo pipefail

# Repacks an Orchard build so it runs on a system that is pinned to an Arch
# Linux Archive snapshot.
#
# A pinned system has whatever the official repositories held on one date, so a
# binary built today can ask for a Qt, an ffmpeg or an OpenSSL that the snapshot
# never carried: it refuses to install on the version bounds, or installs and
# dies on a missing symbol. This makes the package carry exactly that stack -
# Qt and its plugins and QML modules, the media and codec libraries Qt
# Multimedia loads, ICU and OpenSSL - all taken from one snapshot so they agree
# with each other. Everything tied to the running system (glibc, glib/GTK/
# WebKit, X11 and Wayland, the GL drivers, dbus, systemd, curl) stays a
# dependency, because that is what the system and the snapshot share.
#
# usage:
#   repack-orchard.sh <package.pkg.tar.zst> --snapshot YYYY/MM/DD [--out DIR] [--force]

usage() {
    echo "usage: $0 <package.pkg.tar.zst> --snapshot YYYY/MM/DD [--bundle full|media] [--pkgrel-suffix N] [--out DIR] [--force]" >&2
    exit 2
}

pkg=''
snapshot=''
out='.'
force=0
bundle=full
suffix=1

while [ $# -gt 0 ]; do
    case $1 in
        --snapshot) snapshot=$2; shift 2 ;;
        --out) out=$2; shift 2 ;;
        --bundle) bundle=$2; shift 2 ;;
        --pkgrel-suffix) suffix=$2; shift 2 ;;
        --force) force=1; shift ;;
        -h|--help) usage ;;
        *) pkg=$1; shift ;;
    esac
done

[ -n "$pkg" ] || usage
[ -f "$pkg" ] || { echo "error: no such package: $pkg" >&2; exit 1; }
case $bundle in
    full|media) ;;
    *) echo "error: --bundle wants 'full' (Qt + media) or 'media' (media only, Qt from the system)" >&2; exit 2 ;;
esac
[[ $snapshot =~ ^[0-9]{4}/[0-9]{2}/[0-9]{2}$ ]] || { echo "error: --snapshot wants YYYY/MM/DD" >&2; exit 2; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir -p "$work/db" "$work/cache" "$work/roots" "$work/bundle/lib" "$work/pkg" "$out"

# The package is built from inside the unpacked tree, so the output directory
# has to be absolute before that cd.
out=$(cd "$out" && pwd)

echo "== unpacking $(basename "$pkg")"
bsdtar -xf "$pkg" -C "$work/pkg"

# Repacking a repack would bundle the bundle. The upstream build is the input.
if [ -d "$work/pkg/opt/orchard/lib" ] && [ "$force" -eq 0 ]; then
    echo "error: $(basename "$pkg") already carries a bundled stack" >&2
    echo "       pass the upstream build, or --force to repack it again" >&2
    exit 1
fi

# The 2.x builds shipped /opt/orchard/orchard; 3.0.0 ships an updater under
# /opt/orchard-updater/ that downloads and starts the player itself. Either way
# the launcher is the one place the environment is set, and the updater passes
# it on to the child it starts, so the bundled stack reaches the binary that
# actually loads Qt.
main_bin=''
if [ -x "$work/pkg/opt/orchard/orchard" ]; then
    main_bin=/opt/orchard/orchard
else
    first=$(find "$work/pkg/opt" -maxdepth 2 -type f -perm -u+x -print -quit 2>/dev/null || true)
    if [ -n "$first" ]; then
        main_bin=/${first#"$work/pkg"/}
    fi
fi
if [ -z "$main_bin" ]; then
    echo "error: no executable found under /opt to point the launcher at" >&2
    exit 1
fi
echo "== launcher will exec $main_bin"

# ---------------------------------------------------------------- snapshot db

echo "== pinning pacman to the $snapshot snapshot"
cat > "$work/pacman.conf" <<EOF
[options]
Architecture = x86_64
DBPath = $work/db
CacheDir = $work/cache
SigLevel = Optional TrustAll

[core]
Server = https://archive.archlinux.org/repos/$snapshot/core/os/x86_64

[extra]
Server = https://archive.archlinux.org/repos/$snapshot/extra/os/x86_64
EOF

# The archive is generous but not always quick; one slow request should not fail
# a build.
retry() {
    local attempt=1
    until "$@"; do
        if [ "$attempt" -ge 5 ]; then
            echo "error: gave up after $attempt attempts: $*" >&2
            return 1
        fi
        attempt=$((attempt + 1))
        sleep 15
    done
}

# One package at a time, by URL. pacman -Sw would also fetch the whole
# dependency tree of every package asked for, and none of it is used here.
fetch_pkg() {
    local name=$1 url file
    url=$(pacman --config "$work/pacman.conf" -Sp --nodeps --print-format '%n %l' "$name" 2>/dev/null \
        | awk -v n="$name" '$1 == n {print $2; exit}' || true)
    if [ -z "$url" ]; then
        echo "error: '$name' is not in the $snapshot snapshot" >&2
        return 1
    fi
    file="$work/cache/$(basename "$url")"
    if [ -f "$file" ]; then
        return 0
    fi
    retry curl -fsSL --retry 3 --max-time 900 -o "$file.part" "$url"
    mv -f "$file.part" "$file"
}

retry pacman --config "$work/pacman.conf" -Sy --noconfirm --disable-download-timeout > /dev/null
retry pacman --config "$work/pacman.conf" -Fy --noconfirm --disable-download-timeout > /dev/null

# ------------------------------------------------------------- bundled stack

# The stack that has to travel with the package: it moves fast, changes soname
# or ABI between snapshots, and is self-contained enough to carry.
if [ "$bundle" = media ]; then
    # Qt stays the system's - the player declares qt6-*>=6.12 the way the git
    # builds did, and only the media/crypto stack the pin cannot provide is
    # carried.
    ROOTS=(ffmpeg openssl)
else
    ROOTS=(qt6-base qt6-svg qt6-declarative qt6-multimedia qt6-multimedia-ffmpeg qt6-websockets ffmpeg openssl icu)
fi

# Anything the running system must own. glibc and the dynamic loader first: a
# package that ships its own libc breaks every process it starts. Then the
# desktop stack, which has to agree with the GTK/WebKit the system runs, the
# X11/Wayland and driver libraries, and the leaf libraries whose ABI never
# moves, which the system already has.
SYSTEM_LIBS='^lib(c|m|dl|rt|pthread|resolv|util|anl)\.so|^ld-linux|^libnss_'
SYSTEM_LIBS+='|^lib(GL|EGL|GLX|GLdispatch|OpenGL|glapi|OSMesa|drm|gbm|vulkan|va|vdpau)\.so'
SYSTEM_LIBS+='|^lib(glib|gio|gobject|gmodule)-2\.0'
SYSTEM_LIBS+='|^lib(gtk-3|webkit2gtk|javascriptcoregtk|soup-3\.0|secret|json-glib|proxy)'
SYSTEM_LIBS+='|^lib(dbus-1|systemd|udev|mount|blkid|selinux|lz4|cap|gcrypt|gpg-error)'
SYSTEM_LIBS+='|^lib(z|zstd|bz2|lzma|psl|idn2|unistring|nghttp2|nghttp3|ngtcp2|ssh2|curl|brotli|gssapi|krb5|k5crypto|com_err|keyutils|b2|ffi|uring|gomp|atomic|stdc\+\+|gcc_s|asound|pulse|sqlite3)\.so'
SYSTEM_LIBS+='|^lib(X11|xcb|Xau|Xdmcp|xkbcommon|fontconfig|freetype|harfbuzz|graphite2|expat|png|jpeg|tiff|webp|xml2|fribidi|ICE|SM|wayland)'

is_system_lib() {
    printf '%s' "$1" | grep -Eq "$SYSTEM_LIBS"
}

echo "== fetching the bundled stack from the snapshot"
for root in "${ROOTS[@]}"; do
    fetch_pkg "$root"
done
for f in "$work"/cache/*.pkg.tar.zst; do
    bsdtar -xf "$f" -C "$work/roots"
done

# ------------------------------------------------------------ resolve closure

# Every soname the package and the bundled stack need is looked up in the
# snapshot, so a codec library ffmpeg pulls in comes along even though nobody
# listed it.
declare -A provider=()
queue=()

collect_needed() {
    readelf -d "$1" 2>/dev/null \
        | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p'
}

# Prints "<path> is owned by <repo>/<package> <version>" for a soname.
owner_of() {
    local line
    line=$(pacman --config "$work/pacman.conf" -F "usr/lib/$1" 2>/dev/null | head -1 || true)
    if [ -z "$line" ]; then
        line=$(pacman --config "$work/pacman.conf" -F "$1" 2>/dev/null | head -1 || true)
    fi
    printf '%s' "$line"
}

while IFS= read -r elf; do
    while IFS= read -r so; do
        [ -n "$so" ] || continue
        [ -n "${provider[$so]+x}" ] && continue
        if is_system_lib "$so"; then
            provider[$so]='system'
            continue
        fi

        line=$(owner_of "$so")
        if [ -z "$line" ]; then
            # Shipped by the package itself (libwebgpu_dawn.so and friends) or
            # not in the snapshot at all.
            provider[$so]='absent'
            continue
        fi

        path=${line%% is owned by *}
        owner=${line##* is owned by }
        owner=${owner%% *}

        # Qt plugin and QML module libraries travel inside the trees copied
        # below; they do not belong in the flat library directory.
        if printf '%s' "$path" | grep -q '^usr/lib/qt6/'; then
            provider[$so]='absent'
            continue
        fi

        provider[$so]=$owner
        queue+=("$owner")
    done < <(collect_needed "$elf")
done < <(find "$work/pkg/opt" "$work/pkg/usr/bin" "$work/roots/usr/lib" -type f \
    \( -name '*.so' -o -name '*.so.*' -o -perm -u+x \) 2>/dev/null)

# The providers resolved above are downloaded once each and searched for the
# soname that asked for them.
mapfile -t wanted < <(printf '%s\n' "${queue[@]}" | sort -u)
echo "== snapshot packages the closure needs: ${#wanted[@]}"
for owner in "${wanted[@]}"; do
    fetch_pkg "${owner#*/}"
done

rm -rf "$work/providers"
mkdir -p "$work/providers"
for f in "$work"/cache/*.pkg.tar.zst; do
    bsdtar -xf "$f" -C "$work/providers"
done

# A soname is nearly always a symlink to the real file; the content is copied
# under the soname, which is what the loader looks for.
bundled=0
skipped=0
for so in "${!provider[@]}"; do
    case ${provider[$so]} in
        system|absent) continue ;;
    esac
    src=$(find "$work/roots" "$work/providers" -name "$so" -print -quit 2>/dev/null || true)
    if [ -z "$src" ]; then
        echo "   not in ${provider[$so]}: $so"
        skipped=$((skipped + 1))
        continue
    fi
    cp -f "$(readlink -f "$src")" "$work/bundle/lib/$so"
    bundled=$((bundled + 1))
done
echo "== libraries bundled: $bundled (unresolved: $skipped)"

# ------------------------------------------------------------------- Qt extras

# Qt finds its plugins and QML modules through environment paths, so the trees
# come along whole - a missing platform or multimedia plugin is a blank window.
if [ "$bundle" = full ]; then
    mkdir -p "$work/pkg/opt/orchard/qt6"
    for dir in plugins qml; do
        if [ -d "$work/roots/usr/lib/qt6/$dir" ]; then
            cp -a "$work/roots/usr/lib/qt6/$dir" "$work/pkg/opt/orchard/qt6/"
        fi
    done
fi

install -d "$work/pkg/opt/orchard/lib"
cp -af "$work/bundle/lib/." "$work/pkg/opt/orchard/lib/"

# -------------------------------------------------------------------- launcher

# The loader path has to reach the bundled stack, and Qt has to be told where
# its plugins and QML modules went.
cat > "$work/pkg/usr/bin/orchard" <<LAUNCHER
#!/bin/sh
export ORCHARD_PACKAGE_MANAGED=1
export LD_LIBRARY_PATH="/opt/orchard/lib:/opt/orchard\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
exec $main_bin "\$@"
LAUNCHER
if [ "$bundle" = full ]; then
    cat > "$work/pkg/usr/bin/orchard" <<LAUNCHER
#!/bin/sh
export ORCHARD_PACKAGE_MANAGED=1
export LD_LIBRARY_PATH="/opt/orchard/lib:/opt/orchard\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
export QT_PLUGIN_PATH="/opt/orchard/qt6/plugins\${QT_PLUGIN_PATH:+:\$QT_PLUGIN_PATH}"
export QML2_IMPORT_PATH="/opt/orchard/qt6/qml\${QML2_IMPORT_PATH:+:\$QML2_IMPORT_PATH}"
exec $main_bin "\$@"
LAUNCHER
fi
chmod 755 "$work/pkg/usr/bin/orchard"

# ------------------------------------------------------------------- metadata

# Only what the system provides is a dependency now; the stack that used to be
# demanded at a version the snapshot cannot offer travels inside the package.
if [ "$bundle" = media ]; then
    system_deps=(glibc gcc-libs 'qt6-base>=6.12' 'qt6-declarative>=6.12' 'qt6-multimedia>=6.12'
        qt6-multimedia-ffmpeg qt6-websockets qt6-svg libsecret webkit2gtk-4.1 ffmpeg hicolor-icon-theme)
    desc_suffix='carries its own media and crypto stack'
else
    system_deps=(glibc gcc-libs libsecret webkit2gtk-4.1 hicolor-icon-theme)
    desc_suffix='carries its own Qt, media and crypto stack'
fi

python3 - "$work/pkg/.PKGINFO" "$suffix" "$desc_suffix" "${system_deps[@]}" <<'PYINFO'
import sys

path, suffix, desc_suffix, *deps = sys.argv[1:]
lines = open(path).read().splitlines()
out = [l for l in lines if not l.startswith(('depend =', 'pkgdesc ='))]
for i, line in enumerate(out):
    if line.startswith('pkgver = '):
        base, _, rel = line.split(' = ', 1)[1].rpartition('-')
        out[i] = f'pkgver = {base}-{rel}.{suffix}'
        break
out.append(f'pkgdesc = Music player for YouTube Music and Apple Music ({desc_suffix})')
for dep in deps:
    out.append(f'depend = {dep}')
open(path, 'w').write('\n'.join(out) + '\n')
PYINFO

# ---------------------------------------------------------------------- repack

field() {
    python3 - "$1" "$2" <<'PYFIELD'
import sys
key, path = sys.argv[1], sys.argv[2]
print([l.split(' = ', 1)[1] for l in open(path) if l.startswith(key + ' = ')][0])
PYFIELD
}

name=$(field pkgname "$work/pkg/.PKGINFO")
version=$(field pkgver "$work/pkg/.PKGINFO")
arch=$(field arch "$work/pkg/.PKGINFO")
target="$out/$name-$version-$arch.pkg.tar.zst"

echo "== repacking as $name-$version"
(
    cd "$work/pkg"
    export LANG=C
    if [ -d etc ]; then
        top=(.PKGINFO .BUILDINFO opt usr etc)
    else
        top=(.PKGINFO .BUILDINFO opt usr)
    fi
    bsdtar -czf .MTREE --format=mtree \
        --options='!all,use-set,type,uid,gid,mode,time,size,md5,sha256,link' "${top[@]}"
    bsdtar -cf - "${top[@]}" .MTREE | zstd -c -z -q -T0 > "$target"
)

# --------------------------------------------------------------------- verify

# The build container does not install the desktop stack, so ldd cannot resolve
# the libraries this package deliberately leaves to the system. What has to hold
# is that nothing *except* those is missing, and that Qt comes from the bundle.
echo "== checking that the payload finds everything it carries"
missing=0
while IFS= read -r elf; do
    [ -n "$elf" ] || continue
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        so=${line%% =>*}
        so=$(printf '%s' "$so" | tr -d '[:space:]')
        so=${so#*:}
        if is_system_lib "$so"; then
            continue
        fi
        echo "   $elf needs $so, which the package does not carry"
        missing=$((missing + 1))
    done < <(LD_LIBRARY_PATH="$work/pkg/opt/orchard/lib:$work/pkg/opt/orchard" \
        ldd "$elf" 2>/dev/null | grep 'not found' || true)
# Only the package's own programs are checked. The bundled libraries may link
# what the system provides (GTK, cairo, X11) and the build container has none
# of that installed, so checking them here would only report the container's
# emptiness.
done < <(find "$work/pkg/opt" -type f -not -path "$work/pkg/opt/orchard/*" \
    \( -name '*.so' -o -name '*.so.*' -o -perm -u+x \))

qt_from=$(LD_LIBRARY_PATH="$work/pkg/opt/orchard/lib:$work/pkg/opt/orchard" \
    ldd "$work/pkg$main_bin" | awk '/libQt6Core\.so/ {print $3}' || true)
# 3.0.0's launcher is an updater that does not link Qt itself; the player it
# starts does, and inherits the loader path. For that layout the presence of the
# bundled Qt is what can be checked here.
if [ -z "$qt_from" ] && [ -f "$work/pkg/opt/orchard/lib/libQt6Core.so.6" ]; then
    qt_from="bundled:$work/pkg/opt/orchard/lib/libQt6Core.so.6"
fi
echo "== libQt6Core resolves to: ${qt_from:-unknown}"
echo "== dependencies: ${system_deps[*]}"
echo "== wrote $target ($(du -h "$target" | cut -f1))"

if [ "$missing" -gt 0 ]; then
    echo "error: $missing librar(ies) the package is meant to carry are missing" >&2
    exit 1
fi
if [ "$bundle" = full ]; then
    case $qt_from in
        "$work/pkg/opt/orchard/lib/"*|bundled:"$work/pkg/opt/orchard/lib/"*) ;;
        *) echo "error: Qt does not resolve out of the bundled stack" >&2; exit 1 ;;
    esac
fi
echo "== done"
