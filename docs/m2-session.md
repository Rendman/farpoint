# M2: first Farstation session

Milestone 2 of the [handoff](handoff.md): a host sender and a Linux client
built together. One H.264 stream per physical monitor, one input channel, run
over the bench LAN against the M1 guest. The design is staged per
[ADR 0001](decisions/0001-native-host-and-client.md).

## Pieces

| Path | What it is |
|---|---|
| `common/farpoint_proto.h` | Session protocol v1: TCP control (text lines) + per-monitor UDP video. |
| `host/farpoint_host.cpp` | Host service: frames from farpoint-drm → H.264 per output → UDP; input → uinput. |
| `client/farpoint_client.cpp` | Farstation client: UDP reassembly, VAAPI decode, GPU scale/convert, KMS page flips on its own VT, evdev input. |
| `client/farstation-setup.sh`, `farstation-run.sh` | One-time Farstation setup (runtime packages only) and the session launcher. |
| `tests/m2/session-host.sh` | Guest side: driver, KWin with the two farpoint outputs side by side, Konsole, farpoint-host. |
| `bench/farstation.sh connect / client-deploy / client-logs` | Shared SSH connection, deploy, log collection. |

## Session

- **Control (TCP 47100):** `HELLO`/`MONITOR`/`READY` → `WELCOME`/`STREAM`/`GO`;
  then `KEYFRAME` requests, `PING`/`PONG` clock sync (offset from the fastest
  round trip), per-second client `STATS` (logged by the host, so one log covers
  both ends), and input (`KEY`, `REL`, `WHEEL`, `RELEASE_ALL`). Input travels
  on TCP, so it is ordered and never lost.
- **Video (UDP):** one access unit split into ≤1400-byte datagrams with a
  32-byte header (stream, frame, packet index/count, host commit time, source
  sequence). No retransmission. A frame with a missing packet is dropped and
  the client asks for a keyframe. This is justified by the measured LAN only.
- **Monitors:** the client reports each connected monitor left to right
  (EDID serial, model, connector, mode). Monitor *i* gets farpoint output *i*.
  On the bench, Farstation DP-1 (left) shows `Virtual-2` and DP-2 (right)
  shows `Virtual-3`.
- **Static screens:** when the host service attaches, farpoint-drm offers
  each output's current frame (driver change in M2), so a static desktop
  appears at once. A keyframe request with no new frame re-encodes the last
  one.

## Frame path in this milestone (labelled)

| Stage | M2 in the guest | Planned (M3, bare metal) |
|---|---|---|
| Compositor → farpoint | KWin copies into farpoint dumb buffers (`allow_import=0`) | dma-buf import |
| Host read | **CPU readback**, ≈5 ms | GPU import |
| Encode | **CPU: x264** ultrafast/zerolatency, 20 Mb/s, ≈6 ms (the guest has no VAAPI encoder) | VAAPI on the RX 6800 |
| Decode | VAAPI on Jasper Lake (iHD) | same |
| Scale/convert | VAAPI video processor, 1920×1080 NV12 → 2560×1440 XRGB scanout surface | same |
| Present | KMS atomic page flip per monitor, newest frame wins, own VT | same |

## Running a session

```sh
python3 tools/guest/guest.py up --lan                         # control port on the LAN
python3 tools/guest/guest.py ssh 'sudo sh farpoint/tests/m2/session-host.sh start'
# once: sudo ufw allow from FARSTATION-ADDRESS to any port 47100 proto tcp
bench/farstation.sh connect                                   # password once, in your terminal
bench/farstation.sh client-deploy                             # after building the client in the guest
# on Farstation (or over SSH): sudo sh ~/farpoint/farstation-run.sh
#   it waits for the monitors (KVM to Farstation), takes VT 2;
#   Ctrl+Alt+Shift+Esc ends it, Ctrl+Alt+F7 / F2 switch VTs
bench/farstation.sh client-logs                               # client log; host log in the guest
```

Rollback on Farstation: end the session (Ctrl+Alt+Shift+Esc), and optionally
`sudo apt-get remove intel-media-va-driver`. Nothing else is changed.

## Results (2026-11-25)

**Session 1:**
- Video worked on both monitors, and the seam drag and typing worked.
- Input froze for about a second, frequently.
- Cause: the client rescanned `/dev/input` every second on its forwarding
  thread, and closing an evdev node takes 15–50 ms on Farstation (×14
  unused devices).
- Fixed: rescans now run on inotify, on their own thread, and unused
  devices are remembered.

**Session 2** (after the fix), as the tester reported it: "much much better".

| | Result |
|---|---|
| Live window dragged across the seam and back, button held | works |
| Cursor across the seam, typing, focus | works |
| Frames received / decoded / shown | 1056 / 1056 / 1056; 0 lost, 0 incomplete, 0 decode errors |
| Guest commit → frame complete on Farstation | 10.9 ms median, 11.9 ms p95 |
| Guest commit → on screen (page flip) | 26.0 ms median, 31.6 ms p95, 46 ms worst |
| Decode + scale on Farstation | 3.8 ms median |
| KWin frame rate while moving the mouse | up to 60/s (only changes are repainted) |

The commit timestamps come from the host's `CLOCK_MONOTONIC`, corrected by the
PING/PONG offset (≈0.3 ms round trip).

**Session 3** (game mouse lock, refresh matched): "seemed to work good,
maybe a slightly perceptible sluggishness while the test game was running".

- `farpoint-wlclient --lock` was fullscreen on the left monitor, with Konsole
  on the right.
- Clicking locked the pointer, and the crosshair followed unaccelerated
  relative motion (≈660 events/s).
- Esc released the lock and closed the app; desktop navigation and typing
  in Konsole came back.
- The host set both farpoint outputs to the panels' refresh
  (`FARPOINT_IOC_SET_TIMING`: 59.951 Hz requested, EDID timing 59.952 Hz), and
  KWin switched to it with the layout kept.

| While the game ran (60 fps) | Result |
|---|---|
| Frames received / shown | 910 / 908 (2 replaced); 0 lost, 0 incomplete |
| Flip interval | 16.68 ms, steady |
| Guest commit → frame complete on Farstation | 10.8 ms median |
| Decode + scale | 3.9 ms |
| Guest commit → on screen | **32.1 ms, flat** (session 2, unmatched: 26.0 ms median) |

With matched rates, the phase between the guest's frame timing and the
panel's refresh no longer drifts. It sat at the worst point: frames arrived
just after the panel's latch, so each waited a full refresh (≈17.4 ms after
arrival). That's the sluggishness. The fix is phase locking (below).

## M2 exit evidence

| Handoff criterion | Result |
|---|---|
| Drag a live window across the seam and back with the button held | done (sessions 1–3) |
| Cursor, typing, focus | done |
| Game mouse lock | done (session 3) |
| Switch back to the dev machine and inspect logs | done: client log via `client-logs`, host log in the guest; per-second counters from both ends |

## Phase locking (2026-11-25)

With matched refresh rates, the offset between the guest's frame timing and
the client panel's refresh is fixed, wherever it happens to fall. Phase
locking steers it:

- **Client:** for each frame, measures how long before the monitor's next
  vblank it became ready to flip. Each second it sends
  `PHASE stream=S adjust_us=X`: 0.7 × the median wrapped error from a target
  margin, when that error is over 0.4 ms.
  - The target adapts. If more than 5% of flips miss their predicted vblank
    (the commit deadline is longer than assumed), it goes up 0.5 ms. After 10
    clean seconds it comes down 0.25 ms. Range 2–8 ms, starting at 3.5.
- **Host:** passes it on as `FARPOINT_IOC_ADJUST_PHASE`.
- **Driver:** adds it to that output's phase budget. Each vblank tick moves
  at most 0.5 ms of the budget into the timer's next interval, so the desktop
  sees steady vblanks.
  - When DRM restarts an idle vblank timer, the driver puts it back on the
    previous grid. Keeping vblanks permanently on (`offdelay_ms = -1`) was
    tried first and dropped the KMS test to 54.8 fps.

Checks:
- Driver, KMS level: +5 ms and −3 ms adjustments moved each output's commit
  phase by that amount.
- Guest closed loop on vkms: locked in ≈5 s, margin ≈6 ms, commit→flip
  39.7 → 19.5 ms, 0 missed flips after settling.
- The M1 KMS checks still pass.

**Session 4** (Farstation, the game on the left monitor). The tester said: "feels better!"

| While the game ran | Matched, no lock (session 3) | Phase locked |
|---|---|---|
| Guest commit → on screen, median / p95 | 32.1 / 32.2 ms | **19.6 / 19.8 ms** |
| Frame complete on Farstation | 10.8 ms | 10.8 ms |
| Decode + scale | 3.9 ms | 3.9 ms |
| Missed flips | n/a | 86 of 1310: 81 in the first 2 s while locking, then 5 |
| Settled margin on i915 | | 4.75–5 ms |

## Next (carried forward)

- **Faster lock at session start:** jump straight to the measured phase on
  the first correction instead of slewing at 0.7 gain (≈2 s of missed flips
  today).
- **M3:** GPU import + VAAPI encode on the RX 6800 in place of the guest's
  CPU readback and x264 (≈11 ms today).
