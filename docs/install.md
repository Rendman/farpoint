# Installing Farpoint for daily use

Farpoint runs on two machines. The workstation (Linux or Windows) runs the
**host**. Farstation runs the **client**: you choose "Farpoint" from its menu
and get the workstation's desktop on its monitors.

## Workstation (host)

On Arch-based systems (Arch, CachyOS, EndeavourOS, Manjaro), install the package
built from this checkout (details in [packaging/arch](../packaging/arch/README.md)):

```sh
cd packaging/arch && makepkg -si     # builds farpoint-host, installs it, starts it
```

Elsewhere, the install script does the same from the checkout:

```sh
sudo sh deploy/host/install.sh       # needs dkms installed to rebuild the driver for new kernels
```

Either way, the machine ends up a ready Farpoint target:
- **farpoint-drm**, the virtual-monitor driver, built by DKMS for every
  installed kernel with headers (the LTS fallback in the boot menu too), and
  rebuilt for each new kernel. A kernel without its `-headers` package gets
  no driver: `farpoint-host-setup` warns about it.
  - Its outputs start disconnected (`farpoint-drm.conf` in `modprobe.d`).
    The host connects them in the monitors' layout, and keeps them between
    sessions (below).
  - Without DKMS (install script only), it is built for the running kernel
    only. Run the script again after a kernel update.
- **farpoint-monitors.service:** at boot, before the login screen, connects
  the virtual monitors in the last session's layout.
- **farpoint-host.service:** enabled and started. Options are in
  `/etc/farpoint/host.conf` (kept on updates). Events (connects, errors,
  warnings, session ends) go to the journal (`journalctl -u farpoint-host -f`).
  Everything, including the per-second stream statistics, goes to compressed
  daily files in `/var/log/farpoint` (`host-*.jsonl.zst`), kept 30 days
  (`--log-days N` in `host.conf` changes that). They belong to the group that
  reads the system logs (`wheel` on Arch and Fedora, `adm` on Debian and
  Ubuntu), so an admin reads them without sudo:
  `zstdcat /var/log/farpoint/host-2026-12-04*`. A stream with nothing
  to send is logged once, marked `"idle":true`; its next active line says how
  many idle seconds were left out (`"idle_skipped"`). That keeps a session at
  about 200 KB an hour on disk. On Windows the same files are in
  `%ProgramData%\Farpoint\logs`, and the events in `host.log`.
- **Network setup, by `farpoint-host-setup`** (run again any time with
  `sudo farpoint-host-setup`):
  - **Firewall:** with UFW or firewalld active, TCP 47100 (control; only
    paired clients get in) and UDP 47100 (discovery, for Farstation's machine
    list), and **SSH from the local networks only**. SSH is the way in when
    Farpoint itself is down: without it, a headless workstation can only be
    reached from its boot menu. A UFW rule already there for a port is left
    alone.
  - **sshd** enabled and started.
  - **Wake-on-LAN** armed on the wired NetworkManager connections. The BIOS
    must allow it too (see [Waking the workstation](#waking-the-workstation)).
  - **AMD GPUs kept awake** (`80-farpoint-gpu-awake.rules` keeps them so from
    boot). With no real monitor, the GPU's runtime power management powers it
    down between frames, and a failed wake-up froze a host until a power cycle.
    An awake Radeon RX 6800 idles at 6-7 W. A laptop's second, render-only GPU may
    still sleep.
  - A report of the kernels the driver is built for, and the **pairing code**.

Updating: build and install the package again (`makepkg -si`), or run the
install script again. A running session drops for a few seconds and Farstation
reconnects.

Removing: `sudo pacman -R farpoint-host`, or `sudo sh deploy/host/uninstall.sh`.
Farpoint's firewall ports are closed again and AMD GPUs may power down again
(unless a udev rule of your own keeps them awake); SSH access, Wake-on-LAN, and
`/var/lib/farpoint` (host key and pairings) are kept. A loaded driver stays
loaded until the next reboot, because the desktop holds it.

Switching from the install script to the package needs nothing extra: the
package removes the script's files (settings and pairings stay).

`bench/m3-host.sh` is for development. It refuses to start while the service
is running.

## Farstation (client)

**Farstation firmware includes Farpoint** (both images, from the Farstation
repository's build). The firmware has the client, the machine chooser
(Applications → Farpoint), the session service, the runtime packages and group
`farpoint` for the desktop user. There is nothing to install after a reboot.

The firmware build takes a **bundle** from this repository:
1. Build the client in the Debian 13 guest (`build/m2/farpoint-client`).
2. Run `deploy/farstation/make-bundle`. It writes
   `build/farstation-bundle/farpoint-farstation.tar`: the client,
   `deploy/farstation/*`, and a manifest with version, build time and file
   digests.
3. The Farstation build reads that file (`FARPOINT_BUNDLE` in its
   `config/build.conf`). The format is in its `docs/farpoint-contract.md`.

**Newer versions without new firmware**, from the workstation:
```sh
bench/farstation.sh connect          # SSH password once (stays up until close)
bench/farstation.sh install-deploy   # makes the bundle, copies it to ~/farpoint-install
ssh -o ControlPath=build/farstation-ssh/control farpoint-dev@FARSTATION-ADDRESS \
    'sudo -n sh ~/farpoint-install/install.sh farstation farpoint-dev'
```
- The bundle is installed at once, and kept in
  `/var/lib/farstation/farpoint-release` (persistent, root only).
- At boot, the firmware's `farpoint-release.service` applies that copy, but only
  if it is newer than the firmware's Farpoint, owned by root and intact.
  Otherwise the firmware's version stays; `journalctl -u farpoint-release` says
  why.
- To return to the firmware's version, delete that directory and reboot.
- On older firmware without Farpoint, the same command also installs the
  runtime packages, creates the group and patches the panel menu. That install
  lasts until the next reboot.

What's where on Farstation:
- **Programs:** `/usr/local/bin/farpoint-{client,chooser,start}` and
  `/usr/local/lib/farpoint/`. There's one session service per machine,
  `farpoint-client@ADDRESS.service`, which the chooser starts.
- **Permissions:** a polkit rule lets the listed users and group `farpoint`, at
  the local active desktop, start sessions and change the machine list without
  a password.
- **Settings:** `/etc/farpoint/client.conf`, which belongs to the firmware. A
  persistent `/var/lib/farstation/farpoint/client.conf` overrides any of its
  lines.
- **Monitor order:** the workstation's monitors appear left to right as the
  monitors are arranged in the Farstation desktop's Displays tool (saved in
  `~farstation/.config/monitors.xml`, `FARPOINT_LAYOUT`). Rearrange them there
  and start a new session. Without a saved arrangement the order is by
  connector name (DP-1 first). `--order DP-2,DP-1` in `FARPOINT_ARGS`
  overrides both. The session log says which was used (`"event":"layout"`).
- **Key and paired machines:** `/var/lib/farstation/farpoint`. These persist
  across reboots and firmware updates.
- **Session logs:** `/var/log/farpoint/client-<start>-NNN.jsonl`, every line
  stamped with the time (`"ts"`). A session starts a new file every 16 MB of
  log and compresses each full one to `.jsonl.zst`, so a session that runs for
  days stays small. They're kept 30 days, at most 100 MB plus the file being
  written, and FarStation keeps them across reboots. Read them with `zstdcat`
  (the running one with `grep` or `tail`); `bench/farstation.sh session-logs`
  fetches them.

Removing (as `farpoint-dev`): `sudo sh ~/farpoint-install/uninstall.sh`.
Firmware with Farpoint built in brings it back at the next boot.

## Pairing

Farstation and each host pair once. After that, the control connection
(keyboard, mouse and session control) is encrypted with TLS, and each side
checks the other's key on every connection. A machine that isn't paired is
turned away.

1. **On the host,** `sudo farpoint-host --pair-code` shows its pairing code,
   for example `AZKG-08K4-43JD-ACMY`. The host installer prints it too.
2. **On Farstation,** open **Farpoint** and click **Add Machine**. Pick the
   machine from the list (hosts on the LAN answer discovery) or type its
   address, enter the code and click **Pair**. Case and dashes don't matter.
   - From a terminal instead:
     `sudo farpoint-client 192.168.1.10 --pair AZKG-08K4-43JD-ACMY --state /var/lib/farstation/farpoint`.

- **Managing pairings on the host:**
  - `sudo farpoint-host --clients` lists the paired Farstations.
  - `--unpair NAME` removes one.
  - `--new-pair-code` replaces the code; Farstations already paired stay
    paired.
- **Where keys live:**
  - The host's key, code and client list are in `/var/lib/farpoint`.
  - Farstation's key and its host list are in `/var/lib/farstation/farpoint`,
    which survives Farstation reboots.
- **If the workstation is reinstalled,** its key changes. Farstation then
  refuses to connect, saying the key changed, until you pair again.
- **Video and audio are encrypted too** (AES-128-GCM, with keys from the
  control connection's TLS session, new for every connection). Farstation
  drops any packet that is unencrypted, forged or replayed.
  - Cost, measured back to back: about 0.2–0.5 ms per frame, and about 2% of
    one of Farstation's cores.
  - `--plain-media` in `FARPOINT_ARGS` turns it off for comparisons.
  - The session logs show `media`, `crypt_ms` (time spent per second) and
    `auth_fail` (rejected packets).

## Using it

1. Choose **Farpoint** in Farstation's menu. The chooser lists the paired
   machines and whether each is available, in use, or off.
   - Double-click a machine, or select it and click **Connect**. A machine
     that's off is woken first.
   - Right-click a machine for **Wake**, **Shut Down…**, **Restart…**,
     **Rename** and **Forget**.
     - Shut Down and Restart work without a session: one command over the
       paired TLS connection (`farpoint-client HOST --command shutdown|restart`).
     - If an application on the machine blocks shutting down (a logind block
       inhibitor), the chooser says which and offers to go ahead anyway.
       Applications that only delay shutdown to save their state get their
       few seconds from systemd as usual.
   - Forget only removes a machine from Farstation; the machine keeps its own
     list (`sudo farpoint-host --unpair NAME` there).
   - Changes to the list go through a small root helper,
     `/usr/local/lib/farpoint/farpoint-hosts`, which polkit lets the
     Farpoint users run without a password.
   - Each machine has its own session service,
     `farpoint-client@ADDRESS.service`. Starting one ends any other.
2. The session takes over both monitors on VT 2. The workstation's desktop
   appears with its usual layout and windows.
3. To leave:
   - **Ctrl+Alt+Shift+Esc** ends the session and returns to the chooser on
     Farstation's desktop.
   - **Ctrl+Alt+F7** goes to Farstation's desktop with the session still
     running, and **Ctrl+Alt+F2** returns to it.
4. If a session can't start, a message says why. For example, there are no
   monitors because the KVM isn't on Farstation, or the workstation is
   unreachable or not running farpoint-host.
5. **Switching the KVM back to the workstation ends the session.**
   - Usually the client notices first, when Farstation's monitors
     disappear.
   - Otherwise the host does: it removes a virtual monitor the moment the
     matching physical monitor reattaches, on the kernel's hotplug event.
   - The desktop never sees both copies of a monitor for more than a
     moment. Seeing both at once makes KDE create new entries for the real
     monitors and lose their saved order.
6. If the client ever dies without giving the console back, the session
   wrapper switches Farstation back to its desktop. Its crash handler does
   the same first, and writes a stack trace to the session log.

## Farstation controls during a session

**Ctrl+Alt+Shift+Space** opens a sidebar on the right edge of Farstation's
rightmost monitor. Press it again, or Esc, to close it. The video keeps playing
underneath: the sidebar is on a KMS overlay plane of that monitor.

- **While it's open, the keyboard and mouse work the sidebar,** not the
  workstation. Opening it sends the workstation key-ups for everything held,
  including the shortcut's own modifiers, so nothing sticks.
- **Mouse:** move, click, drag the volume slider, and use the wheel over it.
  **Keyboard:** the arrow keys, Enter or Space, and Home. The media keys
  (volume up/down, mute) change the selected output.

What it controls:

| Section | Controls |
|---|---|
| Sound | Output device, its volume and mute; microphone device and mute. The session's audio follows the chosen output. |
| Bluetooth | Connect or disconnect each paired device. Pairing new devices stays on Farstation's desktop: Settings → Hardware → Bluetooth (Ctrl+Alt+F7 there, Ctrl+Alt+F2 back). |
| Session | The workstation, latency, frame rate and bit rate; **Disconnect** (the same as Ctrl+Alt+Shift+Esc). |
| Power | Restart or power off Farstation, each after a second click within 4 s. |

- **Sound, Bluetooth and Power come from Farstation's firmware.** The client
  runs `/usr/local/sbin/farstation-control` on a worker thread, as root. The
  contract is in the Farstation repository, `docs/farpoint-contract.md`
  ("Session controls"). On firmware without the helper, the sidebar shows
  the session controls only. `FARPOINT_CONTROL=PATH` in the session's
  environment points at another helper (tests).
- **Monitor in standby:** if the workstation's desktop has put that monitor
  to sleep, opening the sidebar wakes it, and closing it puts it back.
- **Drawing:** text uses FreeType with DejaVu Sans (`libfreetype6`,
  `fonts-dejavu-core` in `packages.txt`). The sidebar is drawn in memory and
  copied into its buffer only when something changes.
- **Not available** when the monitor has no ARGB overlay plane or the fonts
  are missing. The session log says why (`"event":"panel","available":false`),
  and the shortcut does nothing.

## Reconnecting

A session survives the workstation's host restarting and short network
drops. Farstation keeps the monitors and shows a **Reconnecting** screen,
then picks up where it was.

- **Farstation side:** the client notices a lost connection within 3 s (the
  host answers its ping every 500 ms), or at once when the connection
  closes. It tries again every second until the host answers. The screen
  shows what happened and how long ago. **Ctrl+Alt+Shift+Esc** still leaves
  at any time.
- **Workstation side:** when a session is lost rather than ended, the host
  keeps its virtual monitors and the Farpoint audio output for 60 s. If the
  same Farstation comes back with the same monitors within that time, the
  session resumes on them and nothing is hotplugged. The desktop's layout,
  windows and sound streams never notice the gap.
  - `--linger S` in `/etc/farpoint/host.conf` sets the time; `--linger 0`
    turns it off.
  - The physical-monitor check keeps running meanwhile, so switching the
    KVM back to the workstation during an outage still removes the virtual
    monitors at once.
- **A host restart** (`systemctl restart farpoint-host`, an update): the host
  says goodbye first, and the client reconnects when it's back. The virtual
  monitors stay connected, and the new host process takes them over.
- **What ends a session for good:** Ctrl+Alt+Shift+Esc, switching the KVM,
  or a host that turns the client away (for example a protocol version
  mismatch after updating only one side).
- **Status and logs:** while reconnecting, `/run/farpoint/status` reads
  `reconnecting`. The session log records `connection_lost`, `reconnecting`
  and `reconnected` (with the time it took). The host logs
  `connection_lost`, then `resume` or `linger_end` with the reason.

## Monitors between sessions

The workstation never goes without a monitor. Many apps can't create windows
on a desktop with no monitors: Steam then keeps running with no window. A
workstation without monitors of its own (headless, in a rack) would
otherwise have none whenever no session runs.

- **Between sessions,** the virtual monitors stay connected, idle, in the
  last session's layout. Nothing is captured or encoded, and the desktop
  puts them in standby as usual.
- **Next session:** a Farstation with the same monitors takes them as they
  are, and nothing is hotplugged. A different layout takes over without a
  gap: its monitors go to free outputs first, then replace the others one
  at a time.
- **At boot,** `farpoint-monitors.service` connects them before the login
  screen. The layout is saved in `/var/lib/farpoint/monitors` at each
  session start. The login screen, the desktop and autostarted apps all
  start with monitors.
- **A real monitor wins:** while any monitor is connected to the GPU (the
  KVM switched to the workstation), the virtual monitors are removed. They
  come back when no real monitor is left.
  - Meanwhile they stay **armed:** configured with their identity and mode,
    just disconnected. When the last real monitor goes, the host only has
    to connect each one, a single call. The host gets the kernel's hotplug
    event before the desktop does (the desktop hears through udev, after
    its rules run), so the desktop sees the virtual monitors arrive as the
    real ones leave, and never finds itself without one. The log shows the
    margin: `monitors_kept` with `us_after_event`, the microseconds from the
    kernel's event to connected.
- `--no-keep-monitors` in `/etc/farpoint/host.conf` gives the old behavior:
  virtual monitors only during a session (or while it lingers).
  `sudo farpoint-host --release-monitors` disconnects them by hand. The
  uninstaller does this too.
- **Logs:** `monitors_kept` (why, and how many), `monitors_armed` when a
  real monitor is connected, and `monitors_taken` or `monitors_replaced`
  when a session starts.

## Recovery console

A monitor or rack console left on one GPU port, for when Farpoint itself is
the problem (a kernel update that breaks the driver, the host not starting).
Farpoint and the desktop leave it alone while everything works.

- **Set it up:** connect the console (any monitor; a VGA console through an
  HDMI-to-VGA adapter), find its port name with
  `grep -l connected /sys/class/drm/card*-*/status`, and add
  `--console-port HDMI-A-1` (that name without its `cardN-` prefix: the card number can
  change between boots, the port name doesn't) to `FARPOINT_HOST_ARGS` in
  `/etc/farpoint/host.conf`. Restart the host.
- **While Farpoint works,** the host switches the port off at the kernel
  (its connector reads disconnected), so the desktop and the Farstation see
  only the virtual monitors. The real-monitor rule above ignores it.
- **Ctrl+Alt+F3** at the console's keyboard lights it with a text login;
  Ctrl+Alt+F1 goes back to the desktop and turns it off again. While a text
  console shows, the desktop doesn't draw, so a Farstation session freezes.
- **When the host isn't running** (stopped, crashed, never started), the
  port is normal and the desktop moves onto it. The service puts it back
  after every stop, a crash included (`ExecStopPost`).
- **Before boot** the firmware and boot menu show on it too, so another
  kernel can be picked there.
- **Logs:** `console_port` events: `found` at start, then `hidden` or
  `shown` with the reason.
- A nicer text console for working in a terminal there: kmscon
  (`sudo systemctl enable --now kmsconvt@tty3.service`).

**Windows host:** Windows has no text consoles, so the console is the
desktop's own fallback.

- **Set it up:** add `--console hdmi` (or `displayport`, `dvi`, `vga`: the
  kind of port the console is on, as Windows reports it; an HDMI-to-VGA
  adapter counts as HDMI) to `C:\ProgramData\Farpoint\host.conf`, then
  restart the Farpoint host service. The installer creates the file;
  updates keep it.
- **While Farpoint works,** the host detaches the console from the desktop
  whenever a virtual monitor is on it, the way it detaches other displays
  at a session's start (Windows remembers it per set of monitors). It
  doesn't count as a real monitor.
- **When the host stops, or fails twice in a row,** the service puts every
  connected display back on the desktop (`farpoint-host --release-console`).
  After a reboot without a working host the virtual monitors don't exist, so
  Windows uses the console anyway.
- **At the console:** Win+P chooses the displays by hand. The BIOS, boot
  menu, Windows Recovery and Safe Mode always show there.
- **Logs:** `console` events in the host log; `console released` in
  `service.log`.

## Waking the workstation

If the workstation is off or asleep when you start Farpoint, Farstation wakes
it. It shows a **Waking the workstation** screen until the host answers, for
up to 2 minutes.

- **Farstation side:** when the first connection gets no answer at all, the
  client broadcasts a Wake-on-LAN magic packet to `FARPOINT_WAKE_MAC` in
  `/etc/farpoint/client.conf` (the workstation's wired MAC). It repeats the
  packet every 5 s and connects as soon as the host is up. Leave the
  setting empty to turn waking off. `--wake-timeout S` in `FARPOINT_ARGS`
  changes the 2 minutes. A *refused* connection still fails at once: the
  workstation is up but farpoint-host isn't running.
- **Workstation side**, once:
  - The network card: `farpoint-host-setup` (run by the package and the
    install script) arms Wake-on-LAN on the wired NetworkManager connection.
    By hand: `sudo nmcli connection modify <wired connection> 802-3-ethernet.wake-on-lan magic`,
    then `sudo nmcli device reapply eno1`. Check with
    `sudo ethtool eno1 | grep Wake-on:`, which should read `g`.
  - In the BIOS (Gigabyte B550I AORUS PRO AX): **ErP Disabled**, so the
    network card keeps power while the machine is off, and **Wake on LAN**
    (or **Resume by PCI-E Device**) **Enabled**.
  - Also in the BIOS: **Settings → Platform Power → AC BACK → Always On**.
    Wake-on-LAN only works if Linux armed the network card at shutdown. A
    power cut clears that, and the workstation's Realtek card (`r8169`) then
    stays unarmed until Linux runs again. With Always On, the workstation
    boots by itself when power returns. Not **Memory**: a workstation that
    was off when the power went would stay off, unreachable. Tested
    2026-11-26: after a power cut Wake-on-LAN failed, and Always On fixed it.

## Recovery (headless workstation)

A workstation in a rack has no screen or keyboard of its own. These are the ways
back in when something breaks, all from Farstation or the network. Rehearsed on
this workstation on 2026-11-27.

**Farpoint is down, the workstation is up.** SSH in from Farstation: end the
session, open **Terminal** on Farstation's desktop, and

```sh
ssh you@192.168.1.10                  # your workstation account and password
journalctl -u farpoint-host -b       # what went wrong
sudo systemctl restart farpoint-host
```

- `farpoint-host-setup` allows SSH from the local networks and enables sshd.
  Without that rule, UFW blocks SSH silently, and a headless workstation can
  only be reached from its boot menu.
- Check the network setup again any time: `sudo farpoint-host-setup`.

**No picture after a kernel update.** The driver is built for each kernel by
DKMS. Over SSH:

```sh
sudo farpoint-host-setup --driver    # which kernels have farpoint-drm
sudo dkms autoinstall -k <kernel>    # build it again; errors in /var/lib/dkms/farpoint-drm/*/build/make.log
```

A kernel without its `-headers` package gets no driver.

**Boot another kernel, or a snapshot from before an update.** The boot menu
can't be seen, but Limine takes a one-time choice from Linux:

```sh
# The entries Limine offers (no root needed):
tail -c +5 /sys/firmware/efi/efivars/LoaderEntries-4a67b082-0a4c-41cf-b6c7-440b29bb8c4f |
    iconv -f UTF-16LE -t UTF-8 | tr '\0' '\n'
sudo bootctl set-oneshot CachyOS.linux-cachyos-lts      # or a CachyOS.Snapshots.<n>-----<date>.<kernel> entry
sudo reboot
```

- `systemctl reboot --boot-loader-entry=…` doesn't work with Limine (it
  reports the entry as unknown). Use `bootctl set-oneshot`.
- **The choice sticks:** Limine remembers the last entry it booted, so later
  reboots stay on it. To go back, set the normal entry the same way
  (`sudo bootctl set-oneshot CachyOS.linux-cachyos`) and reboot.
- The LTS kernel is the fallback: the package builds farpoint-drm for it too,
  and a session on it works the same.
- CachyOS takes a btrfs snapshot before and after every pacman transaction
  (snap-pac), and Limine lists them. Booting the one from before a bad update
  brings back a working system to restore from.

**The workstation is off and won't wake.** Farstation sends Wake-on-LAN for 2
minutes (see [Waking the workstation](#waking-the-workstation)). If that fails:

- With **AC BACK → Always On** in the BIOS, cutting and restoring power boots
  it. A smart plug on the workstation does this from anywhere: off, wait 10 s,
  on.
- The same smart plug is the answer to a hang that SSH can't reach: the power
  cycle is a hard reset.

## Audio

During a session, the workstation's sound plays on Farstation's default
output: the USB speaker, which the KVM moves there.

- **Workstation side:** the host adds a **"Farpoint (Farstation)"** output to
  the desktop's PipeWire. It ranks above the local devices, so it becomes the
  default while the speaker is away; your own default-output setting is not
  changed. The host stamps each 5 ms chunk on the same clock as the video
  frames and sends it as Opus (128 kb/s, low-delay mode).
- **Farstation side:** the client plays through the desktop user's PipeWire.
  It schedules each sample to leave the speaker at its timestamp plus the
  video's measured delay, so sound and picture keep the timing they would
  have locally. A ±0.2 % rate correction absorbs clock drift between the
  machines.
- **Volume:** the workstation's volume control works on the Farpoint
  output.
- **Logs:** the client logs `client_audio` once a second: sync error, rate
  correction, speaker delay, and how early packets arrive.
- **Options:**
  - `--audio-offset MS` (in `FARPOINT_ARGS`, `/etc/farpoint/client.conf`)
    trims the timing; positive plays later.
  - `--no-audio` turns audio off.

## Microphone

Farstation's microphone works on the workstation: during a session the host
adds a **"Farpoint microphone (Farstation)"** input to the desktop's PipeWire.
It ranks above the local inputs, so it becomes the default input while the
session runs.

- **Only while something records.** Farstation captures only while an
  application on the workstation records from that input. The host tells it
  when (`MIC on=1/0`), and KDE's usual microphone indicator shows it.
- **Which microphone:** Farstation's default input. On the bench that's the
  webcam's microphone (USB 2.0 Camera); change it in Farstation's sound
  settings.
- **Volume:** set the workstation's **Farpoint microphone** volume in KDE.
  It is remembered by device. A webcam microphone at 100% is quiet (about
  −33 dB RMS for speech); around 150% suits calls.
- **Transport:**
  - Opus, mono, 10 ms frames, 64 kb/s, with in-band FEC.
  - Encrypted with its own key from the session's TLS (the media key's
    counterpart for the other direction).
  - Sent from Farstation's video port back to the host's video port, so a
    stateful firewall (UFW, firewalld) treats it as replies and needs no
    rule of its own.
- **On the workstation** the packets queue in a buffer of about 30 ms, kept
  there by a small rate correction (at most ±0.2 %, steered on the buffer's
  one-second average).
- **Logs:** `host_mic` once a second while in use (level, underruns,
  rejected packets, rate correction), and `client_mic` on Farstation
  (packets sent, input peak).
- **Option:** `--no-mic` in `FARPOINT_ARGS` stops Farstation from offering
  its microphone.

## Remote USB

While a session runs, Farstation's USB devices work on the workstation as if
plugged into it. They return to Farstation when the session ends, when the
connection drops, or when they're unplugged.

- **Which devices:** everything, except what Farpoint carries another way
  or what belongs to Farstation. The rule is generic: USB interface classes
  and what each device's input devices can do. No device list is involved.
  - Keyboards and mice (letter keys or pointer movement) stay on Farpoint's
    input path, which keeps Ctrl+Alt+Shift+Esc and the VT keys working on
    Farstation and is one-way and immune to network blips.
  - Audio devices (the speaker, headsets) use Farpoint's audio paths.
  - Cameras get their own stream (below).
  - Hubs, Bluetooth, and HID-only devices built into a hub (ports the hub
    marks as fixed: the management interfaces of monitors, docks and KVMs)
    stay.
  - **Game controllers go:** devices with gamepad or joystick buttons and
    analog axes, but no letter keys and no pointer, plus anything from
    Valve. A Steam Controller looks like a keyboard and mouse until Steam
    takes it. Gaming keyboards and mice also declare joystick buttons, for
    macros, so they stay.
  - Everything else goes: flash drives, dongles, the **CAC reader**,
    security keys, tablets, other HID devices. The reader goes with every
    session and comes back for Horizon when the session ends.
  - `farpoint-client --usb-list` on Farstation shows each device's
    `vid:pid` and its verdict, with the reason.
  - **Overrides** in `client.conf`, as `vid:pid` or `vid:*` separated by
    spaces: `FARPOINT_USB_FORWARD=` always goes, `FARPOINT_USB_KEEP=` always
    stays. For example, a security key that also types (a YubiKey) is a
    keyboard, so it stays unless listed in `FARPOINT_USB_FORWARD`. So does
    a stream-deck-style keypad whose software runs on the workstation: its
    keys type, so list it to give its software the device.
  - On a FarStation, put overrides in
    `/var/lib/farstation/farpoint/client.conf`, which survives reboots and
    firmware updates; `/etc/farpoint/client.conf` there is part of the
    firmware and resets at boot. They apply from the next session start.
  - A device is forwarded once it has looked the same for a second, so a
    keyboard that is just plugged in is recognized before anything happens.
- **How:** the kernels' USB/IP (`usbip-host` on Farstation, `vhci-hcd` on the
  workstation, loaded by the host service).
  - Plain USB/IP has no authentication or encryption, so each device gets
    its own paired TLS connection to the host.
  - Each kernel talks to one end of a loopback socket pair, and Farpoint
    relays the other end over TLS.
  - The host accepts device connections only during a session, and only
    from that session's Farstation (same key).
- **Fresh hand-over:** each device goes to the workstation as if it had just
  been plugged in: unconfigured, reset, then configured by the workstation.
  - Handing a configured device straight to `usbip-host` unconfigures it and
    has the workstation configure it again. Some firmware doesn't survive
    that: a Steam Controller then sends no input until it's reset.
  - On hand-back, each device is reset again, so it works for Farstation.
- **Devices that reset:** a card reader whose port resets as a card goes in
  is attached again after a few seconds.
- **Handing back:** unbind from `usbip-host`, then, if the device is still
  plugged in, `usbip-host`'s "rebind", which re-probes it with its own
  driver and drops its table entry.
  - On this Debian kernel (6.12), `usbip-host` keeps a pointer to each
    device it has bound. Unplugging the device or resetting it frees the
    device, but not the pointer. Both "rebind" and unloading the module use
    that pointer, and each has caused a kernel oops.
  - The pointer is valid while the device is bound to `usbip-host`, so
    Farpoint only rebinds devices that are bound to it and present. It
    never unloads the module and never deletes table entries. (An entry
    deleted while bound turns "removed" and refuses that port for good.)
  - Outside sessions, a udev rule (`70-farpoint-usbip.rules`, running
    `farpoint-usb-guard`) gives back any device `usbip-host` claims
    through a leftover entry, such as a device replugged into the same
    port.
- **Logs:**
  - Farstation's session log: `usb` events (attached, detached, given back).
  - The host: `usb` events with the virtual port and the amount of traffic.
- **Option:** `--no-usb` in `FARPOINT_ARGS` keeps all devices on Farstation.
- **While a session runs,** Farstation's own pcscd may keep listing the
  reader, though it is on the workstation.

## Webcam

Farstation's webcam works on the workstation as **"Farpoint camera
(Farstation)"**. During a session it shows up in browsers, Teams, Discord and
camera apps.

- **Only while an application uses it.**
  - Until then the virtual camera shows a still dark placeholder, so it is
    listed and opens like any camera.
  - The host waits until an application has held it open for a second, so a
    browser listing cameras doesn't wake it, then asks Farstation to start
    the real camera.
  - Farstation stops its camera about 2 seconds after the last application
    closes it, and the camera's light goes off.
- **Picture:** 1280×720 at 30 fps.
  - Farstation sends the camera's own MJPEG frames, unchanged, over a paired
    TLS connection of their own.
  - The host decodes them to YUYV, the format every camera application
    takes.
- **The virtual camera is created per session** through v4l2loopback's
  control device (`/dev/v4l2loopback`; the host service loads the module
  with `devices=0`), so other v4l2loopback users such as OBS are unaffected.
  It is removed when the session ends.
- **Its microphone** reaches the workstation through Farpoint's microphone
  input, above.
- **Logs:** `camera` events and `host_camera` (fps, bad frames) on the host;
  `client_camera` (fps, kb/s) on Farstation.
- **Option:** `--no-camera` in `FARPOINT_ARGS` keeps the webcam on Farstation.

## Still to come

A camera measurement of
audio/video sync, direct against streamed.
