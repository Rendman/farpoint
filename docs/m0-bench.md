# M0: bench inventory and direct baseline

Milestone 0 of the [handoff](handoff.md): record the bench, observe what the KVM
switch does, and measure the direct-attached baseline with a repeatable scene.
Everything here is read-only on both machines, except that `--set-mode` changes
the dev monitors' modes temporarily and restores them afterwards.

The curated manifest is [bench/manifests/bench.json](../bench/manifests/bench.json).
Unknowns are written as `{"unknown": "..."}` and are listed under
[Status](#status) below.

## Tools

| Tool | Purpose |
|---|---|
| `bench/inventory.py --role dev\|client` | OS, kernel, CPU/RAM, GPUs + kernel driver + VAAPI decode/encode, GL/Vulkan driver, DRM connectors + EDID identity, active desktop layout (kscreen-doctor or xrandr), NICs, HID/hub USB tree. Standard library only. |
| `bench/kvm_observe.py` | Polls connectors, EDIDs, mode lists and HID/hub USB devices every 50 ms; snapshots the desktop layout after changes settle. Writes `events.jsonl` + `summary.json`. |
| `build/bench/farpoint-scene` | Deterministic test pattern (frame-index motion, readable frame counter, dark gradient, 1-px chroma detail, input flash patch, adjustable GPU load) that logs each frame's timing to CSV. Build: `make -C bench/scene`. |
| `bench/baseline.py run` | Runs one fullscreen scene per display concurrently, N runs per load level, redacts identifiers, analyzes, and aggregates. `--set-mode` switches KDE display modes for the run. |
| `bench/analyze_frames.py` | Frame-pacing metrics from one CSV: mean FPS, interval median/p95/p99/max, 1% and 0.1% lows, missed refreshes, GPU and CPU-submit time. |
| `bench/camera_latency.py` | Input-to-photon median/p95 and added delay from camera frame annotations. |
| `bench/farstation.sh` | Runs the inventory, KVM observer and network benchmark on Farstation over one shared SSH connection. |
| `bench/netbench.py` | iperf3 stand-in (standard library only): UDP RTT, TCP throughput both ways, paced UDP streams with loss/reorder/jitter. |

Privacy: hostnames, MACs and EDID/USB serial numbers are stored only as short
SHA-256 digests. Non-HID USB devices are counted, never identified, to keep
Horizon/VDI peripherals out of the record.

## Procedures

### 1. Inventory

```sh
python3 bench/inventory.py --role dev -o bench/manifests/dev-$(date -u +%Y%m%d).json
bench/farstation.sh inventory 30       # prompts once for the farpoint-dev password
```

The KVM disconnects the monitors from whichever machine is not selected, so
Farstation only sees its monitors while it is switched in. Enter the password,
then switch the KVM to Farstation within the 30-second delay. Switch back after
the collection finishes and check `connectors` in the output.

Over SSH the Farstation account may not be authorized for the X display, so
`active_layout` can come back unknown. In that case, copy `bench/inventory.py`
to Farstation and run it from a terminal inside the desktop session:
`python3 inventory.py --role client -o client.json`.

### 2. KVM switch observation

Start both observers from the dev machine, then switch the KVM away and back at
least five times. Hold each side for about 10 s, and include one switch made
while a mouse button is held.

```sh
python3 bench/kvm_observe.py --duration 300 --out bench/results/$(date -u +%Y%m%dT%H%M%SZ)-kvm-dev &
bench/farstation.sh kvm-observe 300
wait
```

Read each `summary.json` for the following:
- Disconnect/reconnect counts and disconnected time per connector.
- `all_edids_retained` and `all_modes_retained`.
- USB detach episodes: which input devices dropped, and for how long.
- `distinct_layouts` and `final_layout_matches_initial`: whether the desktop came back with the same modes and positions.

Copy the findings into `kvm` in `bench.json`.

### 3. Direct scene baseline

Keep your hands off the input devices; Escape aborts a scene. Each condition is
two load levels × 3 runs × 60 s, about 6.5 minutes. Displays 0 and 1 are DP-2
and DP-1 (see `bench.json`). Results go to `bench/results/<utc>-<condition>/`.

```sh
make -C bench/scene
# A. Dual 1080p60: the handoff's starting comparison
python3 bench/baseline.py run --displays 0 1 --load 0 --load 450 --condition direct-dual-1080p60 \
    --set-mode DP-1=1920x1080@60 --set-mode DP-2=1920x1080@60
# B. 1440p120 primary (DP-1) + 60 Hz secondary (DP-2)
python3 bench/baseline.py run --displays 0 1 --load 0 --load 450 --condition direct-1440p120-plus-60 \
    --set-mode DP-1=2560x1440@120 --set-mode DP-2=2560x1440@60
# C. Dual 1440p60: what Farstation drove in the earlier prototype's physical trials
python3 bench/baseline.py run --displays 0 1 --load 0 --load 450 --condition direct-dual-1440p60 \
    --set-mode DP-1=2560x1440@60 --set-mode DP-2=2560x1440@60
```

Load 450 adds about 2.6 ms of GPU time per display at 1440p and about 1.5 ms at
1080p on the RX 6800. It is pure shader arithmetic, which stands in for a busy
game but is not one; a real 3D title remains a separate comparison. The interval
metrics measure the host's render/present cadence, not photons.

### 4. Input-to-photon (camera)

Equipment: a phone slow-motion mode (a Pixel records 120 fps, 8.3 ms per frame).
The analysis measures the real capture rate from the on-screen refresh clock.

1. Start the scene on the primary monitor at its normal mode:
   `build/bench/farpoint-scene --display 1 --duration 600 --label camera`
   (if it opens on the wrong monitor, use `--display 0`; Escape quits).
2. Lean the phone on something so it can't move, framing the black flash
   square, the 8-cell yellow refresh clock to its right, and a patch of desk
   next to the mouse.
3. Start recording. **First tap a pen firmly on the desk in view 5 times,
   about a second apart** (sync taps: visible and audible at the same instant).
   Hold the pen close to its tip, or drop a coin from a few centimetres: a pen
   held at the top keeps pivoting after the tip lands, which blurs the landing.
   Then click the mouse about 20 times, a second or so apart. Keep the room
   quiet; the click sound is the press timestamp.
4. Copy the video to the dev machine (USB cable into the PC itself, not the
   KVM, then Dolphin), e.g. into `bench/results/camera/`.
5. Analyze:

   ```sh
   python3 bench/camera_extract.py probe VIDEO --out DIR       # preview.png: choose regions
   python3 bench/camera_extract.py sync VIDEO --out DIR --roi X,Y,W,H --until-frame N --tile 360
   #   each tap's landing frame (from DIR/sync/tap-NN.png, or where motion in
   #   the ROI stops) minus its audio_frame is the offset; average the taps
   python3 bench/camera_extract.py extract VIDEO --out DIR --patch ... --clock ... --press ... \
       --refresh 120 --press-audio --before 20 --av-offset-frames OFFSET --av-calibrated
   python3 bench/camera_latency.py DIR/latency.csv --refresh 120
   ```

How it works: the flash square's first lit frame is the photon time. The mouse
switch's click in the soundtrack is the press time (the finger's movement is
not visible enough on video). The clock strip is located in every frame to
cancel handheld shake, and its cell sequence gives the true camera frame rate.
Phone audio and video are not exactly in sync, so the sync taps measure that
offset. Slow-motion files map playback time to frames at the *stored* frame
rate (frame count ÷ duration, e.g. 30.017 fps, not 30). Using exactly 30
produces a false drift of several frames over a long clip.

The flash square is at the bottom of the screen, so each measurement includes
nearly a full scanout (~8 ms at 120 Hz). Keep it there for streamed runs so the
comparison stays matched.

## Status

Updated 2026-11-24.

| Item | State |
|---|---|
| Dev inventory | **Done.** [dev-20261124.json](../bench/manifests/dev-20261124.json) |
| Monitor identity | **Done.** Two identical AW2725DM with distinct EDID serials, seen identically on both machines (EDID passthrough). Connector names are crossed between machines |
| Scene, analyzer, runner, mode switching | **Done.** 18 unit tests pass (`python3 -m unittest discover -s tests`); 8-s dual fullscreen smoke at 1440p120 shows 120/120 fps, 0 missed refreshes |
| Client inventory | **Done.** [client-20261124.json](../bench/manifests/client-20261124.json): KVM on Farstation, both monitors' EDIDs, USB tree. GL and desktop layout are unknown over SSH. Hardware decode is unverified: no system VAAPI driver, and `farpoint-dev` can't open the render node |
| KVM switching behaviour | **Done.** 9 cycles observed on both machines: EDIDs and modes retained every time, dev layout restored every time; keyboard/mouse usable ~3.6 s (dev) / ~3.9 s (Farstation) after the monitors connect. See `kvm` in `bench.json` |
| KVM make/model and port assignment | **Done.** VPFET VP-SW223; port 1 = dev machine, port 2 = Farstation |
| Direct baselines A/B/C | **Done.** See [Direct baseline results](#direct-baseline-results) |
| Camera latency baseline | **Done.** Click-to-photon median 33.1 ms, p95 37.5 ms (240 fps, 34 clicks); see [Camera latency](#camera-latency-direct-baseline) |
| Network path, RTT, throughput | **Done.** 941 Mb/s each way; UDP streams to 200 Mb/s lossless; RTT median 1.0 ms. See [Network](#network) |
| Client 1440p >60 Hz capability | **Unknown** |

## Direct baseline results

Recorded 2026-11-24/25 on the dev machine (RX 6800, KWin Wayland, Mesa 26.2.6)
with the scene fullscreen on both AW2725DM monitors at once, vsync on. Each row
is the median of 3 × 60-s runs; the first 2 s of each run are discarded. Raw
CSVs and per-run metrics are under `bench/results/<stamp>-direct-*`.

| Condition | Load | Display | Mode | FPS | Interval median / p95 / p99 (ms) | 1% low | GPU median / p95 (ms) | Missed refreshes |
|---|---|---|---|---|---|---|---|---|
| A dual 1080p60 | 0 | DP-2 | 1920×1080@60 | 60.00 | 16.666 / 16.696 / 16.732 | 59.47 | 0.023 / 0.023 | 0, 0, 0 |
| | 0 | DP-1 | 1920×1080@60 | 60.00 | 16.666 / 16.693 / 16.729 | 59.58 | 0.067 / 0.068 | 0, 0, 0 |
| | 450 | DP-2 | 1920×1080@60 | 60.00 | 16.666 / 16.697 / 16.733 | 59.57 | 1.449 / 1.952 | 0, 0, 0 |
| | 450 | DP-1 | 1920×1080@60 | 60.00 | 16.667 / 16.690 / 16.719 | 59.62 | 1.808 / 2.092 | 0, 0, 0 |
| B 1440p120 + 60 | 0 | DP-1 | 2560×1440@120 | 120.00 | 8.333 / 8.371 / 8.398 | 118.50 | 0.037 / 0.037 | 0, 0, 0 |
| | 0 | DP-2 | 2560×1440@59.95 | 59.95 | 16.680 / 16.711 / 16.745 | 59.52 | 0.037 / 0.112 | 0, 0, 0 |
| | 450 | DP-1 | 2560×1440@120 | 119.98 | 8.334 / 8.366 / 8.392 | 118.33 | 2.565 / 3.189 | 0, 0, 0 |
| | 450 | DP-2 | 2560×1440@59.95 | 59.94 | 16.682 / 16.716 / 16.752 | 59.49 | 2.564 / 3.048 | 0, 0, 0 |
| C dual 1440p60 | 0 | DP-2 | 2560×1440@59.95 | 59.95 | 16.681 / 16.713 / 16.752 | 59.43 | 0.037 / 0.037 | 0, 0, 0 |
| | 0 | DP-1 | 2560×1440@59.95 | 59.95 | 16.680 / 16.706 / 16.738 | 59.51 | 0.112 / 0.113 | 0, 0, 0 |
| | 450 | DP-2 | 2560×1440@59.95 | 59.95 | 16.681 / 16.709 / 16.743 | 59.45 | 2.565 / 3.057 | 0, 0, 0 |
| | 450 | DP-1 | 2560×1440@59.95 | 59.95 | 16.681 / 16.708 / 16.746 | 59.45 | 2.893 / 3.234 | 0, 0, 0 |

Findings:

- **Direct presentation is clean.** Every run stayed locked to the display's
  refresh with no missed refreshes, and p95 intervals within 0.5% of nominal.
  This is the bar for the streamed runs: any missed refresh or wider spread on
  the host in a streamed run is overhead Farpoint added.
- **There is no 60.00 Hz mode at 1440p.** The nearest is 59.95 Hz (the EDID's
  preferred timing). A client presenting 60.00-FPS streams on these monitors
  will drift against the panel. the earlier prototype measured ~59.950 Hz client refresh
  and suspected exactly this cadence mismatch in its stutter.
- **SDL's display order is not stable.** After a mode change, index 0 became
  DP-1. Results are labelled by EDID serial, the same rule Farpoint must follow.
- **GPU time per display differs for identical work.** DP-1's scene often costs
  more than DP-2's (1.81 vs 1.45 ms at 1080p60 loaded). This is probably shared-
  GPU scheduling or clocks; it didn't affect pacing.

What this baseline doesn't cover: photons (needs the camera), a real 3D game,
and the encode/decode engines, which are idle here. Load 450 is shader
arithmetic only.

## Camera latency (direct baseline)

Recorded 2026-11-24. Scene on DP-1 at 2560×1440@120 (flash square at the
bottom-left), mouse (Corsair Nightsword) through the KVM's USB, KWin Wayland.
Pixel slow motion, phone propped up; capture rate measured from the on-screen
clock: **240 fps** (4.17 ms per frame). Results: `bench/results/camera/direct-2/`
(`analysis.json`, `latency.csv`, `frames.csv`; the 574 MB video is not
committed).

| | Value |
|---|---|
| Flashes detected | 35 |
| Valid click/flash pairs | 34 (1 rejected: its sound came after the flash, so it wasn't the press) |
| **Click → first lit frame** | **median 33.1 ms, p95 37.5 ms**, range 28.7–38.7 ms |
| Measurement resolution | 4.17 ms (one camera frame) |

The ~10 ms spread is expected. A click lands at a random point in the 8.3 ms
refresh cycle, and the square is at the bottom of the screen, so each value
includes nearly a full scanout.

**Audio/video correction: 5.22 frames (21.8 ms), estimated rather than
directly calibrated.** The phone's video lags its soundtrack. Five pen taps
gave a consistent visible stop 5.22 ± 0.12 frames after each tap's sound, and
the average hand motion lined up on the 34 click sounds shows a small blip at
the same lag. Both signals are indirect: the pen was held at the top and may
pivot after the tip lands, and the finger is barely visible. They agree,
though, and the corrected result is physically plausible: one frame of input
wait, render, composite and bottom-of-screen scanout at 120 Hz comes to
roughly 25–40 ms. Uncorrected, the median would be 54.9 ms. A drop-a-coin sync
(procedure 4) would turn the estimate into a direct calibration.

Streamed runs must use the same scene position, refresh rate, mouse path and
phone mode, with their own sync taps. The handoff target is then p95 added
delay ≤ 16.7 ms (two refreshes at 120 Hz) over this baseline.

### Earlier recording (superseded)

The first recording (`direct-1`: 120 fps, handheld, no sync taps) gave a
consistent 51.6 ms median before any audio/video correction. It's kept for
reference only. It showed that the finger's movement is invisible on video,
that click sounds are a reliable press marker, and that slow-motion files must
be mapped at their stored frame rate (30.017 fps there), not exactly 30.

## Network

Recorded 2026-11-25 with `bench/farstation.sh net`: a `netbench.py` server on
Farstation for 180 s and the client on the dev machine, over the wired LAN
(dev machine → Farstation, same subnet, both 1 Gb/s full
duplex, MTU 1500). Results: `bench/results/20261125T012041Z-net/`.

| Test | Result |
|---|---|
| TCP, dev → Farstation / Farstation → dev | 941.3 / 941.1 Mb/s (gigabit line rate) |
| UDP RTT, 1000 × 2 ms apart | median 1.011 ms, p95 1.052, p99 1.070, min 0.121, max 1.134; 0 lost |
| ICMP ping, 100 × 0.2 s apart | min 0.097, avg 0.852, max 0.975 ms; 0 lost |
| UDP streams dev → Farstation, 1200-byte datagrams | 20, 50, 100, 200 Mb/s: 0 loss, 0 reordering, 0 duplicates; jitter ≤ 0.1 ms; max gap 6.8 ms at 20 Mb/s, ≤ 0.73 ms otherwise |

Findings:

- **Bandwidth is not a constraint.** Two 1440p streams at typical streaming
  bitrates (20–100 Mb/s each) leave most of the link free, with no loss.
- **The round trip has an idle-wakeup cost.** The minimum is ~0.1 ms, but
  sparse packets typically take ~1.0 ms. That's likely the Celeron's CPU power
  states or the Realtek NICs' interrupt moderation. Input events are sparse,
  so each may pay ~0.9 ms. It's small against the 16.7 ms budget, but it's
  fixed overhead worth revisiting (busy-polling, coalescing settings) once
  end-to-end latency is measured.
- The one 6.8 ms gap at 20 Mb/s fits the same cause: the receiver idles
  between widely spaced packets.

The server exits by itself after 180 s; nothing is installed on Farstation.
