#!/bin/sh
# Lays out the farpoint-host package files under DEST (the Debian and RPM packages; the Arch PKGBUILD has
# the same layout in its package()).
#   sh packaging/linux/stage.sh DEST VERSION BINARY
set -eu
DEST=$1 VER=$2 BIN=$3
ROOT=$(cd -- "$(dirname -- "$0")/../.." && pwd)
d=$ROOT/deploy/host drv=$ROOT/driver/linux
install -Dm755 "$BIN" "$DEST/usr/bin/farpoint-host"
install -Dm755 "$d/farpoint-host-setup" "$DEST/usr/bin/farpoint-host-setup"
for u in farpoint-host farpoint-monitors; do
    install -d "$DEST/usr/lib/systemd/system"
    sed 's|/usr/local/bin/farpoint-host|/usr/bin/farpoint-host|g' "$d/$u.service" >"$DEST/usr/lib/systemd/system/$u.service"
    chmod 644 "$DEST/usr/lib/systemd/system/$u.service"
done
install -Dm644 "$d/farpoint-drm.conf" "$DEST/usr/lib/modprobe.d/farpoint-drm.conf"
install -Dm644 "$d/farpoint-gpu-awake.rules" "$DEST/usr/lib/udev/rules.d/80-farpoint-gpu-awake.rules"
install -Dm644 "$d/host.conf" "$DEST/etc/farpoint/host.conf"
# DKMS source (package-scripts builds it; DKMS rebuilds it for new kernels).
src=$DEST/usr/src/farpoint-drm-$VER
install -d "$src"
install -m644 "$drv/farpoint_drm.c" "$drv/farpoint_drm_uapi.h" "$drv/Kbuild" "$src/"
sed -e "s/@VERSION@/$VER/" -e '/^CLEAN=/d' "$d/dkms.conf" >"$src/dkms.conf"
chmod 644 "$src/dkms.conf"
install -d "$DEST/usr/lib/farpoint"
sed "s/@VERSION@/$VER/" "$ROOT/packaging/linux/package-scripts" >"$DEST/usr/lib/farpoint/package-scripts"
chmod 755 "$DEST/usr/lib/farpoint/package-scripts"
install -Dm644 "$ROOT/docs/install.md" "$DEST/usr/share/doc/farpoint-host/install.md"
install -Dm644 "$ROOT/LICENSE" "$DEST/usr/share/doc/farpoint-host/copyright"   # GPL-3.0-or-later
