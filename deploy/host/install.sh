#!/bin/sh
# Install Farpoint on the workstation (host side): farpoint-drm and the farpoint-host service.
#   sudo sh deploy/host/install.sh          # install or update; starts the service
#   sudo sh deploy/host/uninstall.sh        # remove everything again
#
# What it installs:
#   farpoint-drm   with DKMS when available (rebuilt automatically for new kernels), else for the
#                  running kernel only under /usr/lib/modules/<kernel>/extra (reinstall after kernel updates)
#   /etc/modprobe.d/farpoint-drm.conf      outputs start disconnected
#   /etc/udev/rules.d/80-farpoint-gpu-awake.rules   AMD GPUs never runtime-suspend (a failed wake-up froze one)
#   /usr/local/bin/farpoint-host
#   /etc/systemd/system/farpoint-host.service (enabled: starts at boot)
#   /etc/systemd/system/farpoint-monitors.service (enabled: the virtual monitors before the login screen)
#   /etc/farpoint/host.conf                 options (kept on update)
#   /usr/local/bin/farpoint-host-setup      then run: firewall (TCP+UDP 47100, SSH from the LAN),
#                                           sshd enabled, Wake-on-LAN armed, pairing code
# On Arch-based systems the package in packaging/arch does all of this (and replaces this install).
set -eu
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
HERE=$ROOT/deploy/host
USER_=${SUDO_USER:-}
as_user() { if [ -n "$USER_" ]; then runuser -u "$USER_" -- "$@"; else "$@"; fi; }

echo "== build (as ${USER_:-root})"
as_user make -s -C "$ROOT/tools" OUT=../build/dev ../build/dev/farpoint-host
VER=0.2.$(as_user git -C "$ROOT" rev-list --count HEAD 2>/dev/null || echo 0)

echo "== farpoint-drm $VER"
install -Dm644 "$HERE/farpoint-drm.conf" /etc/modprobe.d/farpoint-drm.conf
install -Dm644 "$HERE/farpoint-gpu-awake.rules" /etc/udev/rules.d/80-farpoint-gpu-awake.rules
if command -v dkms >/dev/null 2>&1; then
    for v in $(dkms status farpoint-drm 2>/dev/null | sed -n 's|^farpoint-drm/\([^,:]*\).*|\1|p' | sort -u); do
        dkms remove "farpoint-drm/$v" --all >/dev/null 2>&1 || true
    done
    rm -rf /usr/src/farpoint-drm-*
    src=/usr/src/farpoint-drm-$VER
    install -d "$src"
    install -m644 "$ROOT/driver/linux/farpoint_drm.c" "$ROOT/driver/linux/farpoint_drm_uapi.h" \
        "$ROOT/driver/linux/Kbuild" "$src/"
    sed "s/@VERSION@/$VER/" "$HERE/dkms.conf" > "$src/dkms.conf"
    dkms install "farpoint-drm/$VER" -k "$(uname -r)"
    # Every other installed kernel with headers too (a fallback kernel in the boot menu must have it).
    for k in /usr/lib/modules/*/build; do
        k=$(basename "$(dirname "$k")")
        [ "$k" = "$(uname -r)" ] && continue
        dkms install "farpoint-drm/$VER" -k "$k" >/dev/null 2>&1 \
            && echo "   also built for $k" || echo "   WARNING: could not build for kernel $k"
    done
    echo "   DKMS will rebuild it for new kernels"
else
    as_user make -s -C "$ROOT/driver/linux"
    install -Dm644 "$ROOT/build/driver/farpoint_drm.ko" "/usr/lib/modules/$(uname -r)/extra/farpoint_drm.ko"
    depmod -a "$(uname -r)"
    echo "   NOTE: no DKMS here, so this module only fits kernel $(uname -r)."
    echo "         After a kernel update, run this script again (or install dkms: sudo pacman -S dkms)."
fi

echo "== farpoint-host"
if pgrep -x farpoint-host >/dev/null && ! systemctl is-active --quiet farpoint-host.service; then
    echo "   stopping the farpoint-host started by bench/m3-host.sh"
    pkill -INT -x farpoint-host || true
    sleep 2
    rm -f "$ROOT/build/m3/host.pid"
fi
install -Dm755 "$ROOT/build/dev/farpoint-host" /usr/local/bin/farpoint-host
install -Dm644 "$HERE/farpoint-host.service" /etc/systemd/system/farpoint-host.service
install -Dm644 "$HERE/farpoint-monitors.service" /etc/systemd/system/farpoint-monitors.service
[ -f /etc/farpoint/host.conf ] || install -Dm644 "$HERE/host.conf" /etc/farpoint/host.conf

install -Dm755 "$HERE/farpoint-host-setup" /usr/local/bin/farpoint-host-setup
systemctl daemon-reload
systemctl enable farpoint-host.service farpoint-monitors.service >/dev/null
systemctl restart farpoint-host.service
sleep 1
systemctl --no-pager --lines=3 status farpoint-host.service | sed -n '1,3p'

loaded=$(cat /sys/module/farpoint_drm/srcversion 2>/dev/null || true)
installed=$(modinfo -F srcversion farpoint_drm 2>/dev/null || true)
if [ -n "$loaded" ] && [ "$loaded" != "$installed" ]; then
    echo "NOTE: the running farpoint-drm is an older build; the desktop holds it, so the installed one"
    echo "      takes over at the next reboot (the service works with either)."
fi
echo
# Network target: firewall (Farpoint ports, SSH from the LAN), sshd, Wake-on-LAN, driver report, pairing code.
FARPOINT_HOST_BIN=/usr/local/bin/farpoint-host /usr/local/bin/farpoint-host-setup
echo
echo "done. Logs: journalctl -u farpoint-host   Settings: /etc/farpoint/host.conf"
