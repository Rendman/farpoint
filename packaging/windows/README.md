# Windows installer: Farpoint host

`farpoint-host.nsi` builds **Farpoint-Host-Setup-0.2.N.exe**, which makes a Windows 11 (x64)
PC a Farpoint host. Run it as administrator; it is also an update over an earlier install.
How the pieces fit together: [docs/diagrams/windows-virtual-monitors.png](../../docs/diagrams/windows-virtual-monitors.png).

## What it installs and sets up

| | |
|---|---|
| Files | `C:\Program Files\Farpoint`: `farpoint-host.exe`, its DLLs, `farpoint_cam.dll`, the display driver package |
| Driver certificate | "Farpoint Test Signing" added to the machine's Root and TrustedPublisher stores (the drivers are signed with it; see Signing) |
| farpoint-idd | the virtual-display driver (device `Root\FarpointIdd`) |
| usbip-win2 | remote USB (BSD-2, WHLK-signed), installed silently when missing; a restart finishes it |
| Virtual Audio Cable | a page explains and checks for it (see Audio); the setup sets it to two cables |
| Power | no sleep on AC power; Wake-on-LAN armed on wired adapters |
| Network | offers to make a network marked Public Private (Farpoint's firewall rules are for private networks) |
| FarpointHost service | starts at boot; starts the host as SYSTEM in the console session, following sign-in and UAC screens |
| Firewall | TCP and UDP 47100 (control, discovery) and the host program itself (the session's UDP) |
| Pairing | the pairing code on the last page |

**Uninstall** (Settings → Apps, or `uninstall.exe /S`) removes all of this except Virtual
Audio Cable and usbip-win2, which are separate programs, and asks whether to keep the
pairing and settings in `C:\ProgramData\Farpoint`.

## Audio: Virtual Audio Cable

Farpoint gives Windows a speaker and a microphone named "Farstation" that never change, so
games and voice chat keep their sound when headsets are switched on Farstation (some games,
Fallout 76 among them, lose their audio for good when devices change). Two ways to have them:

- **Virtual Audio Cable** (VAC, by Eugene Muzychenko; signed, installed by the user), used
  now. It has no silent install, so the setup links to its download page and checks again.
  The trial is complete but mixes a spoken "trial" into the sound after 30 minutes; a Home
  licence (about $30, every PC in the home) removes it. With two cables the host names
  cable 1's playback "Farstation" (the default output), feeds Farstation's microphone into
  cable 2 and names its recording side "Farstation" (the default input).
- **farpoint-audio** ([driver/windows-audio](../../driver/windows-audio/README.md)), Farpoint's
  own driver, once it is attestation-signed. The host uses it automatically when it's installed.

## Signing

- The display driver (user-mode) and the camera DLL load with Secure Boot on, as long as the
  test certificate is trusted, which the setup arranges. That trusts anything signed with the
  test key, so the key must stay private (it lives in the build guest).
- farpoint-audio is a kernel driver: Windows only loads it with Microsoft's signature
  (attestation, through an EV code-signing certificate and Partner Center) or in test-signing
  mode, which anti-cheat games refuse. Hence VAC for now.
- The setup and the host aren't code-signed yet: UAC shows "unknown publisher" and SmartScreen
  may warn on first run (More info → Run anyway). Smart App Control, if on, blocks them.

## Building

In the Windows build guest (`tools/winguest/winguest.py`, on the Linux workstation):

```sh
python3 tools/winguest/winguest.py build          # the host (empties C:\farpoint\dist)
python3 tools/winguest/winguest.py cam-build      # farpoint_cam.dll (after build; needs the EWDK)
python3 tools/winguest/winguest.py driver-build   # farpoint-idd (needs the EWDK)
python3 tools/winguest/winguest.py installer      # -> build/windows-installer/Farpoint-Host-Setup-0.2.N.exe
```

`installer` needs usbip-win2's release installer in `build/usbip-win2/` (USBip-*-x64.exe),
installs NSIS in the guest if missing, stages only the programs and libraries, exports the
driver certificate and runs `makensis`. The version is `0.1.<number of commits>`: commit first.

Host commands the setup uses (useful by hand too): `--install-driver INF`, `--remove-driver`,
`--setup-vac`, `--install-service`, `--uninstall-service`, `--pair-code`.
