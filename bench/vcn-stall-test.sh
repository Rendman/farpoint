#!/bin/sh
# Does the periodic H.264 encode stall (5 jobs in every 256 take ~3.4x longer) come from GPU power
# management? Runs the host's encode path (farpoint-gpuenc-test --load, one 2560x1440 stream, 800 frames
# at 59.95 Hz) with the GPU's power level on "auto", then forced "high", then restores the original
# setting, whatever happens.
#   sudo sh bench/vcn-stall-test.sh [card1]
# Output: build/m3/vcn-stall-<level>.txt per run, summary on stdout.
set -u
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
CARD=${1:-card1}
LEVEL=/sys/class/drm/$CARD/device/power_dpm_force_performance_level
BIN=$ROOT/build/dev/farpoint-gpuenc-test
OUT=$ROOT/build/m3
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
[ -w "$LEVEL" ] || { echo "no $LEVEL"; exit 1; }
[ -x "$BIN" ] || { echo "build first: make -C tools OUT=../build/dev"; exit 1; }
orig=$(cat "$LEVEL")
restore() { echo "$orig" > "$LEVEL"; echo "power level restored to $(cat "$LEVEL")"; }
trap restore EXIT INT TERM
mkdir -p "$OUT"
owner=$(stat -c %U "$ROOT")
for lv in auto high; do
    echo "$lv" > "$LEVEL" || continue
    sleep 1
    f="$OUT/vcn-stall-$lv.txt"
    FP_SLOW_MS=10 "$BIN" --load --streams 1 --frames 800 > "$f" 2>&1
    chown "$owner" "$f"
    slow=$(grep -c '^slow' "$f")
    enc=$(grep -o '"encode_ms":\[[^]]*\]' "$f")
    echo "$lv: $slow slow encodes of 800; $enc (p50, p95, p99, max)"
done
