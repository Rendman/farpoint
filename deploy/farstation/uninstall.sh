#!/bin/sh
# Remove Farpoint from Farstation (the runtime packages from install.sh are left in place).
#   sudo sh ~/farpoint-install/uninstall.sh [--keep-config]
set -eu
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
systemctl stop farpoint-client.service 'farpoint-client@*' 2>/dev/null || true
# the panel's Applications list as it was before install.sh
if [ -f /usr/local/lib/farpoint/farstation-menu.orig ]; then
    cp -p /usr/local/lib/farpoint/farstation-menu.orig /usr/local/bin/farstation-menu
    echo "panel menu restored (takes effect at the next desktop login)"
fi
rm -f /etc/systemd/system/farpoint-client.service /etc/systemd/system/farpoint-client@.service \
      /usr/local/bin/farpoint-client /usr/local/bin/farpoint-start /usr/local/bin/farpoint-chooser \
      /usr/share/applications/farpoint.desktop /usr/share/icons/hicolor/scalable/apps/farpoint.svg \
      /etc/polkit-1/rules.d/50-farpoint.rules
rm -f /etc/udev/rules.d/70-farpoint-usbip.rules
rm -rf /usr/local/lib/farpoint /run/farpoint /var/lib/farstation/farpoint-release /usr/lib/tmpfiles.d/farpoint.conf
# (a firmware with Farpoint built in brings it back at the next boot; pairings in
#  /var/lib/farstation/farpoint are kept: remove that directory to forget them)
[ "${1:-}" = "--keep-config" ] || rm -rf /etc/farpoint
systemctl daemon-reload
gtk-update-icon-cache -q /usr/share/icons/hicolor 2>/dev/null || true
update-desktop-database -q /usr/share/applications 2>/dev/null || true
groupdel farpoint 2>/dev/null || true
echo "Farpoint removed (session logs kept in /var/log/farpoint; delete them with: sudo rm -rf /var/log/farpoint)."
