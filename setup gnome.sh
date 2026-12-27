#!/usr/bin/env bash

set -Eeuo pipefail

trap '
    echo ""
    echo "====================================="
    echo "ERROR on line $LINENO"
    echo "  command: $BASH_COMMAND"
    echo "====================================="
    stty sane 2>/dev/null || true
    exit 1
' ERR

export MAKEFLAGS="-j$(nproc)"
export GIT_TERMINAL_PROMPT=0

#################################################
# SCRIPT LOCATION
#################################################

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
SCRIPT_PATH="$SCRIPT_DIR/$(basename -- "${BASH_SOURCE[0]}")"

#################################################
# ROOT / USER SETUP
#################################################

if [[ $EUID -ne 0 ]]; then
    echo "=== Root privileges required ==="
    echo "Requesting sudo..."
    echo ""

    exec sudo -E bash "$SCRIPT_PATH" "$@"
fi

if [[ -n "${SUDO_USER:-}" && "${SUDO_USER}" != "root" ]]; then
    REAL_USER="$SUDO_USER"
else
    REAL_USER="$(logname 2>/dev/null || true)"

    if [[ -z "$REAL_USER" || "$REAL_USER" == "root" ]]; then
        REAL_USER="$(id -un 2>/dev/null || true)"
    fi
fi

if [[ -z "$REAL_USER" || "$REAL_USER" == "root" ]]; then
    echo "ERROR: Could not determine the normal user."
    echo "Run this script from your normal user account."
    exit 1
fi

if ! id "$REAL_USER" >/dev/null 2>&1; then
    echo "ERROR: User '$REAL_USER' does not exist."
    exit 1
fi

USER_HOME="$(getent passwd "$REAL_USER" | cut -d: -f6)"

if [[ -z "$USER_HOME" || ! -d "$USER_HOME" ]]; then
    echo "ERROR: Could not determine home directory for $REAL_USER"
    exit 1
fi

cd "$USER_HOME"

USER_ID="$(id -u "$REAL_USER")"
USER_RUNTIME="/run/user/$USER_ID"

# Run gsettings in the real user's session; never abort the whole setup on failure
gset() {
    sudo -u "$REAL_USER" \
        XDG_RUNTIME_DIR="$USER_RUNTIME" \
        DBUS_SESSION_BUS_ADDRESS="unix:path=$USER_RUNTIME/bus" \
        gsettings set "$@" \
        || echo "WARNING: 'gsettings set $*' failed (is the GNOME session running?)"
}

echo "====================================="
echo " Methu Arch Linux GNOME Setup"
echo "====================================="
echo ""
echo "Script:  $SCRIPT_DIR"
echo "User:    $REAL_USER"
echo "Home:    $USER_HOME"
echo ""

#################################################
# CHECK ARCH LINUX
#################################################

if [[ ! -f /etc/arch-release ]]; then
    echo "ERROR: This script is intended for Arch Linux."
    exit 1
fi

#################################################
# CHECK GNOME
#################################################

echo "=== Checking GNOME ==="

if pacman -Q gnome-shell >/dev/null 2>&1; then
    echo "GNOME is installed."
else
    echo "WARNING: GNOME Shell is not currently installed."
    echo ""
    echo "This script is GNOME-compatible, but it does not install the"
    echo "full GNOME desktop automatically."
    echo ""
fi

#################################################
# BASE PACKAGES
#################################################

echo "=== Installing base packages ==="

pacman -Syu --needed --noconfirm \
    git \
    base-devel \
    sudo \
    curl \
    wget \
    python \
    python-pip \
    flatpak \
    pavucontrol \
    ntfs-3g \
    cpupower \
    fastfetch

#################################################
# METHUREPOS
#################################################

echo "=== Configuring MethuRepo ==="

awk '
    /^\[methurepos\]/ { inblock = 1; next }
    inblock && /^\[/ { inblock = 0 }
    !inblock
' /etc/pacman.conf > /etc/pacman.conf.new
mv /etc/pacman.conf.new /etc/pacman.conf

if ! grep -q '^\[methurepos\]' /etc/pacman.conf; then
    cat >> /etc/pacman.conf <<'EOF'

[methurepos]
SigLevel = Optional
Server = https://github.com/methusan105/archconfig/releases/download/mr
EOF
fi

echo "=== Refreshing package databases ==="

pacman -Syu --noconfirm

echo "=== Installing MethuRepo packages ==="

pacman -S --needed --noconfirm \
    argus-lasso-bin \
    archconfig-cli \
    ffmpeg-gui-ver-methu \
    github-release-downloader \
    github-release-uploader \
    qemu-iso-disk-launcher \
    stremio \
    vscodium-bin \
    yay

#################################################
# AUR PACKAGES
#################################################

echo "=== Installing AUR packages ==="

sudo -u "$REAL_USER" yay -S --needed --noconfirm \
    brave-origin-bin \
    warp-cli \
    galaxybudsclient-bin \
    preload

#################################################
# PRELOAD
#################################################

echo "=== Enabling Preload ==="

systemctl enable --now preload.service

#################################################
# IRQBALANCE
#################################################

echo "=== Installing and enabling irqbalance ==="

pacman -S --needed --noconfirm irqbalance

systemctl enable --now irqbalance.service

#################################################
# FLATHUB
#################################################

echo "=== Adding Flathub ==="

flatpak remote-add --if-not-exists \
    flathub \
    https://dl.flathub.org/repo/flathub.flatpakrepo

#################################################
# RAM FLUSH
#################################################

echo "=== Creating RAM flush service ==="

cat > /etc/systemd/system/clear-ram.service <<'EOF'
[Unit]
Description=Flush RAM cache

[Service]
Type=oneshot
ExecStart=/bin/sh -c 'sync && echo 3 > /proc/sys/vm/drop_caches'
EOF

cat > /etc/systemd/system/clear-ram.timer <<'EOF'
[Unit]
Description=Flush RAM cache every 30 minutes

[Timer]
OnCalendar=*:0/30
Persistent=true

[Install]
WantedBy=timers.target
EOF

systemctl daemon-reload
systemctl enable --now clear-ram.timer

#################################################
# ZRAM
#################################################

echo "=== Configuring 16GB ZRAM ==="

pacman -S --needed --noconfirm zram-generator

cat > /etc/systemd/zram-generator.conf <<'EOF'
[zram0]
zram-size = min(ram, 16384)
compression-algorithm = zstd
EOF

systemctl daemon-reload

modprobe zram || true

systemctl restart systemd-zram-setup@zram0.service 2>/dev/null || true

echo ""
echo "=== ZRAM status ==="
zramctl || true
echo ""

#################################################
# UNDERVOLT
#################################################

echo "=== Installing undervolt ==="

python3 -m venv /opt/undervolt
/opt/undervolt/bin/pip install --quiet --upgrade pip undervolt

UNDERVOLT=/opt/undervolt/bin/undervolt

if [[ -x "$UNDERVOLT" ]]; then
    echo "undervolt found at: $UNDERVOLT"

    cat > /etc/systemd/system/undervolt.service <<EOF
[Unit]
Description=Apply undervolt settings
ConditionPathExists=$UNDERVOLT

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=$UNDERVOLT --turbo 1

[Install]
WantedBy=multi-user.target
EOF

    systemctl daemon-reload
    systemctl enable undervolt.service
    systemctl start undervolt.service || true
else
    echo "WARNING: undervolt command was not found."
fi

#################################################
# AUDIO / BLUETOOTH
#################################################

echo "=== Configuring PipeWire + Bluetooth for GNOME ==="

pacman -Rns --noconfirm \
    pulseaudio \
    pulseaudio-bluetooth \
    2>/dev/null || true

pacman -S --needed --noconfirm \
    pipewire \
    pipewire-pulse \
    pipewire-alsa \
    wireplumber \
    bluez \
    bluez-utils \
    pavucontrol

systemctl enable --now bluetooth.service

#################################################
# WIREPLUMBER BLUETOOTH CODECS
#################################################

echo "=== Configuring WirePlumber Bluetooth codecs ==="

WIREPLUMBER_DIR="$USER_HOME/.config/wireplumber/wireplumber.conf.d"

sudo -u "$REAL_USER" mkdir -p "$WIREPLUMBER_DIR"

cat > "$WIREPLUMBER_DIR/50-bluetooth.conf" <<'EOF'
monitor.bluez.properties = {
    bluez5.enable-sbc-xq = true
    bluez5.codecs = [ sbc_xq sbc aac ]
}
EOF

chown -R "$REAL_USER:" \
    "$USER_HOME/.config/wireplumber"

#################################################
# GNOME USER AUDIO SERVICES
#################################################

echo "=== Restarting user PipeWire services ==="

if [[ -d "$USER_RUNTIME" ]]; then
    sudo -u "$REAL_USER" \
        XDG_RUNTIME_DIR="$USER_RUNTIME" \
        DBUS_SESSION_BUS_ADDRESS="unix:path=$USER_RUNTIME/bus" \
        systemctl --user daemon-reload \
        2>/dev/null || true

    sudo -u "$REAL_USER" \
        XDG_RUNTIME_DIR="$USER_RUNTIME" \
        DBUS_SESSION_BUS_ADDRESS="unix:path=$USER_RUNTIME/bus" \
        systemctl --user restart pipewire \
        pipewire-pulse \
        wireplumber \
        2>/dev/null || true
else
    echo "WARNING: User runtime directory does not exist."
fi

#################################################
# INTEL VIDEO
#################################################

echo "=== Installing Intel video acceleration ==="

pacman -R --noconfirm \
    xf86-video-intel \
    2>/dev/null || true

pacman -S --needed --noconfirm \
    intel-media-driver \
    libva-utils \
    intel-gpu-tools

#################################################
# GRUB DEEP SLEEP FIX & CONFIG
#################################################

echo "=== Configuring GRUB ==="

if [[ ! -f /etc/default/grub ]]; then
    echo "ERROR: /etc/default/grub not found."
    exit 1
fi

GRUB_CMDLINE="systemd.show_status=true mem_sleep_default=deep acpi_osi=Linux pcie_aspm=off"

if grep -q '^GRUB_CMDLINE_LINUX_DEFAULT=' /etc/default/grub; then
    sed -i "s|^GRUB_CMDLINE_LINUX_DEFAULT=.*|GRUB_CMDLINE_LINUX_DEFAULT=\"$GRUB_CMDLINE\"|" /etc/default/grub
else
    echo "GRUB_CMDLINE_LINUX_DEFAULT=\"$GRUB_CMDLINE\"" >> /etc/default/grub
fi

# linux-zen is the kernel to boot. 10_linux reverse-sorts kernel names, so zen
# already wins today, but adding any kernel that sorts after it (linux-xanmod,
# linux-tkg) would silently take over the default entry. GRUB_TOP_LEVEL pins it:
# 10_linux moves that image to the top of the menu, so GRUB_DEFAULT=0 is zen.
# linux-lts stays installed and selectable as the fallback.
if grep -q '^GRUB_TOP_LEVEL=' /etc/default/grub; then
    sed -i 's|^GRUB_TOP_LEVEL=.*|GRUB_TOP_LEVEL="/boot/vmlinuz-linux-zen"|' /etc/default/grub
else
    echo 'GRUB_TOP_LEVEL="/boot/vmlinuz-linux-zen"' >> /etc/default/grub
fi

echo "=== Installing GRUB + os-prober ==="
pacman -S --needed --noconfirm grub os-prober

echo "=== Enabling os-prober ==="
if grep -q '^GRUB_DISABLE_OS_PROBER=' /etc/default/grub; then
    sed -i 's/^GRUB_DISABLE_OS_PROBER=.*/GRUB_DISABLE_OS_PROBER=false/' /etc/default/grub
else
    echo 'GRUB_DISABLE_OS_PROBER=false' >> /etc/default/grub
fi

echo "=== Installing hacker GRUB theme ==="
THEME_SRC="$SCRIPT_DIR/grub-theme-hacker"
THEME_DST="/boot/grub/themes/hacker"
if [[ -f "$THEME_SRC/theme.txt" ]]; then
    mkdir -p "$THEME_DST"
    cp -r "$THEME_SRC"/. "$THEME_DST"/
    if grep -q '^GRUB_THEME=' /etc/default/grub; then
        sed -i 's|^GRUB_THEME=.*|GRUB_THEME="/boot/grub/themes/hacker/theme.txt"|' /etc/default/grub
    elif grep -q '^#GRUB_THEME=' /etc/default/grub; then
        sed -i 's|^#GRUB_THEME=.*|GRUB_THEME="/boot/grub/themes/hacker/theme.txt"|' /etc/default/grub
    else
        echo 'GRUB_THEME="/boot/grub/themes/hacker/theme.txt"' >> /etc/default/grub
    fi
else
    echo "WARNING: GRUB theme assets not found at $THEME_SRC"
fi

echo "=== Detecting EFI partition ==="
if mountpoint -q /efi; then
    EFI_DIR="/efi"
elif mountpoint -q /boot/efi; then
    EFI_DIR="/boot/efi"
else
    echo "ERROR: EFI partition is not mounted."
    exit 1
fi

echo "=== Installing GRUB ==="
grub-install \
    --target=x86_64-efi \
    --efi-directory="$EFI_DIR" \
    --bootloader-id=ArchGRUB \
    --recheck

#################################################
# ARCH ISO + WINDOWS INSTALLER CUSTOM GRUB
#################################################

echo "=== Configuring custom GRUB entries ==="
CUSTOM_FILE="/etc/grub.d/40_custom"
touch "$CUSTOM_FILE"

sed -i '/menuentry "Arch Linux Installer ISO"/,/^}/d' "$CUSTOM_FILE"
sed -i '/menuentry "Windows Installer"/,/^}/d' "$CUSTOM_FILE"

# Both entries point at filesystem UUIDs instead of a hardcoded hd0,gpt7, so
# they keep working after a re-partition. Show this machine's layout with:
#   lsblk -o NAME,SIZE,FSTYPE,UUID,LABEL
#
#   ISO_UUID       filesystem that holds archlinux-x86_64.iso at its root.
#                  Nothing sensible to guess here - set it or the entry is skipped.
#   WIN_ESP_UUID   the *Windows* ESP. This laptop has two vfat partitions, so it
#                  is auto-detected as the only vfat that is not Arch's own ESP
#                  (the one mounted at $EFI_DIR); override it if that guess is wrong.
#
# A value that cannot be resolved skips its entry with a warning rather than
# writing a menu entry that fails at boot.
ISO_UUID="${ISO_UUID:-}"
WIN_ESP_UUID="${WIN_ESP_UUID:-}"

ARCH_ESP_UUID="$(blkid -s UUID -o value "$(findmnt -no SOURCE "$EFI_DIR")" 2>/dev/null || true)"

if [[ -z "$WIN_ESP_UUID" ]]; then
    mapfile -t NON_ARCH_ESP < <(lsblk -rno NAME,FSTYPE,UUID | awk -v arch="$ARCH_ESP_UUID" '$2 == "vfat" && $3 != arch && $3 != "" { print $3 }')
    if [[ ${#NON_ARCH_ESP[@]} -eq 1 ]]; then
        WIN_ESP_UUID="${NON_ARCH_ESP[0]}"
    fi
fi

if [[ -n "$ISO_UUID" ]]; then
    cat >> "$CUSTOM_FILE" <<'EOF'
menuentry "Arch Linux Installer ISO" --id arch-installer {
    set iso_uuid="__ISO_UUID__"
    set iso_path="/archlinux-x86_64.iso"
    search --no-floppy --fs-uuid --set=root $iso_uuid
    loopback loop ($root)$iso_path
    linux (loop)/arch/boot/x86_64/vmlinuz-linux img_dev=/dev/disk/by-uuid/$iso_uuid img_loop=$iso_path
    initrd (loop)/arch/boot/x86_64/initramfs-linux.img
}
EOF
    sed -i "s|__ISO_UUID__|$ISO_UUID|g" "$CUSTOM_FILE"
else
    echo "WARNING: ISO_UUID is unset; skipping the Arch installer ISO entry."
fi

if [[ -n "$WIN_ESP_UUID" ]]; then
    cat >> "$CUSTOM_FILE" <<'EOF'
menuentry "Windows Installer" {
    insmod part_gpt
    insmod fat
    search --no-floppy --fs-uuid --set=root __WIN_ESP_UUID__
    chainloader /efi/boot/bootx64.efi
}
EOF
    sed -i "s|__WIN_ESP_UUID__|$WIN_ESP_UUID|g" "$CUSTOM_FILE"
else
    echo "WARNING: could not pick a Windows ESP; skipping the Windows installer entry."
fi

chmod +x "$CUSTOM_FILE"

echo "=== Generating GRUB configuration ==="
grub-mkconfig -o /boot/grub/grub.cfg

#################################################
# FISH ALIASES
#################################################

echo "=== Configuring fish aliases ==="
write_fish_config() {
    local target_rc="$1"

    mkdir -p "$(dirname -- "$target_rc")"
    touch "$target_rc"

    if grep -q '# Methu Windows shortcuts' "$target_rc"; then
        return 0
    fi

    cat >> "$target_rc" <<'EOF'

#
# ~/.config/fish/config.fish
# # Methu Windows shortcuts

# Standard Aliases (Fish built-in alias wrapper)
alias ls 'ls --color=auto'
alias grep 'grep --color=auto'

# Simple Shortcuts / Functions
alias cleaninstall 'sudo grub-reboot arch-installer && reboot'
function mountwin
    set -l dev (lsblk -rno NAME,FSTYPE | awk '$2 == "ntfs" { print "/dev/" $1; exit }')
    if test -z "$dev"
        echo "No NTFS partition found."
        return 1
    end
    sudo mkdir -p /run/media/$USER/Windows
    sudo ntfs-3g $dev /run/media/$USER/Windows
end
alias enable_warp-svc 'sudo systemctl unmask warp-svc && sudo systemctl start warp-svc'
alias disable_warp-svc 'sudo systemctl stop warp-svc && sudo systemctl mask warp-svc'
alias cpu-cool 'sudo cpupower frequency-set -u 800MHz'
alias cpu-normal 'sudo cpupower frequency-set -u 1600MHz'

# Complex Functions
function bootwin
    sudo grub-reboot (grep -i "menuentry.*Windows Boot Manager" /boot/grub/grub.cfg | sed -n 's/.*menuentry '\''\([^\']*\).*/\1/p' | head -n1)
    sudo reboot
end

function disablecores
    for cpu in (seq 4 7)
        echo 0 | sudo tee /sys/devices/system/cpu/cpu$cpu/online >/dev/null
    end
end

function enablecores
    for cpu in (seq 4 7)
        echo 1 | sudo tee /sys/devices/system/cpu/cpu$cpu/online >/dev/null
    end
end

function fixefi
    read -l -p "echo -n 'Enter partition (e.g. nvme0n1p1 or /dev/nvme0n1p1): '" dev
    set dev "/dev/"(string replace -r '^/dev/' '' $dev)
    if test -b $dev
        if not command -v fsck.fat >/dev/null
            sudo pacman -S --needed dosfstools
        end
        sudo umount $dev 2>/dev/null
        sudo fsck.fat -r -w $dev && sudo fsck.fat -v $dev
    else
        echo "Error: Block device $dev not found."
    end
end

# Interactive-only configurations (like fastfetch)
if status is-interactive
    if command -v fastfetch >/dev/null
        fastfetch
    end
end
EOF
}

write_fish_config /root/.config/fish/config.fish
write_fish_config "$USER_HOME/.config/fish/config.fish"
chown -R "$REAL_USER:" "$USER_HOME/.config/fish"

#################################################
# GNOME / USER DIRECTORIES
#################################################

echo "=== Configuring GNOME-friendly user directories ==="
sudo -u "$REAL_USER" mkdir -p "$USER_HOME/.config" "$USER_HOME/.local/share"

#################################################
# APPLE SAN FRANCISCO FONTS SETUP
#################################################
echo "=== Installing Apple San Francisco Fonts ==="

FONT_DIR="/usr/share/fonts/apple-fonts"
mkdir -p "$FONT_DIR"

echo "Cloning and installing SF Pro..."
rm -rf /tmp/SF-Pro
git clone --depth=1 https://github.com/sahibjotsaggu/San-Francisco-Pro-Fonts /tmp/SF-Pro
cp -r /tmp/SF-Pro/*.otf /tmp/SF-Pro/*.ttf "$FONT_DIR/" 2>/dev/null || true
rm -rf /tmp/SF-Pro

echo "Cloning and installing SF Mono..."
rm -rf /tmp/SF-Mono
git clone --depth=1 https://github.com/shaunsingh/SFMono-Nerd-Font-Ligaturized /tmp/SF-Mono
cp -r /tmp/SF-Mono/*.otf "$FONT_DIR/" 2>/dev/null || true
rm -rf /tmp/SF-Mono

chmod 644 "$FONT_DIR"/*
fc-cache -f -v

if [[ -d "$USER_RUNTIME" ]]; then
    echo "Activating fonts and disabling animations for $REAL_USER..."

    gset org.gnome.desktop.interface enable-animations false
    gset org.gnome.desktop.interface font-name 'SF Pro Display 11'
    gset org.gnome.desktop.interface document-font-name 'SF Pro Text 11'
    # Family name of the shaunsingh SF Mono build is "Liga SFMono Nerd Font"
    gset org.gnome.desktop.interface monospace-font-name 'Liga SFMono Nerd Font 11'
else
    echo "WARNING: User runtime directory does not exist; skipping gsettings."
fi

#################################################
# MACTAHOE GTK THEME SETUP
#################################################
echo "=== Installing MacTahoe GTK Theme build dependencies ==="
# NOTE: this installs the tooling the theme's own installer needs, not the
# theme. Install the theme itself from its release, then select it in
# GNOME Tweaks - the shell part also needs the "User Themes" extension below.

# Installer deps (sassc, glib-compile-resources, xmllint) + optional asset tools.
# gnome-shell-extensions provides the "User Themes" extension, which is required
# for the GNOME Shell part of the theme to load at all.
pacman -S --needed --noconfirm \
    sassc \
    glib2 \
    libxml2 \
    imagemagick \
    dialog \
    optipng \
    inkscape \
    gnome-shell-extensions

#################################################
# GNOME DEBLOAT
#################################################

echo "=== Removing unwanted GNOME applications ==="

DEBLOAT_LIST=(
    epiphany
    gnome-weather
    simple-scan
    snapshot
    loupe
    papers
    gnome-calculator
    malcontent
    orca
    rygel
    gnome-connections
)

for pkg in "${DEBLOAT_LIST[@]}"; do
    if pacman -Qq "$pkg" >/dev/null 2>&1; then
        echo "Removing: $pkg"
        pacman -Rsn --noconfirm "$pkg" \
            || echo "WARNING: could not remove $pkg (required by another package) - skipping."
    fi
done

mapfile -t ORPHANS < <(pacman -Qdtq || true)
if [[ ${#ORPHANS[@]} -gt 0 ]]; then
    echo "Cleaning up orphaned dependencies: ${ORPHANS[*]}"
    pacman -Rns --noconfirm "${ORPHANS[@]}" || echo "WARNING: orphan cleanup failed."
fi

#################################################
# CLEANUP
#################################################

echo "=== Cleaning temporary files ==="
# Keep the installed version plus one previous of every package instead of
# wiping the cache, so a bad update can be reverted offline with
#   pacman -U /var/cache/pacman/pkg/<package>-<old-version>-x86_64.pkg.tar.zst
paccache -rk2 || true
flatpak uninstall --unused -y || true

#################################################
# GNOME POWER MODES + SSD TRIM
#################################################

echo "=== Enabling GNOME power profiles and SSD trim ==="

pacman -S --needed --noconfirm power-profiles-daemon

systemctl enable --now power-profiles-daemon.service
systemctl enable --now fstrim.timer

#################################################
# FINAL SYSTEM UPDATE
#################################################

echo "=== Final system update ==="
pacman -Syu --noconfirm

#################################################
# FINISH
#################################################

stty sane 2>/dev/null || true
echo ""
echo "====================================="
echo "       METHU GNOME SETUP COMPLETE"
echo "====================================="
echo ""
echo "A reboot is recommended."
echo ""
echo "====================================="
