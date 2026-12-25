# ADR 0001: Own host service and client, with Sunshine/Moonlight as the reference

Status: accepted by the owner, 2026-11-25.

## Context

The handoff puts monitors at the display-driver level (our own DRM/KMS
driver on Linux, IddCx on Windows, QEMU D-Bus for VMs) and asks for one
authenticated session carrying one video stream per monitor, a common clock,
bounded per-monitor queues, and frame handoff with explicit readiness and
release.

The earlier prototype reached a dual-monitor result with Sunshine and Moonlight. It
needed two coordinated single-stream sessions, 26 Sunshine and 11 Moonlight
patches, and many host pacing variants. Its unresolved stutter was traced to
the client's presentation (60.00 FPS streams on 59.95 Hz panels, an embedded
SDL window, vsync off), not to host throughput.

M0 measured the bench LAN as clean: 941 Mb/s each way, lossless paced UDP up
to 200 Mb/s, about 1 ms round trip.

## Decision

Build Farpoint's own C++20 host service and Farstation client, in stages:

1. **M1:** the Linux driver gets its own frame-ready interface (DMA-BUF,
   fence, sequence, output ID). Its consumer is the first piece of the host
   service, not throwaway test code.
2. **M2:** a narrow first session, consisting of:
   - one shared session for all outputs;
   - per-output H.264 (VAAPI on both ends) over plain UDP with keyframe
     recovery;
   - input on the control connection;
   - a client presenter paced to each monitor's measured refresh.

   Audio is deferred.
3. **Reference and fallback:** the earlier prototype's Sunshine/Moonlight setup stays
   the comparison point the handoff asks for (and the fallback for demos). It
   is not extended.
4. **Before Farpoint leaves the bench:** add pairing and encryption, using
   Moonlight's GameStream pairing and AES media encryption as design
   references.

## Consequences

- No patch stack on fast-moving upstreams. New code may use FFmpeg/VAAPI but
  is not derived from GPL-3.0 Sunshine/Moonlight code, which keeps licensing
  open.
- Pairing, encryption, the transport, input encoding, audio, Farstation
  packaging and, later, controllers must all be built. The first demo takes
  longer than reusing Moonlight would.
- Plain UDP without forward error correction or congestion control is
  justified by the measured LAN only. Wi-Fi or a congested network would need
  this revisited.
- The Windows path (M5) needs its own capture/encode on top of the IddCx
  swapchains. Sunshine's Windows code is a reference, not a dependency.
- Streamed results are compared with the M0 baselines: frame pacing, camera
  click-to-photon (target: p95 added ≤ 16.7 ms at 120 Hz) and the network.
