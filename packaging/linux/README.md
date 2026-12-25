# Debian, Ubuntu and Fedora packages: Farpoint host

`tools/release` builds these in containers, each against its own distribution's libraries:

| Package | Built in | Install |
|---|---|---|
| `farpoint-host_0.2.N-1~deb13_amd64.deb` | `debian:13` | `sudo apt install ./farpoint-host_0.2.N-1~deb13_amd64.deb` |
| `farpoint-host_0.2.N-1~ubuntu26.04_amd64.deb` | `ubuntu:26.04` | `sudo apt install ./farpoint-host_…~ubuntu26.04_amd64.deb` |
| `farpoint-host-0.2.N-1.fcNN.x86_64.rpm` | `fedora:latest` | `sudo dnf install ./farpoint-host-0.2.N-1.fcNN.x86_64.rpm` |

Build just these: `tools/release --only deb,rpm` (the Arch package is in [packaging/arch](../arch/README.md)).

They install the same files as the Arch package (`stage.sh`) and do the same on install, upgrade and
removal (`package-scripts`, installed as `/usr/lib/farpoint/package-scripts`, where the Arch package has
its install file and pacman hooks):

- **Install:** replaces an earlier `deploy/host/install.sh` install, builds farpoint-drm with DKMS for
  every kernel that has its headers installed, enables `farpoint-host` and `farpoint-monitors`, runs
  `farpoint-host-setup` (firewall, SSH, Wake-on-LAN), reports the driver, starts the service and prints
  the pairing code.
- **Upgrade:** the same, without enabling or the pairing code; the service restarts (a session drops
  for a few seconds and Farstation reconnects).
- **Removal:** stops and disables the services, disconnects the virtual monitors, removes the DKMS
  module and closes Farpoint's firewall ports. The host key and pairings in `/var/lib/farpoint` stay.

Kernel headers: Debian `linux-headers-amd64`, Ubuntu `linux-headers-generic` (both recommended by the
package), Fedora `kernel-devel`. Without them DKMS can't build farpoint-drm; install them and run
`sudo dkms autoinstall`.

On Fedora, ffmpeg comes from `ffmpeg-free` (the package works with RPM Fusion's ffmpeg too), and AMD's
H.264 encoder needs RPM Fusion's `mesa-va-drivers-freeworld`.
