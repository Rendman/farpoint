# Farpoint driver development handoff

**Objective.** Sit down at a Farstation terminal and use a rack PC or VM as if its monitors, keyboard, and mouse were plugged in at the desk. The user chooses the host operating system, desktop, applications, and games. Aim for performance as close to direct attachment as the hardware and wired LAN permit. Make the difference measurable.

**Decision.** Present monitors at the lowest practical native display-driver interface. Keep application rendering on the host GPU, the OS in charge of the desktop, and encoding, networking, and session management in userspace. Target Linux and Windows hosts with a Linux-only Farstation client. Other operating systems are a portability goal and require either a supported native backend or a hypervisor that exposes their displays. This is an implementation brief. Hardware compatibility and performance are unverified.

## Workstation behavior

- The user opens Farpoint on Farstation, selects a machine or VM, and offers its attached monitors. The host sees individually identifiable displays and can assign each a mode, orientation, and position. Remember display identities across reconnects and distinguish identical monitors connected to different client ports.
- One host desktop owns focus, the cursor, and pressed keys and buttons. A window can straddle screens. A fullscreen game can capture relative mouse movement on one monitor while the other displays an editor. Closing the game restores normal desktop navigation.
- Give each monitor its own video stream, refresh cadence, decoder, and presentation queue. Share one authenticated session, input state, and host audio stream. Use independent stream recovery and a common clock for presentation and audio synchronization. Preserve text clarity as well as motion quality.
- Farpoint runs alongside Omnissa Horizon on Farstation. Keep credentials, sessions, input ownership, and future USB assignments scoped to the selected application and host. Reuse existing Sunshine/Moonlight code where it fits. Use single-display Sunshine KMS capture as a comparison point. Earlier notes record no verified two-virtual-output Farpoint result.

## Host and VM integration

| Source | Integration point | First proof |
|---|---|---|
| Linux workstation or Linux guest | A display-only DRM/KMS adapter with independently hotpluggable connectors. Give each active output a display pipeline, advertised modes, stable display identity, and refresh timing. | KWin and Mutter each enumerate two outputs in separate test runs. A hardware-rendered 3D app moves between them and both continue updating. |
| Windows workstation or Windows guest | A user-mode indirect display driver using IddCx. Report monitor arrival/departure and consume the per-monitor swapchains on the appropriate rendering adapter. | Windows extends its existing desktop onto two monitors. Verify a Direct3D workload uses hardware rendering and each swapchain reaches the intended encoder. |
| QEMU VM exported by its hypervisor | A host-side Farpoint backend subscribes to QEMU display consoles over local D-Bus, handles scanout, cursor and mode updates, and injects input into the selected guest. | A VM appears as a selectable source without Farpoint installed inside it. Verify each head on the chosen virtual GPU, both before guest login and during an accelerated guest workload where supported. |

The in-guest driver and hypervisor export are distinct paths. A guest driving a passed-through GPU may present its desktop only on that GPU. Qualify its in-guest path separately. Guest 3D depends on the guest driver and virtual GPU or passthrough configuration. Track boot display, login, accelerated desktop, and reconnect separately for each supported combination.

## Implementation languages and driver boundary

| Component | Language | Responsibility |
|---|---|---|
| Linux DRM/KMS kernel driver | Kernel C | Advertise connectors and modes, accept presentation updates, and hand off buffers with explicit readiness and reuse rules. |
| Windows IddCx driver | C++ (user mode) | Manage monitor arrival, departure, modes, and per-monitor swapchains using the Windows Driver Kit. |
| Farpoint host service and QEMU backend | C++20 | Acquire frames, manage hardware encoders and per-monitor queues, stream media, route input, and recover from session failures. The QEMU backend feeds the same service through a local display listener. |
| Farpoint client on Farstation | C++20 | Decode and present each stream on its assigned display, capture input, and manage the session. |
| Bench automation | Python and shell | Launch the test VM, deploy builds, run matched direct and streamed benchmarks, and compare timing logs. |

Keep the Linux kernel interface small enough that a developer can stop and restart the host service while the desktop is running. Document who owns each buffer, when the encoder may read it, and when the producer may reuse it. On service exit, release outstanding references and allow presentation to continue. Starting with the first two-output build, log per-output buffer wait time, queue depth, and CPU readbacks. Use those measurements to trace added latency on the physical KVM bench.

## Frame and input contracts

1. **Negotiate the session.** Farstation reports monitor IDs, modes, rotation, scale, available decoders, and supported codecs. The host returns the actual accepted outputs and stream IDs. The compositor or Windows owns logical desktop layout. Start with native display settings and record the resulting arrangement. KMS connector enumeration alone cannot recover every desktop layout or scaling choice.
2. **Present a frame.** A local backend delivers an output ID, mode generation, sequence, timestamp, pixel format, color information, and a buffer with defined readiness and release semantics. On Linux, try DMA-BUF import with the actual modifier, offsets, strides, and synchronization supported by both devices. On Windows, consume the swapchain surfaces. A GPU-side conversion into encoder-owned buffers is acceptable. Instrument every CPU readback.
3. **Bound latency.** Give each output a bounded queue. Drop stale frames before encoding if the encoder falls behind. Retain source buffers only while a local consumer can safely use them. Never make desktop presentation wait for network delivery. Mode changes invalidate old buffers and queued frames. Request a fresh keyframe on stream recovery.
4. **Map input once.** For the first desktop/game slice, grab relative movement on Farstation and inject it through one host mouse, using Linux uinput or the VM input interface as appropriate. Forward button transitions in order. Track held keys and buttons and release them on session loss, USB keyboard removal, or a local escape shortcut. Test one visible host cursor, including cursor-plane changes. Later client-side cursor rendering must honor hotspot, visibility, and pointer lock.
5. **Limit device access.** Scope native device access to a local helper where needed. Pair the endpoint, encrypt media and control, and route input only to the selected machine. Carry source, session, stream, and mode identities through logs so a frame or input event can be traced end to end.

## Development sequence on the actual bench

The dev machine and Farstation thin client share a physical keyboard/video/mouse switch. Farpoint traffic goes over the LAN. The switch selects which machine the developer directly operates. A guest serial console and host-side logs provide recovery during kernel work.

| Milestone | Build and test | Exit evidence |
|---|---|---|
| 0. Inventory and direct baseline | Record dev and client GPUs, drivers, OS/kernel, compositor, physical monitor modes, NIC speed, hardware codecs, and KVM ports. Switch repeatedly and observe EDID retention, USB detach, and mode changes. | Saved bench manifest and direct measurements with a repeatable scene. Mark unknowns explicitly. |
| 1. First driver slice in a disposable Linux guest | Bring up two labeled 1080p60 connectors, a primary plane per output, mode changes and hotplug. Implement the simplest working local frame handoff. Use EVDI as a reference for receiving updates and VKMS for repeatable modeset tests. | Two distinct moving frame counters in simultaneous local captures. Removing one display or killing the consumer leaves the other responsive. |
| 2. First Farstation session | Implement the host sender and Linux client together. Use one codec both ends accelerate, one fullscreen view per physical output, and one input channel. Switch the KVM to Farstation and operate the guest over the LAN. | Drag a live window across the seam and back with the button held. Confirm cursor, typing, focus, and game mouse lock. Switch back to the dev machine and inspect logs. |
| 3. Bare-metal accelerated path | Run the driver on the dev host with a recoverable boot configuration. Verify application GPU selection, compositor buffer import, encoder compatibility, and concurrent sessions on the actual hardware. Evaluate an existing GPU-native virtual-output facility if available. | Comparable direct and streamed runs, plus evidence for where copies occur. A secondary adapter that forces software rendering or full-frame readback is a diagnosed limitation. |
| 4. Hypervisor backend | Enumerate guest consoles, bind each to one stream, and request guest input through QEMU. Test two VMs with distinct screen labels. | Farstation switches between host and guest without sending input to the wrong machine. Guest reboot and one stalled output recover independently. |
| 5. Windows and workstation parity | Implement the IddCx backend against the proven session contract. Add host audio and verify sleep, unlock, reconnect, and native application compatibility per OS. | Windows and Linux results listed separately with tested hardware, driver versions, limitations, and reproducible steps. |

## Acceptance and performance

Compare the same scene on the same host, monitor, resolution, refresh, and peripherals. Use the physical KVM for direct and streamed runs. Record at least three runs per condition. Start with dual 1080p60, then try a 1440p120 primary and a 60 Hz secondary where the bench supports it. Two windows on a single monitor are adequate for early protocol debugging. Qualify simultaneous physical presentation on two real client displays.

| Measure | Method and proposed initial target |
|---|---|
| Interaction latency | Film the same button-triggered visual change locally and remotely with a high-speed camera. Report median and p95 input-to-photon latency and the added delay. Initial engineering target on wired LAN: p95 added delay within two refresh intervals of the primary monitor. |
| Rendering overhead | Record host frame times and 1% lows with streaming off, one stream, and two streams. First target: dual-stream host p95 frame time within 10% of the matched direct baseline. Record utilization of the render, encode, and decode engines. |
| Pacing and image quality | Run both displays for 30 minutes. Count produced, encoded, decoded, dropped, and presented frames per output. Check scrolling text, small colored type, a dark gradient, a moving 3D scene, and a window spanning displays. Test under a busy secondary stream. |
| Input and layout | Cross each seam in both directions, test portrait and mixed scale, hold modifiers during a drag, exit a pointer-locked game, and switch the KVM mid-drag. Require correct focus, one visible cursor and no stuck inputs. |
| Recovery | Interrupt the LAN, restart the service or encoder, unplug one monitor, reboot a guest, and repeat with the local KVM switched away. Check bounded memory, responsive host presentation, stable mappings, and independent stream recovery. |

These figures are proposed targets. Publish the raw direct and remote measurements even if a target is missed. Record device formats, copy path, queue depth, workload, and versions with every result. Hardware encoding by itself does not prove hardware application rendering or a low-copy capture path.

## Later goal: remote USB

Eventually a selected device plugged into Farstation should enumerate on the chosen host or guest and work with its normal driver and software. Initial keyboard and mouse forwarding supplies input events. General USB remoting adds device assignment, transfer semantics, hotplug, and ownership. Reserve a separate negotiated capability and session-scoped channel. Develop it after display and input latency are characterized. Start with an individually selected low-bandwidth peripheral, then qualify bulk and timing-sensitive devices separately. Test unplug, reconnect, host switch, and return to local ownership without capturing the KVM controls or devices assigned to Horizon.

## First assignment for the implementing engineer

Read the repository instructions and inventory the existing code before selecting the transport and mapping the components above to build targets. Record exactly what is already implemented. Build milestones 0–2 as a narrow end-to-end slice. Deliver the driver or adapter source, sender and receiver, reproducible guest setup, Farstation launch instructions, rollback steps, and a bench report identifying the last successful stage for each output. Label any CPU-copy fallback. The first demo is a real Farstation session controlling a dual-monitor guest, followed by a switch back to the dev machine to inspect the same test. Bare-metal performance qualification is the next distinct deliverable.

### Primary engineering references

- [Linux DRM/KMS](https://docs.kernel.org/gpu/drm-kms.html) and [DMA-BUF synchronization](https://docs.kernel.org/driver-api/dma-buf.html)
- [Linux VKMS](https://docs.kernel.org/gpu/vkms.html), [EVDI userspace workflow](https://displaylink.github.io/evdi/quickstart/), and [uinput](https://docs.kernel.org/input/uinput.html)
- [QEMU D-Bus display](https://www.qemu.org/docs/master/interop/dbus-display.html) and [virtio GPU acceleration](https://www.qemu.org/docs/master/system/devices/virtio/virtio-gpu.html)
- [Microsoft IddCx objects and per-monitor swapchains](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/iddcx-objects)
