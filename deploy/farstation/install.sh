#!/bin/sh
# Install Farpoint on Farstation from a bundle (deploy/farstation/make-bundle) unpacked next to this
# script: the client, the machine chooser (the "Farpoint" menu entry), its per-machine session service.
#
#   sudo sh install.sh USER...       a running Farstation (bench/farstation.sh install-deploy, then over
#                                    SSH): installs now, and keeps the bundle in persistent storage so it
#                                    survives reboots: at boot it replaces the firmware's Farpoint while
#                                    it is the newer of the two. USER...: who may use Farpoint (the
#                                    polkit rule); left out, the users of the last install
#   install.sh --firmware USER...    inside the Farstation image build (chroot): the firmware's Farpoint
#   install.sh --boot                at boot, from the persistent copy (farpoint-release.service)
#   sudo sh uninstall.sh
#
# USERs (the desktop user farstation; the SSH user farpoint-dev) join group farpoint and may start
# sessions and change the machine list without a password (polkit). Default: the user running sudo.
#
# Installs:
#   /usr/local/bin/farpoint-client, farpoint-chooser, farpoint-start
#   /usr/local/lib/farpoint/farpoint-session, farpoint-hosts, farpoint-usb-guard (session wrapper; the
#   chooser's root helper; gives USB devices back outside sessions, /etc/udev/rules.d/70-farpoint-usbip.rules)
#   /etc/systemd/system/farpoint-client@.service      (one per machine; the chooser starts it)
#   /usr/share/applications/farpoint.desktop + icon
#   /etc/polkit-1/rules.d/50-farpoint.rules
#   /etc/farpoint/client.conf (settings; a persistent /var/lib/farstation/farpoint/client.conf overrides)
#   group farpoint, /var/log/farpoint (session logs), /var/lib/farstation/farpoint (key, paired machines)
#   firmware only: /usr/lib/farpoint/bundle (this bundle's manifest: the baseline), farpoint-release
#   (.service), which applies a newer persistent bundle at boot
set -eu
MODE=live
case "${1:-}" in
--firmware) MODE=firmware; shift ;;
--boot) MODE=boot; shift ;;
esac
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
STATE=/var/lib/farstation/farpoint            # key and paired machines (persistent; group farpoint)
RELEASE=/var/lib/farstation/farpoint-release  # an SSH-installed bundle (persistent; root only: run at boot)
BASE=/usr/lib/farpoint/bundle                 # the firmware's bundle manifest
version=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$HERE/farpoint-bundle.json" 2>/dev/null || echo unbundled)

# Users for the polkit rule: given; at boot, the ones this bundle was installed for. Not given: the ones
# the last install had (an update over SSH as farpoint-dev took SUDO_USER and dropped the desktop user:
# "interactive authentication required" in the chooser), else SUDO_USER.
if [ "$MODE" = boot ]; then
    MEMBERS=$(cat "$HERE/users" 2>/dev/null || cat /usr/lib/farpoint/users 2>/dev/null || echo farstation)
else
    MEMBERS=${*:-$(cat /usr/lib/farpoint/users 2>/dev/null || true)}
    MEMBERS=${MEMBERS:-${SUDO_USER:-}}
    [ -n "$MEMBERS" ] || { echo "usage: sudo sh install.sh USER... (e.g. farstation farpoint-dev)"; exit 2; }
    for u in $MEMBERS; do id "$u" >/dev/null 2>&1 || { echo "no such user: $u"; exit 2; }; done
fi
echo "== Farpoint $version ($MODE)"

# --- runtime packages (packages.txt): the firmware has them; older firmware gets them now ---
need=""
for p in $(grep -v '^#' "$HERE/packages.txt"); do dpkg -s "$p" >/dev/null 2>&1 || need="$need $p"; done
if [ -n "$need" ]; then
    case $MODE in
    live)
        echo "== installing:$need"
        apt-get update -q
        # shellcheck disable=SC2086
        DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends $need ;;
    *)  echo "missing packages:$need (the firmware build must install packages.txt)"; exit 1 ;;
    esac
fi
if ldd "$HERE/farpoint-client" | grep 'not found'; then echo "missing libraries above"; exit 1; fi

# --- files ---
[ "$MODE" = live ] && systemctl stop farpoint-client.service 'farpoint-client@*' 2>/dev/null || true
echo "== files"
install -Dm755 "$HERE/farpoint-client" /usr/local/bin/farpoint-client
install -Dm755 "$HERE/farpoint-start" /usr/local/bin/farpoint-start
install -Dm755 "$HERE/farpoint-chooser" /usr/local/bin/farpoint-chooser
install -Dm755 "$HERE/farpoint-hosts" /usr/local/lib/farpoint/farpoint-hosts
install -Dm755 "$HERE/farpoint-session" /usr/local/lib/farpoint/farpoint-session
install -Dm755 "$HERE/farpoint-usb-guard" /usr/local/lib/farpoint/farpoint-usb-guard
install -Dm644 "$HERE/70-farpoint-usbip.rules" /etc/udev/rules.d/70-farpoint-usbip.rules
[ "$MODE" = firmware ] || udevadm control --reload 2>/dev/null || true
rm -f /etc/systemd/system/farpoint-client.service   # before the per-machine template
install -Dm644 "$HERE/farpoint-client@.service" /etc/systemd/system/farpoint-client@.service
install -Dm644 "$HERE/farpoint.desktop" /usr/share/applications/farpoint.desktop
install -Dm644 "$HERE/farpoint.svg" /usr/share/icons/hicolor/scalable/apps/farpoint.svg
[ -f "$HERE/farpoint-bundle.json" ] && install -Dm644 "$HERE/farpoint-bundle.json" /usr/local/lib/farpoint/farpoint-bundle.json   # (About)
users=$(for u in $MEMBERS; do printf '"%s", ' "$u"; done | sed 's/, $//')
sed "s/@USERS@/$users/" "$HERE/50-farpoint.rules" > /etc/polkit-1/rules.d/50-farpoint.rules
chmod 644 /etc/polkit-1/rules.d/50-farpoint.rules
case $MODE in
firmware) install -Dm644 "$HERE/client.conf" /etc/farpoint/client.conf ;;
live)
    [ -f /etc/farpoint/client.conf ] || install -Dm644 "$HERE/client.conf" /etc/farpoint/client.conf
    # Settings added since an older client.conf: append them with their comments.
    if ! grep -q '^FARPOINT_STATE=' /etc/farpoint/client.conf; then
        sed -n '/key and its paired machines/,/^FARPOINT_STATE=/p' "$HERE/client.conf" >> /etc/farpoint/client.conf
    fi
    if ! grep -q '^FARPOINT_USB_KEEP=' /etc/farpoint/client.conf; then
        sed -n '/^# Remote USB/,/^FARPOINT_USB_KEEP=/p' "$HERE/client.conf" >> /etc/farpoint/client.conf
    fi ;;
esac   # (boot: /etc/farpoint/client.conf is the firmware's)

# Older firmware: the panel menu lists the old prototype's entry; Farpoint takes its place. (Current
# firmware lists Farpoint itself.) uninstall.sh restores the original.
MENU=/usr/local/bin/farstation-menu
OLD="('Farpoint Development', 'farpoint-development.desktop')"
NEW="('Farpoint', 'farpoint.desktop')"
if [ "$MODE" = live ] && [ -f "$MENU" ] && ! grep -qF "$NEW" "$MENU" && grep -qF "$OLD" "$MENU"; then
    [ -f /usr/local/lib/farpoint/farstation-menu.orig ] || cp -p "$MENU" /usr/local/lib/farpoint/farstation-menu.orig
    python3 - "$MENU" "$OLD" "$NEW" <<'PY'
import sys
path, old, new = sys.argv[1:]
text = open(path).read()
open(path, "w").write(text.replace(old, new, 1))
PY
    echo "== panel menu: Farpoint in place of Farpoint Development (from the next desktop login)"
fi

# --- group, logs, state ---
if [ "$MODE" != boot ]; then
    # A fixed GID (1101, after farpoint-dev's 1100): files in persistent storage keep their group across
    # firmware images and updates.
    if ! getent group farpoint >/dev/null; then groupadd -g 1101 farpoint 2>/dev/null || groupadd farpoint; fi
    for u in $MEMBERS; do usermod -aG farpoint "$u"; done
fi
# /var/log and /var/lib/farstation come from the firmware or persistence: make them at boot too.
install -Dm644 /dev/stdin /usr/lib/tmpfiles.d/farpoint.conf <<'EOF'
# Farpoint (installed by its install.sh): session logs; this client's key and paired machines
d /var/log/farpoint 2750 root farpoint -
d /var/lib/farstation/farpoint 2775 root farpoint -
EOF
if [ "$MODE" = firmware ]; then
    # The baseline: this bundle's manifest (a persistent bundle applies at boot only when newer), the
    # users, and the boot step.
    install -Dm644 "$HERE/farpoint-bundle.json" "$BASE/farpoint-bundle.json"
    printf '%s\n' "$MEMBERS" > /usr/lib/farpoint/users
    install -Dm755 "$HERE/farpoint-release" /usr/lib/farpoint/farpoint-release
    install -Dm644 "$HERE/farpoint-release.service" /etc/systemd/system/farpoint-release.service
    systemctl enable farpoint-release.service
    install -d -m 2750 -o root -g farpoint /var/log/farpoint
else
    systemd-tmpfiles --create /usr/lib/tmpfiles.d/farpoint.conf
    /usr/local/bin/farpoint-client --init --state "$STATE" | sed 's/^/   /'
    chgrp farpoint "$STATE"/client.key "$STATE"/client.crt
    [ -f "$STATE/hosts" ] && chgrp farpoint "$STATE/hosts" && chmod 664 "$STATE/hosts"
fi
gtk-update-icon-cache -q /usr/share/icons/hicolor 2>/dev/null || true
update-desktop-database -q /usr/share/applications 2>/dev/null || true
[ "$MODE" = firmware ] || systemctl daemon-reload

# --- live: keep this bundle across reboots (applied at boot while newer than the firmware's) ---
if [ "$MODE" = live ] && [ -d /var/lib/farstation ] && [ -f "$HERE/farpoint-bundle.json" ]; then
    rm -rf "$RELEASE.new"
    # Installed already; only keeping a copy can fail (e.g. persistent storage full): then say so, and
    # leave the previous copy as it was.
    if install -d -m 755 "$RELEASE.new" && cp -a "$HERE"/. "$RELEASE.new"/ &&
       printf '%s\n' "$MEMBERS" > "$RELEASE.new/users" && chown -R root:root "$RELEASE.new" && chmod -R go-w "$RELEASE.new"; then
        rm -rf "$RELEASE"
        mv "$RELEASE.new" "$RELEASE"
        echo "== kept in $RELEASE: survives reboots while newer than the firmware's Farpoint"
    else
        rm -rf "$RELEASE.new"
        echo "WARNING: installed, but could not keep a copy in $RELEASE (free space: $(df -h --output=avail /var/lib/farstation | tail -1)):"
        echo "         after a reboot the firmware's (or the previously kept) Farpoint runs again"
    fi
    [ -x /usr/lib/farpoint/farpoint-release ] ||
        echo "   (this firmware has no Farpoint of its own yet: run install.sh again after a reboot)"
fi

echo "done: Farpoint $version. Pair machines in Farpoint (Add Machine). Settings: /etc/farpoint/client.conf"
[ "$MODE" = live ] && echo "Ctrl+Alt+Shift+Esc ends a session and returns to the machine list."
exit 0
