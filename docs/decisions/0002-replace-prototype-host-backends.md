# ADR 0002: Replace the earlier prototype's compositor-capture host backends

Status: accepted by the owner, 2026-11-25.

## Context

The prototype's ADR 0065 (2026-11-24) selected three native capture backends:
KWin (KDE Plasma), Mutter (GNOME) and Windows. Each captures the desktop
through that platform's screen-capture API, uses VKMS for the virtual
monitors, and streams through Sunshine/Moonlight.

The handoff and [ADR 0001](0001-native-host-and-client.md) instead present
monitors through our own display driver and hand completed frames directly to
the Farpoint host service, with no compositor capture in the loop.

## Decision

This repository replaces the prototype's ADR 0065 and its backend plan. KWin and
Mutter remain test targets for the Linux driver: both must enumerate and drive
its outputs (handoff M1/M3). They are no longer capture backends.

These prototype decisions are requirements, not architecture, and carry
forward:

- **ADR 0019, application-independent input.** No per-application or
  game-specific input behaviour. The client sends relative movement from one
  input owner; host applications decide about capture, lock and release.
  Absolute input stays a separate capability.
- **ADR 0064, unattended publishing.** After one-time setup, a paired client
  can connect, reconnect, and recover after a host-service restart or reboot
  without anyone at the host. A driver-provided monitor needs no capture
  consent, which simplifies this, but the service still needs authorized
  device access via a small local helper.
- **ADR 0066, automatic locked startup.** The first workstation target logs in
  automatically with the screen locked. The lock screen renders onto
  Farpoint's outputs like any other frame, and no OS password is stored in
  Farpoint.

The prototype is kept unchanged, outside this repository, as history, evidence and the Sunshine/Moonlight
reference setup.
