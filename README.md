# Farpoint

**Put your PCs in another room and use them from a small, silent thin client at your
desk, as if the monitors, keyboard, mouse, sound, webcam and USB devices were plugged
straight into them.**

Farpoint streams a PC's desktop over your home or office LAN to a **Farstation** thin
client. The PC (the **host**) gets virtual monitors at the display-driver level, cloned
from the monitors on your desk: the same names, resolutions and refresh rates. As far as
Windows or Linux can tell, those monitors really are attached. Every frame is encoded on
the host's GPU and shown on the Farstation within one refresh or so, timed to the
monitor's own vblank.

> **Status:** early (0.1.x) but in daily use, with two hosts (Linux and Windows) and two
> Farstations, for office work, development and gaming. Expect rough edges. The
> [limitations](#limitations) section lists what is missing.

## Why Farpoint

Moving a PC out of the room usually means one of these compromises:

- **Long cables or KVM extenders** (HDBaseT, fibre) need a cable run per monitor and
  per USB link, and a box at each end. Switching between PCs needs a KVM matrix.
- **Remote desktop** (RDP, VNC, NoMachine) is built for office work. Frames aren't timed
  to your monitor's refresh, so motion stutters, and games and video suffer.
- **Game streaming** (Moonlight and Sunshine, Parsec, Steam Link) is smooth, but it streams
  one display into one window. The host still needs a real monitor or a dummy plug, and
  your desk's other devices mostly stay on your desk.

Farpoint aims for the experience of a local PC:

- **Real multi-monitor desktops.** Each desk monitor gets its own virtual monitor on the
  host, carrying the monitor's identity (EDID). The desktop keeps its saved layout and
  window positions, and stays connected between sessions, so windows don't move around
  when you reconnect.
- **Headless hosts.** No dummy plugs. The PC can run in a rack, a closet or a basement
  with nothing attached but power and Ethernet. Farstation can wake it with Wake-on-LAN.
- **Frame pacing.** The client flips each frame just before its monitor's refresh, and the
  host shifts its virtual refresh so frames arrive just in time. No tearing, no doubled
  frames, little added latency.
- **The whole desk.** Keyboard and mouse, sound both ways, the webcam (shown on the host as
  a camera) and USB devices: drives, game controllers, card readers, USB headsets.
- **One desk, several PCs.** Farstation lists the PCs it's paired with and switches
  between them from its menu.
- **Encrypted and paired.** Each Farstation pairs once with a code. Control runs over TLS,
  and video, sound, microphone and webcam are encrypted with AES-GCM.

## How it works

![Linux host: farpoint-drm, KWin, farpoint-host and Farstation](docs/diagrams/linux-virtual-monitors.png)

| | Linux host | Windows host |
|---|---|---|
| Virtual monitors | `farpoint-drm`, a DRM/KMS kernel module (DKMS) | `farpoint-idd`, an IddCx user-mode display driver |
| Capture | the driver hands each finished frame over as a GPU buffer, with no CPU copy | the driver copies each frame into a shared GPU texture |
| Encoding | H.264, VA-API on the GPU (AMD) | H.264, NVENC (NVIDIA) |
| Sound | PipeWire | WASAPI through fixed virtual devices |
| Input | uinput | SendInput |
| Webcam | v4l2loopback | Media Foundation virtual camera |
| USB | USB/IP (kernel) | USB/IP ([usbip-win2](https://github.com/vadimgrn/usbip-win2)) |

The client is `farpoint-client`, a single C++ program. It decodes with VA-API and presents
with KMS page flips, without a compositor in the way.

More detail: the [Windows host diagram](docs/diagrams/windows-virtual-monitors.png), the
[network traffic](docs/diagrams/network-traffic.png) and the
[bandwidth by use](docs/diagrams/network-bandwidth.png).

## Performance

Measured on the tested hardware below: two 2560×1440 monitors at 60 Hz, over gigabit
Ethernet through one switch.

| | Linux host (AMD, VA-API) | Windows host (NVIDIA, NVENC) |
|---|---|---|
| Desktop commit → on the Farstation screen, median | 15.5–17 ms | 12–20 ms |
| Frames that miss their refresh | about 1% | under 0.1% |
| Packet loss on the LAN | none in daily use | none in daily use |

- **What the latency covers:** from the moment the desktop (KWin or DWM) finishes a frame
  to the client's page flip on its monitor. That includes encode, network, decode and the
  wait for the monitor's refresh, about one 60 Hz refresh in all. A camera measurement of
  a full mouse click to the screen, taken on an early build, added 25 ms (median) over a
  directly attached monitor.
- **Missed refreshes:** on the Linux host they come from occasional H.264 encode stalls in
  the AMD driver (radeonsi). The client adapts its timing margin, 2–8 ms, to keep them low.
- **Client load:** decoding a 2560×1440 frame takes about 5 ms on the tested Celeron N5105.

**Bandwidth** per monitor (H.264; a still desktop costs almost nothing):

| Monitor | Full motion |
|---|---|
| 1920×1080 | about 43 Mb/s |
| 2560×1440 | about 77 Mb/s |
| 3440×1440 | about 104 Mb/s |
| 3840×2160 | about 173 Mb/s |

| Other streams | |
|---|---|
| Desktop sound | 0.3 Mb/s (Opus 128 kb/s, 5 ms packets) |
| Microphone | 0.15 Mb/s (Opus 64 kb/s), only while an application has it open |
| Webcam | 15–30 Mb/s (MJPEG 1280×720, 30 fps), only while in use |
| USB storage | about 52 MB/s measured with a USB 3 flash drive |

Two Farstations gaming at 2560×1440 on two monitors each need about 310 Mb/s, a third of
a gigabit link.

## Requirements

### Linux host

- **Distribution:** Arch and CachyOS (pacman package), Debian 13, Ubuntu 26.04 and Fedora
  (packages), or an install script for others. x86-64.
- **GPU:** AMD with H.264 encoding through Mesa's VA-API driver. Tested on a Radeon RX 6800.
  Intel VA-API is untested. NVIDIA isn't supported on Linux yet.
- **Desktop:** tested with KDE Plasma on Wayland. The virtual monitors are ordinary KMS
  outputs, so other compositors should see them, but none has been tested.
- **Kernel:** headers for each installed kernel, for DKMS. Tested on 6.18 and 7.4.
- **Software:** PipeWire, FFmpeg, libva, Opus, OpenSSL. The packages pull these in.

### Windows host

- **Windows 11 x64** with an **NVIDIA GPU** (NVENC). AMD AMF is untested.
- **[Virtual Audio Cable](https://vac.muzychenko.net/)** for sound, until Farpoint's own
  audio driver has Microsoft's signature (see [packaging/windows](packaging/windows/README.md)).
  Its trial adds a spoken reminder after 30 minutes; a licence removes it.
- The installer adds everything else: the display driver, its certificate, usbip-win2 for
  USB, firewall rules, power settings and the service.

### Farstation (client)

- **Tested hardware:** Dell OptiPlex 3000 Thin Client: Intel Celeron N5105 (Jasper Lake),
  8 GB RAM, 64 GB eMMC, gigabit Ethernet, two DisplayPort monitors.
- **What it needs:** an x86-64 machine whose GPU decodes H.264 through VA-API (Intel's iHD
  driver on the tested machine). Tested with two monitors; the Linux host's driver offers
  up to four.
- **Software:** the client ships in the **FarStation firmware**, a separate project that
  builds a Debian 13 based thin-client image with the machine chooser, pairing,
  Wake-on-LAN and settings.

### Network

- **Wired gigabit Ethernet** on one LAN. Wi-Fi works, with less steady timing.
- Discovery and Wake-on-LAN need host and Farstation on the same subnet. A host can also
  be added by address.
- **Ports:** TCP and UDP 47100 on the host (control and discovery). The Linux packages and
  the Windows installer open them in the firewall.

## Comparison

A rough guide, based on each product's public documentation at the time of writing.
Check the current versions for details.

| | Farpoint | Moonlight + Sunshine | Parsec | HP Anyware (PCoIP) | RDP | HDBaseT / KVM extender |
|---|---|---|---|---|---|---|
| Built for | a local-PC feel over the LAN | game streaming | game streaming, remote work | enterprise remote workstations | remote office work | the desk, without the PC |
| Multi-monitor | yes, each a separate virtual monitor | one display per stream | yes (some plans) | yes | yes | one link per monitor |
| Headless host, no dummy plug | yes, built in | with a separate virtual display driver | yes, virtual displays on some plans | yes | yes | n/a (real monitors) |
| Frame pacing to the client's refresh | yes | partly | partly | no | no | n/a (no compression) |
| USB devices | yes (USB/IP) | controllers only | controllers, some others | yes | yes | yes |
| Webcam to the host | yes | no | no | yes | yes | yes |
| Linux host | yes | yes | no | yes | through xrdp | n/a |
| Over the internet | no, LAN only | yes | yes | yes | yes | no |
| Client hardware | an x86 thin client | almost anything | almost anything | thin clients, PCs | almost anything | a receiver per desk |
| Cost | free | free | free and paid plans | commercial licence | built into Windows | hardware per desk |

Farpoint is narrower than these. It works on a LAN only, with specific GPUs and one client
platform, but within that it treats the remote PC as if it sat under the desk.

## Limitations

- **LAN only.** No NAT traversal, relays or bandwidth adaptation for the internet.
- **H.264 only.** No HEVC or AV1 yet.
- **GPUs:** AMD on Linux, NVIDIA on Windows. Other combinations are untested or unsupported.
- **Tested at 60 Hz.** The virtual monitors follow the client monitors' refresh rate, but
  higher rates haven't been tested end to end.
- **Windows signing:** the display driver uses a test certificate that the installer
  trusts, and the installer isn't code-signed, so SmartScreen may warn. Farpoint's own
  audio driver needs Microsoft's attestation signature before it can replace
  Virtual Audio Cable.
- **No macOS host or client.**
- **Virtual machines as hosts,** without Farpoint installed inside them, are planned but
  not started.

## Installing

You need one **host** (each PC you want to use) and one **Farstation** (each desk). Get
the packages from a release, or build them yourself ([Building](#building)). The
[full install guide](docs/install.md) covers every option and recovery.

### 1. Linux host

**Arch, CachyOS, EndeavourOS, Manjaro:**

```sh
sudo pacman -U farpoint-host-0.2.N-1-x86_64.pkg.tar.zst
# or from a checkout: cd packaging/arch && makepkg -si
```

**Debian 13, Ubuntu 26.04:**

```sh
sudo apt install linux-headers-amd64          # Ubuntu: linux-headers-generic
sudo apt install ./farpoint-host_0.2.N-1~deb13_amd64.deb
```

**Fedora:**

```sh
sudo dnf install kernel-devel
sudo dnf install ./farpoint-host-0.2.N-1.fcNN.x86_64.rpm
# AMD H.264 encoding needs RPM Fusion's mesa-va-drivers-freeworld
```

**Other distributions:** from a checkout, `sudo sh deploy/host/install.sh` (install `dkms`
first so the driver is rebuilt for new kernels).

What the install does:

- Builds the virtual-monitor driver (`farpoint-drm`) with DKMS for every installed kernel
  that has its headers.
- Enables and starts `farpoint-host`, and `farpoint-monitors`, which connects the virtual
  monitors at boot.
- Opens TCP and UDP 47100 in UFW or firewalld, enables SSH from the local network (your
  way in if Farpoint is ever down), and arms Wake-on-LAN on wired connections.
- Prints the **pairing code** last.

Options live in `/etc/farpoint/host.conf` (kept on upgrades), for example the bitrate or a
[recovery console](docs/install.md#recovery-console) port. After editing it, run
`sudo systemctl restart farpoint-host`. Logs: `journalctl -u farpoint-host`.

### 2. Windows host

1. On Windows 11 x64 with an NVIDIA GPU, run **`Farpoint-Host-Setup-0.2.N.exe`** as
   administrator. The installer isn't code-signed yet, so SmartScreen may ask: choose
   **More info → Run anyway**.
2. Install **Virtual Audio Cable** when the setup asks. It links to the download page and
   checks again, then sets VAC up for two cables.
3. The setup installs the display driver and its certificate, usbip-win2 (restart once if
   it asks), firewall rules, power settings (no sleep on AC power, Wake-on-LAN) and the
   `FarpointHost` service, which starts at boot.
4. Its last page shows the **pairing code**.

Options go in `C:\ProgramData\Farpoint\host.conf`, one per line. Updating is running a
newer setup over the old one. Uninstall from **Settings → Apps**. Details:
[packaging/windows](packaging/windows/README.md).

### 3. Farstation

The client is part of the **FarStation firmware** (see [Requirements](#farstation-client)):

1. Write `farstation-installer.img` to a USB stick of 4 GB or more (balenaEtcher, GNOME
   Disks or `dd`).
2. Boot the thin client from the stick in UEFI mode, with Secure Boot off.
3. Choose **Install FarStation**, pick the internal disk, then remove the stick and restart.

Later firmware versions install from **System → Settings → Firmware Update** with
`farstation-update.img`; settings and paired machines are kept. A newer Farpoint client
can also be installed over SSH without new firmware
([details](docs/install.md#farstation-client)).

### 4. Pair and connect

1. On the host, get the pairing code: `sudo farpoint-host --pair-code` on Linux, or the
   Windows setup's last page (`farpoint-host.exe --pair-code` as administrator later).
2. On Farstation, open **Applications → Farpoint** and click **Add Machine**. Pick the PC
   from the list (or type its address), enter the code and click **Pair**.
3. Double-click the PC to connect. A PC that's off or asleep is woken first.

During a session:

| Keys | |
|---|---|
| **Ctrl+Alt+Shift+Esc** | end the session and return to the machine list |
| **Ctrl+Alt+Shift+Space** | Farstation's sidebar: sound output and microphone, Bluetooth, power |
| **Ctrl+Alt+F7** / **Ctrl+Alt+F2** | Farstation's own desktop and back, with the session still running |

Right-click a PC in the list to **Wake**, **Shut Down**, **Restart**, **Rename** or
**Forget** it.

## Building

The host and client are C++20 and build with `make`. The Windows parts build in a
Windows guest.

- **Linux host:** `make -C tools OUT=../build/dev ../build/dev/farpoint-host`, or the
  packages above, which also build the driver with DKMS.
- **Farstation client:** built in a Debian 13 guest (`tools/guest/guest.py`) so it matches
  the Farstation's libraries. `deploy/farstation/make-bundle` then packs the Farstation
  bundle, which the FarStation firmware build installs.
- **Windows host, drivers and installer:** in a QEMU Windows 11 guest with MSYS2 and the
  EWDK, driven by `tools/winguest/winguest.py` (`build`, `cam-build`, `driver-build`,
  `audio-build`, `installer`).
- **Everything at once:** `tools/release` builds the Farstation bundle, the FarStation
  firmware images (with the firmware repository checked out next to this one), the Arch,
  Debian, Ubuntu and Fedora packages and the Windows installer, with checksums and build
  logs. `tools/release --help` lists the parts and what each needs (Docker, the Windows
  build guest, the EWDK).

Versions are **0.1.\<number of commits\>** (with `-dirty` for uncommitted changes), so
commit before building packages.

Tests: `python3 -m unittest discover -s tests`.

## Repository layout

```
host/               farpoint-host for Linux: capture from farpoint-drm, VA-API encode, audio, input,
                    microphone, webcam, remote USB
  win/              farpoint-host for Windows: farpoint-idd capture, NVENC, WASAPI, SendInput,
                    virtual audio, virtual camera, usbip-win2, the Windows service
client/             farpoint-client for Farstation: decode, KMS presentation, input, audio, sidebar
common/             session protocol, TLS and pairing, shared by host and client
driver/
  linux/            farpoint-drm: the Linux virtual-monitor driver (kernel C, DKMS)
  windows/          farpoint-idd: the Windows virtual-display driver (IddCx, UMDF)
  windows-audio/    farpoint-audio: Windows virtual speakers and microphone (WaveRT, kernel)
camera/windows/     farpoint_cam.dll: the Windows 11 virtual camera (Media Foundation)
deploy/
  host/             Linux host install script, systemd units, host.conf
  farstation/       the Farstation bundle: client install script, machine chooser, session units
packaging/
  arch/             farpoint-host pacman package
  linux/, rpm/      Debian, Ubuntu and Fedora packages (built in containers by tools/release)
  windows/          Windows host installer (NSIS)
tools/              Makefile for host and client, test tools, release (builds every package)
  guest/            the Debian 13 build guest (Farstation client)
  winguest/         the Windows 11 build guest (Windows host, drivers, installer)
bench/              benchmark and test tooling
docs/               install guide, design notes
  diagrams/         architecture and network diagrams (generate.py regenerates them)
tests/              unit tests
```

## License

Farpoint is free software under the [GNU General Public License v3.0 or later](LICENSE),
with two exceptions:

- `driver/linux/` (the farpoint-drm kernel module) is GPL-2.0-or-later, as the Linux
  kernel requires. Its interface header, `farpoint_drm_uapi.h`, is also available under
  MIT.
- `driver/windows-audio/` is derived from Microsoft's SimpleAudioSample and stays under the
  [Microsoft Public License](driver/windows-audio/LICENSE-MS-PL).

The Windows installer also ships third-party components under their own licenses, among
them FFmpeg, OpenSSL and Opus, and installs usbip-win2.
