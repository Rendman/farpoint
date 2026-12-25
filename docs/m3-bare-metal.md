# M3: bare-metal accelerated path

Milestone 3 of the [handoff](handoff.md): farpoint-drm on the dev workstation
itself, with the desktop rendering on the RX 6800 and the host service
encoding on the same GPU. Farstation operates the real dev desktop.

## Frame path

| Stage | M2 (guest) | M3 (dev host) |
|---|---|---|
| Compositor → farpoint | KWin copies into dumb buffers | KWin 6.8.3 on amdgpu hands farpoint its buffers (dma-buf import) |
| Host read + convert | **CPU** readback ≈5 ms + swscale | dma-buf → VAAPI surface, RGB→NV12 on the GPU's video processor (`host/gpu_encode.h`); no CPU readback |
| Encode | **CPU** x264 ≈6 ms | h264_vaapi, ≈3 ms |
| Commit → sent | ≈11 ms | **6–8 ms** |

`farpoint-host --encoder auto` picks VAAPI when the render node can encode
H.264, and otherwise falls back to x264, with a log line saying so. The
conversion finishes (`vaSyncSurface`) before the farpoint frame is released,
so the buffer is copied before the compositor can reuse it.

**Self-test without the driver** (`farpoint-gpuenc-test`, RX 6800):
- 300 frames rendered into GBM buffers, then imported, converted, encoded,
  decoded and checked: 0 counter mismatches, and forced keyframes honoured.
- Convert 0.46 ms p50 / 0.58 ms p95; encode 2.83 ms p50 / 3.21 ms p95.
- During a live session, conversion p95 rises to 3.5–6 ms while sharing the
  GPU with KWin.

## Running it (recoverable by design)

```sh
sudo sh bench/m3-host.sh start   # insmod start_connected=0 + farpoint-host --encoder vaapi --hotplug-session
# Farstation: bench/farstation.sh client-deploy, then farstation-run.sh (waits for the KVM)
sudo sh bench/m3-host.sh stop
```

- **Nothing is installed or persistent:** no module install, no boot config.
  A reboot always reverts, and the kernel stays tainted until then.
- **Outputs start disconnected**, and `--hotplug-session` connects them only
  for the duration of a session. Loading the module did not change the
  desktop (verified).
- **Unloading:** KWin keeps the farpoint card open while the desktop runs, so
  the module cannot be unloaded until KWin releases it. It stays loaded and
  idle, with no outputs, until reboot.
- **Test guest:** it must not run with `--lan` at the same time, because both
  use port 47100.

## Results (2026-11-25)

**Session 1:**
- The real KDE desktop moved onto the two virtual monitors when the KVM went
  to Farstation, and worked.
- The tester said: "performance was good. The desktop configuration was off,
  but not badly": all windows were stacked on the left monitor, and could be
  moved to the right.
- Right monitor: commit→screen **15.6 ms**.
- Left monitor (60 fps the whole time): stuck at **34.4 ms**, with 1887 of
  2622 flips late.
- Cause: a presenter trap. After one late flip, each next frame waits for
  the pending flip (KMS allows one in flight), is committed just after a
  vblank, and misses the next one too. The phase loop misread those as
  deadline misses and drove its margin to the 8 ms maximum.

**Fix:**
- Only prompt commits count as deadline misses.
- A frame that was blocked behind a late flip during continuous streaming
  is dropped, which resynchronises the pipeline.

**Session 2:**

| | Left (60 fps) | Right (mostly idle) |
|---|---|---|
| Commit → sent (host) | 8.1 ms | 8.6 ms |
| Commit → frame complete on Farstation | 8.4 ms | 8.9 ms |
| Decode + scale (Jasper Lake) | 3.9 ms | 3.9 ms |
| **Commit → on screen** median / p95 | **15.4 / 15.7 ms** | **16.1 / 16.1 ms** |
| Missed flips | 5 of 1422 | 1 of 99 |
| Late-flip drops | 11 in 24 s | 2 |
| Lost / incomplete frames | 0 / 0 | 0 / 0 |

M0 baseline for scale: direct click-to-photon was 33.1 ms median. That covers
input, the app, the compositor and the panel. The figures above cover only
what Farpoint adds after the compositor commits.

## Display identity and native resolution

During a session, each virtual monitor presents itself as the Farstation
monitor it streams to. That is the same physical Dell AW2725DM the desktop
knows from direct attachment, so KDE applies its saved arrangement and puts
windows back where they were.

**How KWin 6.8 decides** (from its source):
- It matches a monitor to its saved settings by an identifier made only from
  EDID bytes 8–17: manufacturer, product, serial, week and year
  (`DEL 53663 842224218 19 2026 0`).
- Window positions are remembered per monitor layout. The layout key covers
  each monitor's identifier, its serial text and its geometry. Both need to
  match for windows to return to their places.
- If the saved mode (here 2560×1440 @ 120 Hz) is not offered, KWin uses the
  fastest mode at the native resolution. It keeps the saved mode as the
  desired one, so the directly attached Dells come back at 120 Hz.

**What changed:**
- **Driver:**
  - `FARPOINT_IOC_SET_IDENTITY` copies EDID bytes 8–17, the screen size,
    gamma and chromaticity, and the name and serial text of a client EDID.
    Timings stay the driver's own.
  - `FARPOINT_IOC_SET_MODE` takes a full modeline as the preferred timing.
  - The EDID offers one timing per size, so the preferred mode is also
    KWin's choice.
- **Client:** each `MONITOR` line also carries `modeline=` (its KMS mode)
  and `edid=` (the base block, in hex).
- **Host:**
  - Applies the identity, then the mode, and only then connects the output.
  - On a driver without the new calls, it logs a warning and falls back to
    the 1080p timing.
  - `--bitrate` is now for 1080p and scales with the pixel count:
    20 → 36 Mb/s at 2560×1440.
  - With `--hotplug-session`, outputs go back to the farpoint identity when
    disconnected.
  - `--no-identity` and `--1080p` restore the previous behaviour.
- **Result:** the desktop renders at 2560×1440 @ 59.951 Hz, the panels' own
  timing (241.5 MHz CVT-RB), and Farstation shows it 1:1 with no scaling.

**Checks** (test guest, new module):
- `tests/m3/identity_test.py` with a synthetic EDID and with a Dell
  AW2725DM EDID: 18/18 each.
  - The connector's EDID carries the Dell identity, name `AW2725DM` and
    serial text, with a valid checksum.
  - 2560×1440 is listed first and only once.
  - The other output is untouched.
  - Reset restores the identity, and `SET_TIMING` still works.
  - Bad EDIDs and modes are refused.
- `tests/m3/identity_session.py`: the real host with a stand-in client
  sending a Dell `MONITOR` line. Result: a 2560×1440 stream, the output
  connected with the Dell identity, then disconnected and reset after the
  session.
- The M1 KMS checks still pass: 0 counter gaps or decode errors across
  unplug, consumer kill and mode change.

**Session 3** (workstation, new module, 93 s). The tester reported:
- "windows seem to retain their positions"
- "looks sharp, no issues there"
- "dragging windows seems good, no hiccups or other lag spikes"

What the logs and KDE showed:
- KDE gave the virtual monitors the same output IDs as the Dells, at the same
  positions (0 and 2560) and scale 1.
- After the session, the Dells came back at 2560×1440 @ 120 Hz. The saved
  config still holds the 120 Hz modes under DP-1 and DP-2.

| 2560×1440 @ 59.951, 36 Mb/s | Left (busy) | Right |
|---|---|---|
| Frames decoded / lost / incomplete | 4238 / 0 / 0 | 1656 / 0 / 0 |
| Host encode p50 / convert p95 | 4.8 / 5.9 ms | 4.9 / 6.0 ms |
| Commit → frame complete on Farstation | 10.3 ms | 11.4 ms |
| Decode + convert (Jasper Lake, no scaling) | 5.2 ms | 5.0 ms |
| **Commit → on screen**, per-second medians: p50 / p95 | **20.1 / 20.7 ms** | **22.0 / 24.6 ms** |
| Missed flips / late-flip drops | 45 / 83 of 4238 | 22 / 44 of 1656 |

- 1.78× the pixels of 1080p costs about 5 ms of commit→screen (15.4 → 20.1
  ms). About 2 ms is the larger access units on the wire, and the rest is
  encode and decode.
- Ways to win it back: a higher bitrate cap with slices, so the client can
  decode while packets arrive; or HEVC, which Jasper Lake decodes.

## Copy evidence: what KWin hands farpoint

**From KWin 6.8's source** (`EglGbmLayerSurface::createSurface`), for an
output on a device other than the rendering GPU, KWin tries three modes in
order:
1. **Direct import:** only when both devices share a render node.
2. **GPU copy:** only when the display device has a render device of its own.
3. **CPU copy (`importWithCpu`):** `glReadnPixels` of the whole frame into a
   dumb buffer on the display device, on KWin's compositing thread, before
   the commit.

farpoint-drm has no render node, so it gets the CPU copy. The host's
"no CPU readback" holds for farpoint's side. Across the whole path, though,
each frame has one CPU-side copy, made by KWin (confirmed at runtime, below).

**Cost** (`farpoint-readback-bench`, the same operation on the RX 6800):
- 2560×1440: 1.4 ms per frame (render plus readback); 0.35 ms for a
  finished frame alone.
- 1920×1080: 0.8 ms.
- This time comes before the commit, so it is not in the commit→screen
  figures above. It does count in click-to-photon.

**Runtime confirmation (2026-11-25):**
- The driver flags each delivered frame `FARPOINT_FRAME_IMPORTED` when its
  framebuffer is a dma-buf from another device, and the host logs `origin`
  for each new buffer.
- In a live session at 2560×1440, every buffer KWin handed farpoint was
  `farpoint_dumb`: three per monitor, linear, pitch 2560×4. That confirms
  the CPU copy.
- `tests/m3/origin_check.cpp` (test guest) checks the flag both ways. A
  farpoint dumb buffer stays clear, and a virtio-gpu buffer PRIME-imported
  into farpoint is flagged.
- An earlier attempt read the dma-buf's exporter name from fdinfo. It is
  `drm` for every buffer, so it can't tell them apart.

**Removing the copy** would need farpoint to accept GPU-copied buffers, by
exposing a render device to KWin. That is a design question, not a fix.

## Camera click-to-photon (2026-11-25)

Method:
- M0's method, with the scene's flash square on the left monitor at
  2560×1440 @ 59.95 Hz in both conditions.
- Direct: the Dell attached to the dev machine.
- Streamed: the Dell on Farstation, with the mouse on Farstation, so every
  click crosses the whole path.
- Three clips per condition, 20 clicks each, 240 fps (239–240 measured over
  whole clips from the refresh clock).
- Presses come from the click sound, with M0's audio/video offset of 5.22
  frames. The offset cancels in the added delay.
- Results are in `bench/results/camera/m3-*` (videos not committed) and
  `m3-latency-clean.csv`.

Analysis notes:
- The fixed 240 fps replaces the tool's per-click clock estimates. At 60 Hz
  each clock cell lasts four camera frames, and the per-click estimates
  ranged from 181 to 277 fps.
- The press search window is 40 frames, so long streamed clicks aren't cut.
- 6 of 112 trials fell outside 0.5–1.6× their condition's median and were
  dropped as misdetected sounds: 13, 15, 27 and 28 ms (faster than 60 Hz
  allows), and 135 and 142 ms (direct, more than double the median).

| | Direct, 59.95 Hz | Streamed | Added |
|---|---|---|---|
| Trials | 55 | 51 | |
| Median | 58.3 ms | 83.5 ms | **+25.2 ms** |
| p95 | 66.4 ms | 110.9 ms | **+44.5 ms** |
| Per clip (medians) | 56.1 / 58.8 / 60.0 | 78.3 / 90.1 / 84.7 | |

- **Median:** the added 25 ms matches the measured pipeline. Commit→screen
  was 21–25 ms during these clips, plus input forwarding and KWin's copy.
- **Target:** the handoff's two-refresh limit is 33.4 ms added at p95. That
  is **not met**.
- **Cause of the tail:** the host's per-second logs from the session show
  frames delayed by whole refreshes.
  - Per-second maximums of 39, 56, 72 and 89 ms, which is 22 ms plus 1–4
    refreshes.
  - Commit→sent p95 over 30 ms in about a third of all seconds (worst 54
    ms), against a 12 ms median.
  - In those seconds, the RGB→NV12 conversion p95 reached 20 ms and the
    encode p95 28 ms.
  - The radeonsi video processor converts with shaders on the graphics
    queue, which KWin and the scene also use. The client's phase target
    climbed to its 8 ms limit trying to absorb the misses.
- M0's direct baseline at 120 Hz was 33.1 ms, so the dev machine's direct
  latency also roughly doubles at 60 Hz.

## Latency tail: a periodic H.264 encode stall (2026-11-25)

`farpoint-gpuenc-test --load` runs the host's GPU frame path without a session:
- 2560×1440, one encoder per stream on its own thread;
- frames paced at 59.951 Hz (or unpaced), with busy content;
- `--log-slow MS` prints every encode slower than MS.

**In isolation:**
- Conversion takes 0.2 ms (max 2 ms). Its 20 ms stalls in the live session
  come from sharing the GPU with KWin.
- Encoding takes 4.5 ms, but **5 consecutive frames in every 256 take 15.8
  ms**.

**What the stall is:**
- It shows in `strace`: the job is submitted at once, and the
  `DRM_IOCTL_SYNCOBJ_WAIT` for its fence takes 15.8 ms instead of 4.4 ms.
- It slows each job about 3.4× (1080p: 2.75 → 8.9 ms), so the hardware runs
  slower; no extra work is being done.
- It follows the encode session's own job count:
  - A tiny second encoder interleaved with it is neither slowed nor
    advances the count.
  - The count continues across processes. Each 300-frame run moves the
    window back by 46, which is 302 mod 256, presumably because a new
    session reuses the same firmware session slot.
- It doesn't depend on content (flat or busy), codec (HEVC also stalls),
  rate control (CBR, VBR), GOP length, `quality` (0, 1, 4), `coder`
  (CABAC or CAVLC), profile, or the GPU power level (`auto` or `high`,
  `bench/vcn-stall-test.sh`).
- Pacing doesn't matter, and two streams each stall on their own cadence.

**Effect:**
- Each monitor's stream loses about 2% of frames by one refresh, which
  matches the per-second tails in the camera session.
- With both monitors streaming, about 4% of all frames are affected.

The cause is below FFmpeg, in Mesa's radeonsi VCN encoder or the VCN
firmware. That is not fixable in Farpoint.

## Conversion tail fixed (2026-11-25)

**Cause:**
- farpoint-drm exported a new dma-buf for every delivered frame.
- So the host imported its source again every frame. amdgpu rebuilt the
  GPU mapping of 14.7 MB of system memory each time, and the
  RGB→NV12 wait grew to 13–18 ms at p99.
- One frame thread also converted both outputs in turn.

`farpoint-gpuenc-test --load --source sysmem` reproduces farpoint's buffers:
memfd pages, a new udmabuf per frame. Two 1440p streams:

| Source buffers | Conversion p50 / p95 / p99 / max |
|---|---|
| New dma-buf every frame (as before) | 2.4–5.4 / 3.5–6.7 / 13–14 / 15–18 ms |
| Same dma-buf per buffer, import cached | 1.3 / 1.4 / 1.5 / 1.6 ms |

**Changes:**
- **Driver (`fp_export`):** each buffer's export is cached on the GEM
  object, as `drm_gem_prime_handle_to_fd()` does, while it has handles. A
  buffer comes back as the same dma-buf (same inode) while the compositor
  holds it, and the contract now says so.
  - A framebuffer left on screen keeps that dma-buf, and with it a module
    reference, until the output is turned off. The M1 KMS script now runs
    `kmstest --off` before `rmmod`, as `m3-host.sh stop` already did.
- **Host:**
  - `GpuEncoder` caches imported source surfaces by dma-buf inode and
    layout, up to 8.
  - Each output has its own convert thread. The frame thread only hands
    frames over, newest first.
  - `--trace PATH` writes per-frame stage times as CSV, on by default in
    `m3-host.sh`.
- **Tests:** `tests/m3/origin_check.cpp` also checks dma-buf identity: the
  same buffer gives the same inode, and a new buffer a new inode. The M1
  KMS checks pass and unload cleanly.

**Session 5** (workstation, scene on one monitor, then desktop use):

| | Camera session (before) | Session 5 |
|---|---|---|
| Source imports reused | 0% | 100% |
| Conversion p50 / p95 / max | p95 up to 20 ms | 1.3 / 2.1 / 4.6 ms |
| Commit → sent p50 / p95 | 12–13 ms / >30 ms in a third of seconds | 6.1 / 7.0 ms |
| Commit → on screen (Farstation), median | 20–22 ms | 16.2–17.3 ms |
| Frames sent >16.7 ms after commit | many | 1.8% per stream, all from the encode stall |

The remaining tail is the encode stall alone: runs of 5 slow encodes 256
frames apart (p99 encode 15–16 ms).

## Camera re-run after the conversion fix (2026-11-25)

Method:
- Same method as the first camera run: left monitor, 59.95 Hz, 240 fps
  (238–240 measured over whole clips), M0's audio/video offset, and the
  0.5–1.6× rule.
- Four streamed clips, 78 clicks; 2 were dropped as misdetected (19 and
  136 ms).
- The direct baseline is the earlier one (55 trials).
- Results: `bench/results/camera/m3-stream2_*`, `m3-latency-stream2.csv`.

| | Direct | Streamed (first run) | Streamed (after the fix) |
|---|---|---|---|
| Trials | 55 | 51 | 76 |
| Median | 58.3 ms | 83.5 ms | **72.2 ms** |
| p95 | 66.4 ms | 110.9 ms | **83.4 ms** |
| Added median / p95 | | +25.2 / +44.5 ms | **+13.9 / +17.0 ms** |
| Handoff target (added p95 ≤ 2 refreshes = 33.4 ms) | | not met | **met** |

The host trace for the session matched session 5:
- conversion 1.3 ms p50, 3.0 ms max, 100% of imports reused;
- commit→sent 6.0 ms p50, 6.5–6.7 ms p95;
- 1.6–1.9% of frames per stream over 16.7 ms, all from the encode stall;
- commit→screen on Farstation 16.9 ms p50, 17.4 ms p95.

## Open

- **Encode stall:** the remaining tail.
  - Vulkan Video encode checked (2026-11-28; Mesa 26.3.1 RADV, FFmpeg 9.1,
    2560×1440 CBR 71 Mb/s, 1500 frames, fence waits timed with `strace -ff`):
    - `h264_vulkan` with frames uploaded the normal way: **no stall**, median
      4.12 ms per encode against 4.60 ms for `h264_vaapi`, 4 scattered single
      slow frames (8–11 ms). The stream decodes cleanly at 71.1 Mb/s. So the
      stall is radeonsi's, not the firmware's.
    - The VAAPI stall counts encode jobs across sessions: with the live host
      encoding, a test encoder stalled every ~175 of its own frames.
    - Handing VAAPI frames to `h264_vulkan` does not work: mapped frames
      (`hwmap`), a `scale_vulkan` copy and Vulkan-allocated frames written by
      VAAPI (`hwmap reverse=1`) are all rejected; the mapped job **hung the VCN
      encoder** (kernel ring resets, then every encode waited on the 500 ms
      fence fallback until a reboot). Don't test this on a machine with a live
      session.
    - A working path needs the RGB→NV12 conversion in Vulkan (a compute shader
      writing into encoder-owned frames), with no VAAPI in the chain.
  - Either way, report it upstream with `farpoint-gpuenc-test --load
    --log-slow 10` as the reproducer.
- **KWin's CPU copy:** each frame goes VRAM → system RAM (KWin) → GPU
  (host conversion). Removing it needs farpoint to accept GPU buffers from
  KWin, which is a design question.
