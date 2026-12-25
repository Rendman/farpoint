#!/bin/sh
# Guest side of an M2 session. Runs inside the test guest as root:
#   sudo sh session-host.sh start [OUTDIR]   # driver + KWin + desktop layout + farpoint-host
#   sudo sh session-host.sh stop
#
# KWin renders on virtio-gpu (virgl) and drives the two farpoint outputs; the
# virtio output is disabled so the cursor stays on monitors Farstation shows.
# farpoint outputs: Virtual-2 = Farstation's left monitor, Virtual-3 = right.
# farpoint runs with allow_import=0 (KWin copies into farpoint dumb buffers),
# because the host service reads frames with the CPU in the guest (labelled).
set -u
HOME_DIR=/home/farpoint
T=$HOME_DIR/farpoint/build/tools
S=$HOME_DIR/farpoint/tests/m1/session.sh
OUT=${2:-/tmp/m2/session}
as_user() { runuser -u farpoint -- env XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=wayland-fp \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus QT_QPA_PLATFORM=wayland "$@"; }

case "${1:-}" in
start)
    mkdir -p "$OUT"
    pkill -INT farpoint-host 2>/dev/null
    sh $S stop
    if [ -e /dev/farpoint-ctl ]; then $T/farpoint-kmstest --off >/dev/null 2>&1; rmmod farpoint_drm; fi
    insmod $HOME_DIR/farpoint_drm.ko allow_import=0 || exit 1
    sleep 1
    sh $S start kwin || exit 1
    sleep 3
    as_user kscreen-doctor output.Virtual-1.disable output.Virtual-2.position.0,0 output.Virtual-3.position.1920,0 \
        > "$OUT/kscreen.txt" 2>&1
    as_user kscreen-doctor -o 2>/dev/null | sed 's/\x1b\[[0-9;]*m//g' | grep -E '^Output|enabled|disabled|Geometry' \
        >> "$OUT/kscreen.txt"
    as_user sh -c 'konsole >/dev/null 2>&1 &'
    nohup $T/farpoint-host > "$OUT/host.jsonl" 2> "$OUT/host.err" &
    sleep 1
    echo "session host up; logs in $OUT"
    cat "$OUT/kscreen.txt"
    head -1 "$OUT/host.jsonl"
    ;;
stop)
    pkill -INT farpoint-host 2>/dev/null
    sleep 1
    sh $S stop
    ;;
*)
    echo "usage: $0 start [OUTDIR] | stop"; exit 2 ;;
esac
