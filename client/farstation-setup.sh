#!/bin/sh
# One-time Farstation setup for farpoint-client (M2). Run on Farstation:
#   sudo sh ~/farpoint/farstation-setup.sh
# Installs runtime libraries only (no compilers): FFmpeg's decoder and scaler
# libraries, libva with the Intel media driver for Jasper Lake, libdrm, vainfo.
# Rollback: sudo apt-get remove intel-media-va-driver vainfo (the libraries are
# shared and harmless to keep).
set -eu
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
apt-get update -q
DEBIAN_FRONTEND=noninteractive apt-get install -y -q --no-install-recommends \
    libavcodec61 libavutil59 libswscale8 libva2 libva-drm2 libdrm2 intel-media-va-driver vainfo
echo "--- VAAPI on this machine:"
LIBVA_DRIVER_NAME=iHD vainfo --display drm --device /dev/dri/renderD128 2>&1 | grep -E 'Driver version|H264' || true
echo "--- monitors:"
for c in /sys/class/drm/card*-*; do [ -e "$c/status" ] && echo "${c##*/}: $(cat "$c/status")"; done
dir=$(dirname "$0")
ldd "$dir/farpoint-client" | grep 'not found' && { echo "missing libraries above"; exit 1; }
echo "farpoint-client ready: sudo sh $dir/farstation-run.sh"
