#!/bin/sh
# M1 compositor checks for farpoint-drm. Runs inside the test guest as root:
#   sudo sh m1_compositor.sh kwin|mutter copy|import [OUTDIR]
#
# The compositor renders on virtio-gpu (virgl, i.e. the host GPU) and drives
# both farpoint outputs. farpoint-wlclient (GLES2) runs fullscreen and moves
# between them; farpoint-capture reads every frame from the driver side.
#
#   copy    farpoint refuses dma-buf imports (allow_import=0), so the compositor
#           copies frames into farpoint dumb buffers. Pixels are verifiable.
#   import  the compositor hands farpoint its render buffers directly (the real
#           host's path). virgl keeps their contents on the host GPU, so the
#           guest reads them back as black: timing and structure only.
#
# Scenarios:
#   E  app moves 0 -> 1 -> 0 -> 1 every 4 s (16 s)
#   F  app on output 1; output 1 unplugged at 4 s, replugged at 10 s (14 s)
#   G  consumer kill -9 at 4 s while the app runs; consumer restarted (12 s)
set -u
COMP=${1:?kwin or mutter}
MODE=${2:?copy or import}
OUT=${3:-/tmp/m1-$COMP-$MODE}
HOME_DIR=/home/farpoint
KO=$HOME_DIR/farpoint_drm.ko
T=$HOME_DIR/farpoint/build/tools
S=$HOME_DIR/farpoint/tests/m1/session.sh
case $MODE in copy) IMPORT=0 ;; import) IMPORT=1 ;; *) echo "mode: copy or import"; exit 2 ;; esac
rm -rf "$OUT"; mkdir -p "$OUT"/E "$OUT"/F "$OUT"/G
step() { echo "== $*" | tee -a "$OUT/steps.log"; }
as_user() { runuser -u farpoint -- env XDG_RUNTIME_DIR=/run/user/1000 WAYLAND_DISPLAY=wayland-fp \
                DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus "$@"; }
outputs() {  # what the compositor advertises
    as_user wayland-info 2>/dev/null | grep -A2 "'wl_output'" | grep -E 'name:|description:' | tr -s ' \t' ' '
}

step "setup: $COMP, $MODE (allow_import=$IMPORT)"
sh $S stop
[ -e /dev/farpoint-ctl ] && { $T/farpoint-kmstest --off >/dev/null 2>&1; rmmod farpoint_drm; }
dmesg -C
insmod "$KO" allow_import=$IMPORT || { echo "insmod failed"; exit 1; }
sleep 1
sh $S start "$COMP" || { sh $S log > "$OUT/compositor.log"; exit 1; }
sleep 3
outputs > "$OUT/outputs-start.txt"

step "E: app moves between outputs every 4 s"
$T/farpoint-capture --seconds 17 --snapshot "$OUT/E" --frame-log "$OUT/E/frames.log" > "$OUT/E/cap.jsonl" &
CAP=$!
sleep 0.5
as_user timeout 30 $T/farpoint-wlclient --seconds 16 --switch 4 --start 0 > "$OUT/E/wl.jsonl" 2> "$OUT/E/wl.err"
wait $CAP

step "F: app on output 1; output 1 unplugged at 4 s, replugged at 10 s"
$T/farpoint-capture --seconds 15 --frame-log "$OUT/F/frames.log" --event 4:unplug:1 --event 10:plug:1 \
    > "$OUT/F/cap.jsonl" &
CAP=$!
sleep 0.5
(sleep 6; outputs > "$OUT/F/outputs-during-unplug.txt") &
(sleep 12; outputs > "$OUT/F/outputs-after-replug.txt") &
as_user timeout 30 $T/farpoint-wlclient --seconds 14 --switch 0 --start 1 > "$OUT/F/wl.jsonl" 2> "$OUT/F/wl.err"
wait

step "G: consumer kill -9 at 4 s; restarted at 6 s"
as_user timeout 30 $T/farpoint-wlclient --seconds 12 --switch 0 --start 0 > "$OUT/G/wl.jsonl" 2> "$OUT/G/wl.err" &
CLI=$!
sleep 0.5
$T/farpoint-capture --seconds 60 --frame-log "$OUT/G/frames-1.log" > "$OUT/G/cap-1.jsonl" &
CAP=$!
sleep 4
kill -9 $CAP
wait $CAP 2>/dev/null
sleep 2
$T/farpoint-capture --seconds 4 --frame-log "$OUT/G/frames-2.log" > "$OUT/G/cap-2.jsonl"
wait $CLI
systemctl is-active fp-compositor > "$OUT/G/compositor-alive.txt"

step "teardown"
sh $S log > "$OUT/compositor.log"
sh $S stop
sleep 1
# KMS leaves the compositor's last buffers on screen; turn the outputs off so they are freed.
$T/farpoint-kmstest --off >> "$OUT/steps.log" 2>&1
rmmod farpoint_drm && echo "unloaded" >> "$OUT/steps.log"
dmesg > "$OUT/dmesg.txt"
grep -iE 'BUG|WARNING|Oops|refcount|leak|farpoint' "$OUT/dmesg.txt" > "$OUT/dmesg-notable.txt"
chmod -R a+rX "$OUT"
step "done"
