#!/bin/sh
# M3 on the dev workstation: load farpoint-drm into the running kernel and serve Farstation.
#   sudo sh bench/m3-host.sh start    # insmod (outputs start disconnected) + farpoint-host
#   sudo sh bench/m3-host.sh stop     # stop farpoint-host, turn outputs off, rmmod
#   sudo sh bench/m3-host.sh status
# Nothing is installed or made persistent: no module install, no boot config. A reboot always
# returns the machine to its previous state. Loading an out-of-tree module taints the kernel
# until the next reboot.
#
# With start_connected=0 and --hotplug-session, the desktop sees no new monitors until a
# Farstation session starts, and they disappear when it ends.
set -u
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
KO=$ROOT/build/driver/farpoint_drm.ko
HOST=$ROOT/build/dev/farpoint-host
KMS=$ROOT/build/dev/farpoint-kmstest
LOGDIR=$ROOT/build/m3
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
owner=$(stat -c %U "$ROOT")

case "${1:-}" in
start)
    if systemctl is-enabled --quiet farpoint-host.service 2>/dev/null; then
        echo "farpoint-host is installed as a service (deploy/host/install.sh); use systemctl, or"
        echo "  sudo systemctl stop farpoint-host   before using this script"
        systemctl is-active --quiet farpoint-host.service && exit 1
    fi
    [ -f "$KO" ] && [ -x "$HOST" ] || { echo "build first: make -C driver/linux; make -C tools OUT=../build/dev"; exit 1; }
    if ss -ltn | grep -q ':47100 '; then echo "port 47100 is in use (is the test guest running with --lan?)"; exit 1; fi
    mkdir -p "$LOGDIR"; chown "$owner" "$LOGDIR"
    if ! lsmod | grep -q '^farpoint_drm'; then
        insmod "$KO" start_connected=0 || exit 1
        echo "farpoint-drm loaded (outputs disconnected)"
    elif [ "$(cat /sys/module/farpoint_drm/srcversion 2>/dev/null)" != "$(modinfo -F srcversion "$KO")" ]; then
        echo "note: the loaded farpoint-drm is older than $KO and the desktop holds it, so it can't be"
        echo "      replaced until a reboot; the host falls back to what the old module supports"
    fi
    log="$LOGDIR/host-$(date -u +%Y%m%dT%H%M%SZ).jsonl"
    # per-frame stage timings, one CSV per session (build/m3/trace-<session>.csv)
    nohup "$HOST" --encoder vaapi --hotplug-session --trace "$LOGDIR/trace-%s.csv" > "$log" 2> "$log.err" < /dev/null &
    echo $! > "$LOGDIR/host.pid"
    sleep 1
    chown "$owner" "$log" "$log.err" "$LOGDIR/host.pid"
    head -1 "$log"
    echo "farpoint-host running (pid $(cat "$LOGDIR/host.pid")), log $log"
    ;;
stop)
    if [ -f "$LOGDIR/host.pid" ]; then
        kill -INT "$(cat "$LOGDIR/host.pid")" 2>/dev/null
        sleep 2
        rm -f "$LOGDIR/host.pid"
    fi
    pkill -INT -x farpoint-host 2>/dev/null
    if lsmod | grep -q '^farpoint_drm'; then
        [ -x "$KMS" ] && "$KMS" --off >/dev/null 2>&1   # only succeeds if no compositor holds the card
        sleep 1
        if rmmod farpoint_drm; then echo "farpoint-drm unloaded"; else
            echo "farpoint-drm still in use (the desktop keeps its last frames on a disabled output until it lets go);"
            echo "it is harmless to leave loaded; a reboot removes it"
        fi
    fi
    ;;
status)
    lsmod | grep '^farpoint_drm' || echo "farpoint-drm not loaded"
    pgrep -a -x farpoint-host || echo "farpoint-host not running"
    for c in /sys/class/drm/card*-Virtual-*; do [ -e "$c/status" ] && echo "${c##*/}: $(cat "$c/status")"; done
    ;;
*)
    sed -n '2,12p' "$0"; exit 2 ;;
esac
