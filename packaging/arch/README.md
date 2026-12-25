# Arch package: farpoint-host

Builds the Farpoint host from this checkout into a pacman package, for Arch and
Arch-based systems (CachyOS, EndeavourOS, Manjaro).

```sh
cd packaging/arch
makepkg -si          # build, then install with pacman (asks for sudo)
```

The version is `0.1.<number of commits>`, the same numbering as
`deploy/host/install.sh` and every Farpoint package (Windows installer,
Farstation bundle). Commit before building an update, or pacman sees the
same version. Build files (`src/`, `pkg/`, `*.pkg.tar.zst`) stay in this
directory and are ignored by git.

## What it installs

| Path | |
|---|---|
| `/usr/bin/farpoint-host` | the host service |
| `/usr/bin/farpoint-host-setup` | network setup, run at install and upgrade (firewall, SSH, Wake-on-LAN, pairing code) |
| `/usr/lib/systemd/system/farpoint-host.service`, `farpoint-monitors.service` | enabled at install |
| `/usr/src/farpoint-drm-<version>/` | driver source; Arch's dkms hook builds it for every kernel with headers |
| `/usr/lib/modprobe.d/farpoint-drm.conf` | driver outputs start disconnected |
| `/etc/farpoint/host.conf` | options; your edits are kept on upgrade |
| `/usr/share/libalpm/hooks/90-farpoint-host.hook` | after DKMS: reports the kernels with the driver, restarts the service |
| `/usr/share/libalpm/hooks/95-farpoint-host-pairing.hook` | fresh install: prints the pairing code last |

## Install, upgrade, remove

- **Install:** removes an earlier `deploy/host/install.sh` install (its units in
  `/etc/systemd/system` would override the package's), enables both services,
  runs `farpoint-host-setup`, and starts the host once DKMS has built the driver.
  The **pairing code** is the last thing printed, for entering on Farstation
  (again any time: `sudo farpoint-host --pair-code`).
- **Upgrade:** runs `farpoint-host-setup` again quietly, and restarts the host
  (a running session reconnects).
- **Remove:** stops and disables the services, disconnects the virtual monitors,
  and closes Farpoint's firewall ports. Kept: `/var/lib/farpoint` (host key and
  pairings), SSH access, and Wake-on-LAN.

## Dependencies

Required: `dkms ffmpeg libva pipewire opus openssl openssh kmod iproute2`.
Each installed kernel needs its `-headers` package for the driver (for example
`linux-cachyos-headers` and `linux-cachyos-lts-headers`). `v4l2loopback-dkms`
is needed for the Farstation webcam only on kernels that don't ship
v4l2loopback (CachyOS kernels do). GPU encoding uses VAAPI, which Mesa provides
for AMD (`--encoder vaapi` in `host.conf`).
