#!/bin/sh
# Remove Farpoint from the workstation: the service, the binary, farpoint-drm and its settings.
#   sudo sh deploy/host/uninstall.sh [--keep-config]
# A loaded farpoint-drm stays loaded until the desktop lets go of it (normally: until reboot).
set -eu
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
systemctl disable --now farpoint-host.service farpoint-monitors.service 2>/dev/null || true
# The virtual monitors it keeps between sessions: disconnected before the binary goes.
[ -x /usr/local/bin/farpoint-host ] && /usr/local/bin/farpoint-host --release-monitors || true
rm -f /etc/systemd/system/farpoint-host.service /etc/systemd/system/farpoint-monitors.service /usr/local/bin/farpoint-host
systemctl daemon-reload
if command -v dkms >/dev/null 2>&1; then
    for v in $(dkms status farpoint-drm 2>/dev/null | sed -n 's|^farpoint-drm/\([^,:]*\).*|\1|p' | sort -u); do
        dkms remove "farpoint-drm/$v" --all || true
    done
fi
rm -rf /usr/src/farpoint-drm-*
for k in /usr/lib/modules/*; do
    [ -f "$k/extra/farpoint_drm.ko" ] && rm -f "$k/extra/farpoint_drm.ko" && depmod -a "${k##*/}"
done
rm -f /etc/modprobe.d/farpoint-drm.conf /etc/udev/rules.d/80-farpoint-gpu-awake.rules
# The firewall openings the installer made (SSH access is left alone).
[ -x /usr/local/bin/farpoint-host-setup ] && /usr/local/bin/farpoint-host-setup --remove >/dev/null || true
rm -f /usr/local/bin/farpoint-host-setup
[ "${1:-}" = "--keep-config" ] || rm -rf /etc/farpoint
if lsmod | grep -q '^farpoint_drm'; then
    rmmod farpoint_drm 2>/dev/null && echo "farpoint-drm unloaded" ||
        echo "farpoint-drm is still loaded (held by the desktop); it is gone after the next reboot"
fi
echo "Farpoint removed from this machine."
