#!/bin/sh
# Start a Farpoint session from Farstation (M2). Run on Farstation, from a
# terminal in the MATE session or over SSH:
#   sudo sh ~/farpoint/farstation-run.sh HOST [extra farpoint-client options]
# HOST is the workstation's address. The client takes over both
# monitors on VT 2; MATE/Horizon stay on their own VT.
#   Ctrl+Alt+Shift+Esc   end the session and return to the previous VT
#   Ctrl+Alt+F7          back to MATE while the session keeps running (Ctrl+Alt+F2 returns)
# The log goes to ~/farpoint/logs/client-<time>.jsonl (fetch with bench/farstation.sh client-logs).
set -eu
[ "$(id -u)" -eq 0 ] || { echo "run with sudo"; exit 1; }
dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
host=${1:?usage: farstation-run.sh HOST [farpoint-client options]}
shift
log="$dir/logs/client-$(date -u +%Y%m%dT%H%M%SZ).jsonl"
mkdir -p "$dir/logs"
owner=$(stat -c %U "$dir")
# Monitors appear only while the KVM is on Farstation: wait for them, then let them settle.
if ! grep -qx connected /sys/class/drm/card0-*/status 2>/dev/null; then
    echo "waiting for monitors (switch the KVM to Farstation)"
    while ! grep -qx connected /sys/class/drm/card0-*/status 2>/dev/null; do sleep 0.5; done
    sleep 2
fi
echo "Farpoint session with $host on VT 2; log $log"
echo "Ctrl+Alt+Shift+Esc ends it."
export LIBVA_DRIVER_NAME=${LIBVA_DRIVER_NAME:-iHD}
rc=0
"$dir/farpoint-client" "$host" --vt 2 --card /dev/dri/card0 --render /dev/dri/renderD128 "$@" > "$log" 2>&1 || rc=$?
chown "$owner" "$log"
tail -3 "$log"
exit $rc
