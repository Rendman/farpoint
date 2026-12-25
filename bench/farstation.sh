#!/bin/sh
# Collect M0 bench data from the Farstation thin client over SSH.
#
#   bench/farstation.sh inventory [DELAY]      # -> bench/manifests/client-<date>.json
#                                              # DELAY s after login: switch the KVM
#                                              # to Farstation so its monitors are seen
#   bench/farstation.sh kvm-observe 300        # observe KVM switching for 300 s
#   bench/farstation.sh net                    # LAN RTT/throughput/UDP streams (netbench.py)
#   bench/farstation.sh connect                # open the shared connection (asks for the password
#                                              # once, in your terminal; reused for 30 min)
#   bench/farstation.sh client-deploy          # copy farpoint-client + scripts to ~/farpoint
#   bench/farstation.sh client-logs            # fetch ~/farpoint/logs -> build/m2/farstation-logs
#   bench/farstation.sh install-deploy         # copy the installable client (deploy/farstation + the
#                                              # client binary) to ~/farpoint-install; then on Farstation:
#                                              #   sudo sh ~/farpoint-install/install.sh
#   bench/farstation.sh session-logs           # fetch /var/log/farpoint -> build/farstation/logs
#   bench/farstation.sh close                  # end the shared SSH connection
#
# Environment: FARSTATION_HOST (required; or set it in bench/local.env, which is not committed),
# FARSTATION_USER
# (default farpoint-dev). Authentication happens once and the connection stays up until `close`
# or a reboot of either machine; later commands reuse
# the connection through a control socket under build/. Only read-only Python
# tools are copied, into ~/farpoint-bench on the client; nothing is installed,
# and no firmware, Horizon, or system setting is touched.
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
# Local settings (FARSTATION_HOST=..., FARSTATION_USER=...), kept out of git.
# shellcheck disable=SC1091
[ -f "$ROOT/bench/local.env" ] && . "$ROOT/bench/local.env"
HOST=${FARSTATION_HOST:?set FARSTATION_HOST to the Farstation address (or put it in bench/local.env)}
USER_=${FARSTATION_USER:-farpoint-dev}
STATE="$ROOT/build/farstation-ssh"
mkdir -p "$STATE"
chmod 700 "$STATE"
CTL="$STATE/control"
# The shared connection stays up until `close` (or either machine reboots); keepalives notice a dead
# link within about 90 s, so a stale socket doesn't linger.
SSH="ssh -o ControlPath=$CTL -o ControlMaster=auto -o ControlPersist=yes -o ServerAliveInterval=30 -o ServerAliveCountMax=3"
REMOTE_DIR=farpoint-bench

connect() {
    $SSH -o ConnectTimeout=10 "$USER_@$HOST" true
}

push_tools() {
    tar -C "$ROOT/bench" -cf - inventory.py kvm_observe.py netbench.py |
        $SSH "$USER_@$HOST" "mkdir -p -m 700 $REMOTE_DIR && tar -C $REMOTE_DIR -xf -"
}

# A remote display is used only if this account is already authorized for it.
remote_env='export DISPLAY=${DISPLAY:-:0};'

cmd=${1:-}
case "$cmd" in
inventory)
    connect && push_tools
    delay=${2:-0}
    if [ "$delay" -gt 0 ]; then
        echo "Switch the KVM to Farstation now; collecting in ${delay}s."
        sleep "$delay"
    fi
    out="$ROOT/bench/manifests/client-$(date -u +%Y%m%d).json"
    $SSH "$USER_@$HOST" "$remote_env cd $REMOTE_DIR && python3 inventory.py --role client" > "$out"
    echo "wrote $out"
    python3 -c "import json,sys; d=json.load(open(sys.argv[1])); print('active layout:', d['active_layout'])" "$out"
    ;;
kvm-observe)
    secs=${2:-300}
    connect && push_tools
    stamp=$(date -u +%Y%m%dT%H%M%SZ)
    rdir="$REMOTE_DIR/kvm-$stamp"
    echo "Observing Farstation for ${secs}s. Flip the KVM between machines now."
    $SSH "$USER_@$HOST" "$remote_env cd ~ && python3 $REMOTE_DIR/kvm_observe.py --duration $secs --out $rdir" >/dev/null
    local_dir="$ROOT/bench/results/$stamp-kvm-client"
    mkdir -p "$local_dir"
    $SSH "$USER_@$HOST" "tar -C $rdir -cf - ." | tar -C "$local_dir" -xf -
    echo "wrote $local_dir"
    cat "$local_dir/summary.json"
    ;;
net)
    connect && push_tools
    stamp=$(date -u +%Y%m%dT%H%M%SZ)
    out="$ROOT/bench/results/$stamp-net"
    mkdir -p "$out"
    # Time-limited server on Farstation: it exits by itself after 180 s.
    # -f -n: return once the remote command is started, without holding stdin/out.
    $SSH -f -n "$USER_@$HOST" "cd $REMOTE_DIR && exec timeout 200 python3 netbench.py server --lifetime 180 \
        > netbench-server.log 2>&1 < /dev/null"
    sleep 2
    ping -c 100 -i 0.2 -q "$HOST" > "$out/ping.txt" 2>&1 || true
    python3 "$ROOT/bench/netbench.py" client "$HOST" --out "$out/net.json"
    { echo "dev route: $(ip route get "$HOST" | head -1)"; } > "$out/route.txt"
    tail -2 "$out/ping.txt"
    echo "wrote $out"
    ;;
connect)
    connect && echo "connected to $USER_@$HOST (shared for 30 min)"
    ;;
client-deploy)
    bin="$ROOT/build/m2/farpoint-client"
    [ -x "$bin" ] || { echo "$bin missing (build it in the guest: docs/m2-session.md)"; exit 1; }
    connect
    tar -C "$ROOT" -cf - client/farstation-setup.sh client/farstation-run.sh -C "$ROOT/build/m2" farpoint-client |
        $SSH "$USER_@$HOST" "mkdir -p -m 700 farpoint/logs && tar -C farpoint -xf - && \
            mv -f farpoint/client/farstation-*.sh farpoint/ && rmdir farpoint/client && ls -l farpoint"
    ;;
client-logs)
    connect
    mkdir -p "$ROOT/build/m2/farstation-logs"
    $SSH "$USER_@$HOST" "tar -C farpoint/logs -cf - ." | tar -C "$ROOT/build/m2/farstation-logs" -xf -
    ls -l "$ROOT/build/m2/farstation-logs"
    ;;
install-deploy)
    # The bundle (deploy/farstation/make-bundle: the client built in the guest plus deploy/farstation)
    sh "$ROOT/deploy/farstation/make-bundle"
    connect
    $SSH "$USER_@$HOST" "rm -rf farpoint-install && mkdir -m 700 farpoint-install && \
        tar -C farpoint-install --strip-components=1 -xf - && ls -l farpoint-install | tail -n +2 | wc -l" \
        < "$ROOT/build/farstation-bundle/farpoint-farstation.tar"
    echo "now on Farstation: sudo sh ~/farpoint-install/install.sh"
    ;;
session-logs)
    connect
    mkdir -p "$ROOT/build/farstation/logs"
    $SSH "$USER_@$HOST" "tar -C /var/log/farpoint -cf - ." | tar -C "$ROOT/build/farstation/logs" -xf -
    ls -l "$ROOT/build/farstation/logs" | tail -5
    ;;
close)
    $SSH -O exit "$USER_@$HOST" 2>/dev/null || true
    ;;
*)
    sed -n '2,22p' "$0"
    exit 2
    ;;
esac
