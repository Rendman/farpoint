#!/bin/sh
# Start or stop a compositor in a real logind session on tty2 inside the M1 guest.
#   sudo sh session.sh start kwin|mutter [extra env assignments...]
#   sudo sh session.sh stop
#   sudo sh session.sh log
# The compositor renders on virtio-gpu (virgl) and drives the farpoint outputs.
# Its Wayland socket is /run/user/1000/wayland-fp.
set -eu
UNIT=fp-compositor
USER_NAME=farpoint
UID_N=$(id -u $USER_NAME)

card_of() {  # card node whose device path contains $1
    for c in /sys/class/drm/card[0-9]*; do
        case "$c" in *-*) continue ;; esac
        if readlink -f "$c" | grep -q "$1"; then echo "/dev/dri/${c##*/}"; return; fi
    done
}

case "${1:-}" in
start)
    which=${2:?kwin or mutter}; shift 2
    VIRTIO=$(card_of /pci); FP=$(card_of /faux/farpoint)
    [ -n "$VIRTIO" ] && [ -n "$FP" ] || { echo "need virtio-gpu and farpoint cards (virtio=$VIRTIO farpoint=$FP)"; exit 1; }
    systemctl stop $UNIT 2>/dev/null || true
    case $which in
    kwin)
        # First device in KWIN_DRM_DEVICES is the render GPU.
        set -- -E KWIN_DRM_DEVICES="$VIRTIO:$FP" "$@" -- kwin_wayland --drm --socket wayland-fp ;;
    mutter)
        # Mutter picks its primary (render) GPU from this udev tag.
        mkdir -p /run/udev/rules.d
        echo "ENV{DEVNAME}==\"$VIRTIO\", TAG+=\"mutter-device-preferred-primary\"" > /run/udev/rules.d/61-farpoint-mutter.rules
        udevadm control --reload; udevadm trigger --action=change "$VIRTIO"; udevadm settle
        set -- -E WAYLAND_DISPLAY=wayland-fp "$@" -- mutter --wayland --no-x11 --display-server --wayland-display=wayland-fp ;;
    *) echo "unknown compositor $which"; exit 2 ;;
    esac
    # Split "-E k=v ... -- cmd" into env and command.
    ENVS=""; while [ "$1" != "--" ]; do ENVS="$ENVS $1 $2"; shift 2; done; shift
    # shellcheck disable=SC2086
    systemd-run -q --collect --unit $UNIT --uid $USER_NAME -p PAMName=login -p TTYPath=/dev/tty2 \
        -p StandardInput=tty -p StandardOutput=journal -p StandardError=journal \
        -E XDG_SESSION_TYPE=wayland -E XDG_SESSION_CLASS=user $ENVS "$@"
    for _ in $(seq 50); do
        [ -S /run/user/$UID_N/wayland-fp ] && { echo "$which up (render $VIRTIO, farpoint $FP)"; exit 0; }
        sleep 0.2
    done
    echo "$which did not create its socket"; journalctl -u $UNIT --no-pager -o cat | tail -20; exit 1 ;;
stop)
    systemctl stop $UNIT 2>/dev/null || true
    rm -f /run/udev/rules.d/61-farpoint-mutter.rules ;;
log)
    journalctl -u $UNIT --no-pager -o cat ;;
*)
    echo "usage: $0 start kwin|mutter [-E K=V ...] | stop | log"; exit 2 ;;
esac
