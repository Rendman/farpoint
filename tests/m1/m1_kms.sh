#!/bin/sh
# M1 KMS-level checks for farpoint-drm. Runs inside the test guest as root:
#   sudo sh m1_kms.sh [OUTDIR]
# Expects ~farpoint/farpoint_drm.ko and the tools built in ~farpoint/farpoint/build/tools.
# No compositor may be running (farpoint-kmstest becomes DRM master).
set -u
OUT=${1:-/tmp/m1-kms}
HOME_DIR=/home/farpoint
KO=$HOME_DIR/farpoint_drm.ko
T=$HOME_DIR/farpoint/build/tools
rm -rf "$OUT"; mkdir -p "$OUT"
step() { echo "== $*" | tee -a "$OUT/steps.log"; }

step "load module"
rmmod farpoint_drm 2>/dev/null
dmesg -C
insmod "$KO" num_outputs=2 || { echo "insmod failed"; exit 1; }
sleep 1
dmesg > "$OUT/dmesg-load.txt"
ls -l /dev/farpoint-ctl /dev/dri/ > "$OUT/devices.txt" 2>&1
modetest -M farpoint -c > "$OUT/modetest-connectors.txt" 2>&1
for c in /sys/class/drm/card*-Virtual-*; do
    [ -e "$c/edid" ] && { echo "$c: $(cat "$c/status")"; od -An -tx1 -v "$c/edid" | head -8; } >> "$OUT/edid.txt"
done

step "A: both outputs for 12 s; output 1 unplugged at 4 s, replugged at 8 s"
$T/farpoint-capture --seconds 12 --snapshot "$OUT" --event 4:unplug:1 --event 8:plug:1 > "$OUT/capture-A.jsonl" &
CAP=$!
sleep 0.5
(sleep 5.5; modetest -M farpoint -c > "$OUT/modetest-during-unplug.txt" 2>&1) &
$T/farpoint-kmstest --seconds 11 > "$OUT/kmstest-A.txt" 2>&1
wait $CAP
wait

step "B: consumer killed mid-run (kill -9); display keeps flipping; consumer restarted"
$T/farpoint-kmstest --seconds 12 > "$OUT/kmstest-B.txt" 2>&1 &
KMS=$!
sleep 1
$T/farpoint-capture --seconds 60 > "$OUT/capture-B1.jsonl" &
CAP=$!
sleep 4
kill -9 $CAP
wait $CAP 2>/dev/null
sleep 3
$T/farpoint-capture --seconds 3 > "$OUT/capture-B2.jsonl"
wait $KMS

step "C: mode change to 1280x720"
$T/farpoint-capture --seconds 5 > "$OUT/capture-C.jsonl" &
CAP=$!
sleep 0.5
$T/farpoint-kmstest --seconds 4 --mode 1280x720 > "$OUT/kmstest-C.txt" 2>&1
wait $CAP

step "D: unload"
# KMS keeps the last framebuffer on screen after the master exits; while it is there, its buffer's
# exported dma-buf (cached for the consumer) holds a module reference. Turning the outputs off frees it.
$T/farpoint-kmstest --off > /dev/null 2>&1
sleep 1
rmmod farpoint_drm && echo "unloaded" >> "$OUT/steps.log"
dmesg > "$OUT/dmesg-all.txt"
grep -iE 'BUG|WARNING|Oops|refcount|leak|farpoint' "$OUT/dmesg-all.txt" > "$OUT/dmesg-notable.txt"
chmod -R a+rX "$OUT"
step "done"
