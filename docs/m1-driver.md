# M1: farpoint-drm in a disposable guest

Milestone 1 of the [handoff](handoff.md): a display-only DRM/KMS driver with
two labelled outputs, mode changes and hotplug, plus the simplest working
frame handoff to a userspace consumer. It is tested in a disposable Debian 13
guest that runs the dev machine's own kernel.

## Pieces

| Path | What it is |
|---|---|
| `driver/linux/farpoint_drm.c` | Kernel driver (GPL-2.0+). Structure follows VKMS for kernel 7.3. |
| `driver/linux/farpoint_drm_uapi.h` | Control interface and **frame handoff contract**, shared with userspace. |
| `tools/kmstest/farpoint_kmstest.cpp` | Stand-in for a compositor: page-flips a frame counter on every output. |
| `host/farpoint_capture.cpp` | First piece of the host service: consumes frames, logs timing per output, optional per-frame log. |
| `tools/wlclient/farpoint_wlclient.cpp` | Wayland test app: GLES2, fullscreen, moves between farpoint outputs; presentation-time feedback. |
| `tools/guest/guest.py`, `init.c`, `provision.sh` | The disposable test guest. |
| `tests/m1/m1_kms.sh` | KMS-level M1 scenarios (run inside the guest). |
| `tests/m1/session.sh`, `m1_compositor.sh` | Start KWin or Mutter in a real logind session; compositor scenarios. |
| `tests/m1/analyze_session.py` | Joins the app's log with the driver-side frame log (unit-tested in `tests/test_m1_analyze.py`). |

## Driver design

- **A faux device named `farpoint`** with N outputs (`num_outputs`, 1–4,
  default 2). Each output is its own primary plane, CRTC, virtual encoder and
  `Virtual-N` connector. The vblank is a software timer at the active mode's
  refresh (the kernel's `DRM_CRTC_VBLANK_TIMER_FUNCS`).
- **No rendering.** GEM is shmem-backed, so it accepts dumb buffers and
  imported dma-bufs, and never maps or touches pixels. Formats are XRGB8888
  and XBGR8888 only.
- **A generated EDID per output:** manufacturer `FPT`, product `0x0F01+n`, a
  stable serial `0xFA00000n`, name `FARPOINT-n`. Modes: 1920×1080@60
  (preferred), 2560×1440@59.95, 1680×1050, 1600×900, 1280×720, plus the
  established VGA modes. `Virtual` connectors get no EDID property by default
  in 7.3, so the driver attaches it explicitly; without it, compositors
  can't read monitor identity.
- **Hotplug:** the consumer sets each output's connected state. The driver
  re-runs detection of that connector (`drm_connector_helper_hpd_irq_event`),
  so every process sees the new status, and the desktop gets a connector
  hotplug uevent (`HOTPLUG=1 CONNECTOR=<id>`).
- **`allow_import` (test-only, default on):** off makes farpoint refuse
  dma-bufs from other GPUs, so a compositor must copy its frames into
  farpoint dumb buffers. The guest uses this to check pixels (see below).
- **Control device `/dev/farpoint-ctl`** (root only for now, one consumer at a
  time). It offers `INFO`, `SET_CONNECTED`, `GET_FRAME` (a dma-buf fd plus
  output, sequence, mode generation, format, pitch, modifier and timestamp)
  and `RELEASE`, with `poll()` for frame readiness.

### Frame handoff contract (summary; full text in the uapi header)

1. A frame is published from the plane update in the commit tail, after the
   commit has waited for the buffer's fences. Its contents are complete.
2. Each output holds at most one undelivered frame, and a newer commit
   replaces it. **The desktop never waits for the consumer.**
3. The driver keeps a delivered frame's framebuffer alive until `RELEASE`, with
   at most 8 held at once. It cannot stop the compositor from rendering into
   that buffer again after a newer flip, so `RELEASE` reports `superseded`
   when a newer frame was published on that output meanwhile. Consumers copy
   out quickly, then release.
4. A mode change bumps `mode_gen` and discards the undelivered frame.
5. If the consumer exits or dies, everything it held is released. Outputs stay
   connected and presentation continues.

A bounded "hold the flip until released" mode is deferred until bare-metal
measurements (M3) show torn frames in practice. M1 reports `superseded`
instead; no compositor run below produced a superseded or torn frame.

When a compositor exits, KMS keeps its last buffers on screen (both CRTCs stay
active), as with any DRM driver. Those buffers stay alive until the next
compositor's modeset, and while they are farpoint's own exports they hold
module references, so `rmmod` fails until the outputs are turned off
(`farpoint-kmstest --off`).

## Test guest

```sh
python3 tools/guest/guest.py prepare   # pinned Debian 13 cloud image (SHA-512 checked)
python3 tools/guest/guest.py up        # first boot provisions via cloud-init
python3 tools/guest/guest.py ssh 'uname -r'     # 7.3.4-1-cachyos, same as the host
python3 tools/guest/guest.py down | destroy
```

The guest has a render GPU: **virtio-gpu with virgl**, rendered by the host's
RX 6800 through QEMU's headless EGL display (`guest.py up --no-gpu` leaves it
out). Compositors render there and drive the farpoint outputs, the same
two-GPU arrangement as the real host. QEMU 11.1 segfaults in Mesa's EGL
teardown when it exits (after the guest is off). That's harmless, but
`guest.py` disables core dumps for QEMU so a 6 GB dump doesn't delay the next
start.

QEMU boots the **host kernel** directly. The host's module tree is shared
read-only over virtiofs, and a tiny static initramfs (`init.c`) mounts it at
`/usr/lib/modules/<release>`. So one `farpoint_drm.ko` build loads in the
guest now and on the dev host in M3. The serial console goes to
`build/guest/serial.log`, and SSH is forwarded on 127.0.0.1 only. Debian's own
6.12 kernel resets in a loop under this host's KVM before printing anything,
which is why the guest doesn't use it.

## Running the KMS-level checks

```sh
make -C driver/linux                       # on the host (clang/LTO, like the kernel)
python3 tools/guest/guest.py push build/driver/farpoint_drm.ko
tar -cf - host tools/Makefile tools/kmstest tests/m1 driver/linux/farpoint_drm_uapi.h \
  | python3 tools/guest/guest.py ssh 'mkdir -p farpoint && tar -C farpoint -xf - && make -C farpoint/tools'
python3 tools/guest/guest.py ssh 'sudo sh farpoint/tests/m1/m1_kms.sh /tmp/m1-kms'
```

## Results (2026-11-25, KMS level, no compositor)

| Scenario | Result |
|---|---|
| Load | Registers `card0` + `/dev/farpoint-ctl`; two `Virtual` connectors, distinct EDIDs, 1080p60 preferred; no kernel warnings |
| A. Both outputs at once, 11 s | Both at **60.00 fps**; decoded counters continuous: **0 gaps, 0 decode errors, 0 replaced, 0 superseded**; inter-arrival p50 16.67 ms, max ≤ 18.3 ms. Kernel and consumer counts agree (662 commits/662 published). Snapshot of each output saved: two distinct moving counters |
| A. Unplug output 2 at 4 s, replug at 8 s | `Virtual-2` reads disconnected while `Virtual-1` stays connected (seen by a non-master process); output 1 unaffected |
| B. Consumer `kill -9` mid-run | The producer kept flipping at **60.08 fps** through the kill (721 frames/12 s); a restarted consumer resumed immediately with continuous counters. With no consumer, frames aren't published (1323 commits / 1083 published) |
| C. Mode change to 1280×720 | `mode_gen` 1 → 3; 213 frames per output, 0 gaps, 0 errors |
| D. Unload | Clean; no BUG/WARNING/refcount messages |

**CPU readback (labelled):** M1's consumer maps each dma-buf and copies the
full 1080p frame, p95 ≈ 4–5 ms in the guest. That's a test-only path. M2
replaces it with a GPU import into the encoder.

## Running the compositor checks

```sh
# after the build and push steps above
for c in kwin mutter; do for m in copy import; do
  python3 tools/guest/guest.py ssh "sudo sh farpoint/tests/m1/m1_compositor.sh $c $m /tmp/m1/$c-$m"
done; done
python3 tools/guest/guest.py ssh 'tar -C /tmp/m1 -cf - .' | tar -C build/m1 -xf -
python3 tests/m1/analyze_session.py build/m1/kwin-copy/E          # copy mode: pixels + timing
python3 tests/m1/analyze_session.py build/m1/kwin-import/E --timing-only
python3 tests/m1/analyze_session.py build/m1/kwin-copy/G --frames frames-2.log
```

Each run starts the compositor in a logind session on tty2 (`session.sh`),
rendering on virtio-gpu. Then `farpoint-wlclient` (GLES2 on virgl, i.e. the RX
6800) goes fullscreen on a farpoint output while `farpoint-capture` reads every
frame from the driver side:

- **E:** the app moves output 0 → 1 → 0 → 1 every 4 s.
- **F:** the app is on output 1, which is unplugged at 4 s and replugged at 10 s.
- **G:** the consumer is killed with `kill -9` at 4 s and restarted at 6 s.

The app draws the same counter cells as `farpoint-kmstest`, tagged with the
output the compositor says it is on. The analyzer joins both logs on
`CLOCK_MONOTONIC`.

Two modes:

- **copy** (`allow_import=0`): the compositor copies into farpoint dumb buffers
  (KWin: XRGB8888; Mutter: XBGR8888 after its zero-copy and GPU-copy paths
  fail). Pixels can be checked. This is a CPU copy inside the compositor,
  labelled as such.
- **import**: the compositor hands farpoint its virgl render buffers directly,
  which is the real host's path. virgl keeps their contents on the host GPU,
  so the guest reads black or stale pages. **Timing and structure only.**
  Pixel checks of the import path happen on bare metal (M3).

## Results (2026-11-25, compositors)

KWin 6.3.6 and Mutter 48.7 (Debian 13); render GPU virgl → AMD Radeon RX 6800
(radeonsi); farpoint outputs at 1920×1080@60. Frame intervals are kernel commit
timestamps for every frame on an output while it is being repainted.

| | KWin copy | KWin import | Mutter copy | Mutter import |
|---|---|---|---|---|
| Enumerates both outputs with EDID identity | yes (`FPT FARPOINT-1/2`) | yes | yes (`FPT 27"`) | yes |
| E: app frames decoded on the driver side | 955 of 961, both outputs | n/a | 948 of 954, both outputs | n/a |
| E: frame interval p50 / p99 / max (ms) | 16.67 / 16.75 / 30.4 | 16.67 / 16.75 / 30.4 | 16.67 / 16.74 / 16.8 | 16.67 / 16.72 / 16.9 |
| E: move, request → first app frame on new output | 58–74 ms | n/a | 47–87 ms | n/a |
| E: frames lost per move | 2 | n/a | 2 | n/a |
| F: compositor drops the unplugged output | yes, ≈50 ms | yes | yes, after its 3 s hotplug debounce (it keeps rendering to the output until then) | yes |
| F: app back on screen on the other output | +76 ms, 3 frames lost | 4 discarded | +39 ms, 3 frames lost | 4 discarded |
| F: on replug | output re-added; KWin moves the app back to it | same | output re-added after 3 s; the app stays where it is | same |
| G: consumer `kill -9` | compositor and app unaffected (60 presented/s, max interval 16.67 ms); restarted consumer: 242 consecutive frames | same, timing only | same, 242 consecutive frames | same, timing only |
| Torn frames / superseded releases | 0 / 0 | n/a / 0 | 0 / 0 | n/a / 0 |
| Unload after the run | clean, no kernel warnings | clean | clean | clean |

Notes on the table:

- **"Frames lost per move"** are app frames that never reached any output
  during the switch. 2–4 more per run show up on the old output for a frame
  after the compositor has already announced the new one (`wl_surface.enter`).
  These are moves in transit, not misroutes.
- **The 30 ms maximum** in the KWin runs is one skipped refresh at a move.
  Outside moves, KWin's maximum is 16.8 ms.
- **Mutter debounces hotplug by 3 s** by design: its log shows
  `on_udev_hotplug` followed by `hotplug_timeout` 3.0 s later. KWin reacts
  within ≈50 ms to the same uevent.
- **Neither compositor scanned out the app's buffer directly** (zero-copy 0 in
  presentation feedback): both composite.
- **Mutter's output description** is vendor plus size, not the EDID monitor
  name, so tools identify farpoint outputs by the connector's EDID serial in
  sysfs.

## Still open (carried to later milestones)

- Pixel verification of the **import path**, and torn-frame behaviour under
  real load, on bare metal with the RX 6800 (M3). The guest can't read virgl
  buffer contents.
- A real GPU import in the consumer instead of the labelled CPU readback (M2).
