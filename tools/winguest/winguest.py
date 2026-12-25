#!/usr/bin/env python3
"""Windows 11 Pro test guest for the Farpoint Windows host port.

A QEMU/KVM guest installed unattended from Microsoft's Windows 11 ISO (autounattend.xml on a small
FAT image attached as a USB stick). Emulated devices only (AHCI disk, e1000e network, standard VGA),
so Windows needs no extra drivers; no TPM and no Secure Boot (the answer file skips those checks).
The guest runs unactivated, which is fine for development. Builds happen inside it with MSYS2
(UCRT64: GCC, FFmpeg, OpenSSL, Opus), driven over SSH.

    python3 tools/winguest/winguest.py install [--iso PATH]   # create disk, unattended install (~20 min)
    python3 tools/winguest/winguest.py provision              # MSYS2 + build packages
    python3 tools/winguest/winguest.py up [--lan] [--dvd ISO] | down | status | destroy
    python3 tools/winguest/winguest.py build                  # host/win -> C:\\farpoint\\dist in the guest
    python3 tools/winguest/winguest.py host-start [ARGS] | host-stop | log [N]
    python3 tools/winguest/winguest.py driver-cert                # once: test-signing certificate, trusted
    python3 tools/winguest/winguest.py driver-build [--version V] # farpoint-idd -> C:\\farpoint\\idd (needs up --dvd EWDK.iso)
    python3 tools/winguest/winguest.py sh 'gcc --version'     # MSYS2 UCRT64 bash -lc (no double quotes)
    python3 tools/winguest/winguest.py cmd 'ver'              # plain Windows command (cmd.exe)
    python3 tools/winguest/winguest.py ps 'Get-PnpDevice'     # PowerShell (sent encoded: any quoting)
    python3 tools/winguest/winguest.py screenshot [PATH]      # PNG of the guest screen (QMP)

--lan forwards the Farpoint port (TCP+UDP 47100) from all of this machine's addresses to the guest
as LAN_PORT, so Farstation can reach it; video goes back out through QEMU's NAT.

Everything lives under build/winguest (ignored by git, owner-only): disk, UEFI variables, SSH key,
the generated guest password (local test account only). SSH is forwarded on 127.0.0.1 only.
"""

from __future__ import annotations

import argparse
import json
import os
import secrets
import shutil
import socket
import string
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
STATE = ROOT / "build/winguest"
NAME = "farpoint-win"
PORT = 48323            # SSH, 127.0.0.1 only
LAN_PORT = 47110        # --lan: this machine's port for the guest's Farpoint 47100 (a Linux host here uses 47100 itself)
DISK_GB = 96
MEM_MB = 8192
CPUS = 8
OVMF_CODE = Path("/usr/share/edk2/x64/OVMF_CODE.4m.fd")
OVMF_VARS = Path("/usr/share/edk2/x64/OVMF_VARS.4m.fd")
DEFAULT_ISO = Path.home() / "Downloads/Windows11_Client_x64_en-us_26300_9457.iso"
MSYS2_SFX = "https://repo.msys2.org/distrib/msys2-x86_64-latest.sfx.exe"
MSYS2_PACKAGES = ["make", "tar", "rsync", "mingw-w64-ucrt-x86_64-gcc", "mingw-w64-ucrt-x86_64-pkgconf",
                  "mingw-w64-ucrt-x86_64-ffmpeg", "mingw-w64-ucrt-x86_64-openssl", "mingw-w64-ucrt-x86_64-opus",
                  "mingw-w64-ucrt-x86_64-zstd"]
BASH = r"C:\msys64\usr\bin\env.exe MSYSTEM=UCRT64 CHERE_INVOKING=1 C:\msys64\usr\bin\bash.exe"


def run(args, **kw):
    return subprocess.run([str(a) for a in args], check=True, **kw)


def ssh_base() -> list[str]:
    return ["ssh", "-i", str(STATE / "id_ed25519"), "-p", str(PORT),
            "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes", "-o", "LogLevel=ERROR",
            "-o", "StrictHostKeyChecking=accept-new", "-o", "ConnectTimeout=3",
            "-o", f"UserKnownHostsFile={STATE / 'known_hosts'}", "farpoint@127.0.0.1"]


def ssh(command: str, check: bool = True, **kw):
    return subprocess.run(ssh_base() + [command], check=check, **kw)


def sh(script: str, check: bool = True, **kw):
    """Run a bash command line in MSYS2 UCRT64 (through cmd.exe: no double quotes in it)."""
    if '"' in script:
        raise SystemExit("sh: use single quotes (the command line goes through cmd.exe)")
    return ssh(f'{BASH} -lc "{script}"', check=check, **kw)


def ps(script: str, check: bool = True, **kw):
    """Run a PowerShell script in the guest (sent base64-encoded: no quoting through cmd.exe)."""
    import base64
    enc = base64.b64encode(("$ProgressPreference = 'SilentlyContinue'\n" + script).encode("utf-16-le")).decode()
    return ssh(f"powershell -NoProfile -NonInteractive -EncodedCommand {enc}", check=check, **kw)


def qmp(command: str, **arguments):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
        c.settimeout(10)
        c.connect(str(STATE / "qmp.sock"))
        f = c.makefile("rwb")
        json.loads(f.readline())
        for name, args in (("qmp_capabilities", {}), (command, arguments)):
            f.write(json.dumps({"execute": name, "arguments": args}).encode() + b"\n")
            f.flush()
            while True:
                r = json.loads(f.readline())
                if "error" in r:
                    raise RuntimeError(r["error"])
                if "return" in r:
                    break
        return r["return"]


def running() -> bool:
    try:
        qmp("query-status")
        return True
    except (OSError, RuntimeError, ValueError):
        return False


def ssh_up() -> bool:
    return ssh("ver", check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0


def password() -> str:
    p = STATE / "password"
    if not p.exists():
        alphabet = string.ascii_letters + string.digits
        p.write_text("Fp-" + "".join(secrets.choice(alphabet) for _ in range(16)) + "\n")
        p.chmod(0o600)
    return p.read_text().strip()


def answer_image() -> Path:
    """FAT image with autounattend.xml, farpoint-setup.ps1 and the guest's SSH public key."""
    img = STATE / "answer.img"
    xml = (HERE / "autounattend.xml").read_text().replace("@PASSWORD@", password())
    files = {"autounattend.xml": xml, "farpoint-setup.ps1": (HERE / "farpoint-setup.ps1").read_text(),
             "authorized_keys": (STATE / "id_ed25519.pub").read_text()}
    img.unlink(missing_ok=True)
    with open(img, "wb") as f:
        f.truncate(16 * 1024 * 1024)
    run(["mkfs.fat", "-n", "FPANSWER", img], stdout=subprocess.DEVNULL)
    tmp = STATE / "answer"
    tmp.mkdir(exist_ok=True)
    for name, text in files.items():
        (tmp / name).write_text(text.replace("\r\n", "\n").replace("\n", "\r\n"))
        run(["mcopy", "-o", "-i", img, tmp / name, f"::{name}"])
    shutil.rmtree(tmp)
    return img


def launch(iso: Path | None = None, lan: bool = False, dvd: Path | None = None) -> list[str]:
    fwd = f"hostfwd=tcp:127.0.0.1:{PORT}-:22"
    if lan:
        fwd += f",hostfwd=tcp:0.0.0.0:{LAN_PORT}-:47100,hostfwd=udp:0.0.0.0:{LAN_PORT}-:47100"
    args = ["qemu-system-x86_64", "-name", NAME, "-machine", "q35,smm=on", "-enable-kvm",
            "-cpu", "host,hv_relaxed,hv_vapic,hv_spinlocks=0x1fff,hv_time,hv_vpindex,hv_synic,hv_stimer,hv_frequencies",
            "-smp", f"{CPUS},sockets=1,cores={CPUS},threads=1", "-m", str(MEM_MB), "-rtc", "base=localtime",
            "-drive", f"if=pflash,format=raw,readonly=on,file={OVMF_CODE}",
            "-drive", f"if=pflash,format=raw,file={STATE / 'ovmf_vars.fd'}",
            "-drive", f"file={STATE / 'disk.qcow2'},format=qcow2,if=none,id=d0,discard=unmap",
            "-device", "ide-hd,drive=d0,bus=ide.0,bootindex=0",
            "-netdev", f"user,id=n0,ipv6=off,{fwd}", "-device", "e1000e,netdev=n0",
            "-device", "qemu-xhci,id=xhci", "-device", "usb-tablet,bus=xhci.0",
            # A sound card (output discarded) so WASAPI has a default device to loop back.
            "-audiodev", "none,id=snd", "-device", "ich9-intel-hda", "-device", "hda-output,audiodev=snd",
            "-vga", "std", "-display", f"vnc=unix:{STATE / 'vnc.sock'}", "-monitor", "none",
            "-qmp", f"unix:{STATE / 'qmp.sock'},server=on,wait=off",
            "-pidfile", str(STATE / "qemu.pid"), "-daemonize"]
    if dvd:   # up --dvd: an extra disc (e.g. the EWDK), shown as a DVD drive
        args += ["-drive", f"file={dvd},media=cdrom,if=none,id=cd1,readonly=on", "-device", "ide-cd,drive=cd1,bus=ide.2"]
    if iso:
        args += ["-drive", f"file={iso},media=cdrom,if=none,id=cd0,readonly=on",
                 "-device", "ide-cd,drive=cd0,bus=ide.1,bootindex=1",
                 "-drive", f"file={STATE / 'answer.img'},format=raw,if=none,id=ans,readonly=on",
                 "-device", "usb-storage,drive=ans,bus=xhci.0,removable=on"]
    return args


def wait_ssh(timeout: float) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if ssh_up():
            return True
        if not running():
            raise SystemExit("guest stopped")
        print(".", end="", flush=True)
        time.sleep(10)
    return False


def cmd_install(a) -> int:
    if running():
        raise SystemExit("guest running")
    iso = Path(a.iso)
    if not iso.is_file():
        raise SystemExit(f"{iso}: no such ISO")
    if (STATE / "disk.qcow2").exists():
        raise SystemExit("already installed (destroy first)")
    STATE.mkdir(parents=True, exist_ok=True)
    STATE.chmod(0o700)
    if not (STATE / "id_ed25519").exists():
        run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "farpoint-winguest", "-f", STATE / "id_ed25519"])
    shutil.copyfile(OVMF_VARS, STATE / "ovmf_vars.fd")
    run(["qemu-img", "create", "-q", "-f", "qcow2", STATE / "disk.qcow2", f"{DISK_GB}G"])
    answer_image()
    run(launch(iso))
    # The empty disk falls through to the DVD, whose UEFI loader waits for "press any key" for a few
    # seconds. Only then: later presses would land on Setup's Cancel button.
    end = time.time() + 10
    while time.time() < end:
        try:
            qmp("send-key", keys=[{"type": "qcode", "data": "ret"}])
        except (OSError, RuntimeError):
            pass
        time.sleep(0.5)
    print("installing (watch: winguest.py screenshot)", end="", flush=True)
    if not wait_ssh(3600):
        raise SystemExit("\nno SSH after an hour; look at a screenshot")
    print("\nSSH is up; the guest keeps the DVD and answer drive until the next down/up")
    return 0


def cmd_up(a) -> int:
    if running():
        raise SystemExit("guest already running")
    if not (STATE / "disk.qcow2").exists():
        raise SystemExit("not installed")
    run(launch(lan=a.lan, dvd=Path(a.dvd) if a.dvd else None))
    print("waiting for SSH", end="", flush=True)
    if not wait_ssh(300):
        raise SystemExit("\nno SSH")
    print(" up")
    return 0


def cmd_down(_a) -> int:
    if not running():
        print("not running")
        return 0
    if ssh_up():
        ssh("shutdown /s /t 0", check=False)
    else:
        qmp("system_powerdown")
    for _ in range(120):
        if not running():
            print("stopped")
            return 0
        time.sleep(1)
    qmp("quit")
    print("forced off")
    return 0


def cmd_status(_a) -> int:
    print("running" if running() else "stopped", "| SSH up" if running() and ssh_up() else "")
    return 0


def cmd_destroy(_a) -> int:
    if running():
        raise SystemExit("guest running")
    for name in ("disk.qcow2", "ovmf_vars.fd", "answer.img", "known_hosts", "provisioned"):
        (STATE / name).unlink(missing_ok=True)
    print("removed the guest disk (key and password kept)")
    return 0


def cmd_provision(_a) -> int:
    if not (STATE / "msys2").exists() and ssh("if exist C:\\msys64\\usr\\bin\\bash.exe (exit 0) else (exit 1)",
                                              check=False).returncode != 0:
        ps = ("$ProgressPreference='SilentlyContinue'; "
              f"Invoke-WebRequest -UseBasicParsing -Uri {MSYS2_SFX} -OutFile $env:TEMP\\msys2.sfx.exe; "
              "& $env:TEMP\\msys2.sfx.exe -y -oC:\\ | Out-Null; Remove-Item $env:TEMP\\msys2.sfx.exe")
        ssh(f'powershell -NoProfile -Command "{ps}"')
    sh("true")  # first login creates the home directory
    # The self-extracting archive leaves the keyring uninitialised. gpg-agent stays behind holding the
    # SSH session's output open, so the command never returns: end it.
    sh("pacman-key --init && pacman-key --populate msys2; gpgconf --kill gpg-agent", check=False)
    ssh("taskkill /im gpg-agent.exe /f", check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(2):  # core update, then the rest
        sh("pacman -Syu --noconfirm", check=False)
    sh("pacman -S --needed --noconfirm " + " ".join(MSYS2_PACKAGES))
    sh("gcc --version | head -1; pkg-config --modversion libavcodec openssl opus")
    (STATE / "provisioned").touch()
    return 0


TASK = "FarpointHost"
HOST_DIR = r"C:\farpoint"


def cmd_build_sources() -> None:
    """Copy the sources the Windows host and driver need into the guest (~/farpoint)."""
    files = ["host/win", "common", "driver/windows", "driver/windows-audio", "camera/windows"]
    tar = subprocess.run(["tar", "-C", str(ROOT), "--exclude=__pycache__", "-cf", "-", *files],
                         check=True, capture_output=True).stdout
    sh("rm -rf ~/farpoint/host/win ~/farpoint/common ~/farpoint/driver/windows ~/farpoint/driver/windows-audio ~/farpoint/camera/windows && mkdir -p ~/farpoint && tar -m -C ~/farpoint -xf -", input=tar)   # -m: guest-clock times (make)


def cmd_build(_a) -> int:
    """Build the Windows host in the guest: C:\\farpoint\\dist."""
    cmd_build_sources()
    cmd_host_stop(None, quiet=True)   # the running exe can't be replaced
    # Packages added since the guest was provisioned (--needed: nothing to do once they are there).
    sh("pacman -S --needed --noconfirm " + " ".join(MSYS2_PACKAGES) + " >/dev/null 2>&1", check=False)
    rc = sh("cd ~/farpoint && make -s -C host/win OUT=/c/farpoint dist && ls /c/farpoint/dist | wc -l", check=False).returncode
    if rc == 0:
        print(f"built {HOST_DIR}\\dist\\farpoint-host.exe")
    return rc


CERT = "Farpoint Test Signing"
EWDK_DRIVE = "D:"   # where Windows mounts the EWDK DVD (up --dvd)


def cmd_driver_cert(_a) -> int:
    """A code-signing certificate for test-signed drivers, trusted on this guest (test signing must be on)."""
    return ps(f"""
$c = Get-ChildItem Cert:\\LocalMachine\\My | Where-Object Subject -eq 'CN={CERT}' | Select-Object -First 1
if (-not $c) {{
    $c = New-SelfSignedCertificate -Type CodeSigningCert -Subject 'CN={CERT}' -CertStoreLocation Cert:\\LocalMachine\\My -NotAfter (Get-Date).AddYears(10)
}}
foreach ($s in 'Root', 'TrustedPublisher') {{
    $st = New-Object Security.Cryptography.X509Certificates.X509Store $s, 'LocalMachine'
    $st.Open('ReadWrite'); $st.Add($c); $st.Close()
}}
"certificate $($c.Thumbprint), trusted; test signing: " + ((bcdedit /enum '{{current}}' | Select-String testsigning) -replace '\\s+', ' ')
""", check=False).returncode


def cmd_driver_build(a) -> int:
    """Build and sign farpoint-idd in the guest with the EWDK (up --dvd EWDK.iso); package in C:\\farpoint\\idd."""
    cmd_build_sources()
    ver = a.version or "1.0.0.0"
    return ssh(f'cmd /c "%USERPROFILE%\\farpoint\\driver\\windows\\build.cmd {EWDK_DRIVE}\\ {HOST_DIR}\\idd {ver} "{CERT}""',
               check=False).returncode


def cmd_cam_build(_a) -> int:
    """Build farpoint_cam.dll (the virtual camera's media source) in the guest with the EWDK; in C:\\farpoint\\dist."""
    cmd_build_sources()
    return ssh(f'cmd /c "%USERPROFILE%\\farpoint\\camera\\windows\\build.cmd {EWDK_DRIVE}\\ {HOST_DIR}\\dist "{CERT}""',
               check=False).returncode


def cmd_audio_build(a) -> int:
    """Build farpoint-audio (virtual speakers + microphone) in the guest with the EWDK; in C:\\farpoint\\audio."""
    cmd_build_sources()
    ver = a.version or "1.0.0.0"
    return ssh(f'cmd /c "%USERPROFILE%\\farpoint\\driver\\windows-audio\\build.cmd {EWDK_DRIVE}\\ {HOST_DIR}\\audio {ver} "{CERT}""',
               check=False).returncode


def cmd_installer(a) -> int:
    """The Windows host installer (packaging/windows/farpoint-host.nsi): build/windows-installer/Farpoint-Host-Setup-<v>.exe.
    Needs the host (build), the camera DLL (cam-build, after build: build empties dist) and the display driver
    (driver-build) in C:\\farpoint; usbip-win2's installer from build/usbip-win2."""
    count = subprocess.run(["git", "-C", str(ROOT), "rev-list", "--count", "HEAD"], check=True,
                           capture_output=True, text=True).stdout.strip()
    version = a.version or f"0.2.{count}"
    usbip = sorted((ROOT / "build/usbip-win2").glob("USBip-*-x64.exe"))
    if not usbip:
        print("build/usbip-win2/USBip-<version>-x64.exe missing (usbip-win2 release, github.com/vadimgrn/usbip-win2)")
        return 1
    missing = sh("for f in dist/farpoint-host.exe dist/farpoint_cam.dll idd/farpoint_idd.inf idd/farpoint_idd.dll "
                 "idd/farpoint_idd.cat; do [ -f /c/farpoint/$f ] || echo $f; done", check=False,
                 capture_output=True, text=True).stdout.split()
    if missing:
        print("missing in C:\\farpoint: " + ", ".join(missing) + "  (build; cam-build; driver-build)")
        return 1
    sh("pacman -S --needed --noconfirm mingw-w64-ucrt-x86_64-nsis >/dev/null")
    # (only what runs: the camera build leaves its objects, .lib/.exp/.pdb in dist)
    sh("rm -rf /c/farpoint/pkg && mkdir -p /c/farpoint/pkg/dist /c/farpoint/pkg/idd && "
       "cp /c/farpoint/dist/*.exe /c/farpoint/dist/*.dll /c/farpoint/pkg/dist/ && "
       "cp /c/farpoint/idd/farpoint_idd.inf /c/farpoint/idd/farpoint_idd.dll /c/farpoint/idd/farpoint_idd.cat /c/farpoint/pkg/idd/")
    sh("cat > /c/farpoint/pkg/usbip-setup.exe", input=usbip[-1].read_bytes())
    sh("cat > /c/farpoint/pkg/LICENSE.txt", input=(ROOT / "LICENSE").read_bytes())
    sh("cat > /c/farpoint/pkg/farpoint-host.nsi", input=(ROOT / "packaging/windows/farpoint-host.nsi").read_bytes())
    ps(f"""$c = Get-ChildItem Cert:\\LocalMachine\\My | Where-Object Subject -eq 'CN={CERT}' | Select-Object -First 1
Export-Certificate -Cert $c -FilePath C:\\farpoint\\pkg\\farpoint-test.cer -Type CERT | Out-Null""")
    out = f"Farpoint-Host-Setup-{version}.exe"
    r = sh(f"cd /c/farpoint/pkg && makensis -V2 -DVERSION={version} '-DSRC=C:\\farpoint\\pkg' "
           f"'-DOUT=C:\\farpoint\\{out}' farpoint-host.nsi", check=False)
    if r.returncode:
        return r.returncode
    dest = ROOT / "build/windows-installer"
    dest.mkdir(parents=True, exist_ok=True)
    (dest / out).write_bytes(sh(f"cat /c/farpoint/{out}", capture_output=True).stdout)
    print(f"{dest / out}  ({(dest / out).stat().st_size // 1024 // 1024} MB, usbip-win2 {usbip[-1].name})")
    return 0


def cmd_host_start(a) -> int:
    """Install (or update) and start the FarpointHost service: the host as SYSTEM in the console session."""
    exe = f"{HOST_DIR}\\dist\\farpoint-host.exe"
    args = " ".join(x for x in a.args if x != "--")   # (host-start -- --dump DIR)
    ssh(f"schtasks /delete /f /tn {TASK}", check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)   # (before the service)
    r = ssh(f"{exe} --install-service {args}", check=False)
    time.sleep(3)
    cmd_log(argparse.Namespace(lines=3))
    return r.returncode


def cmd_host_stop(_a, quiet=False) -> int:
    r = ssh("sc stop FarpointHost", check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(30):   # the exe can't be replaced while the service or its host runs
        if ssh('tasklist /fi "imagename eq farpoint-host.exe" | find /c "farpoint-host" >nul', check=False).returncode != 0:
            break
        time.sleep(0.5)
    else:
        ssh("taskkill /im farpoint-host.exe /f", check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if not quiet:
        print("stopped" if r.returncode == 0 else "not running")
    return 0


LOG = "/c/ProgramData/Farpoint/host.log"


def cmd_log(a) -> int:
    return sh(f"tail -n {a.lines} {LOG}", check=False).returncode


def main(argv=None) -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("install"); s.add_argument("--iso", default=str(DEFAULT_ISO)); s.set_defaults(f=cmd_install)
    s = sub.add_parser("up"); s.add_argument("--lan", action="store_true"); s.add_argument("--dvd"); s.set_defaults(f=cmd_up)
    sub.add_parser("down").set_defaults(f=cmd_down)
    sub.add_parser("status").set_defaults(f=cmd_status)
    sub.add_parser("destroy").set_defaults(f=cmd_destroy)
    sub.add_parser("provision").set_defaults(f=cmd_provision)
    sub.add_parser("build").set_defaults(f=cmd_build)
    sub.add_parser("driver-cert").set_defaults(f=cmd_driver_cert)
    s = sub.add_parser("driver-build"); s.add_argument("--version"); s.set_defaults(f=cmd_driver_build)
    s = sub.add_parser("cam-build"); s.set_defaults(f=cmd_cam_build)
    s = sub.add_parser("audio-build"); s.add_argument("--version"); s.set_defaults(f=cmd_audio_build)
    s = sub.add_parser("installer"); s.add_argument("--version"); s.set_defaults(f=cmd_installer)
    s = sub.add_parser("host-start"); s.add_argument("args", nargs=argparse.REMAINDER); s.set_defaults(f=cmd_host_start)
    sub.add_parser("host-stop").set_defaults(f=cmd_host_stop)
    s = sub.add_parser("log"); s.add_argument("lines", nargs="?", type=int, default=40); s.set_defaults(f=cmd_log)
    s = sub.add_parser("sh"); s.add_argument("command"); s.set_defaults(f=lambda a: sh(a.command, check=False).returncode)
    s = sub.add_parser("ps"); s.add_argument("script"); s.set_defaults(f=lambda a: ps(a.script, check=False).returncode)
    s = sub.add_parser("cmd"); s.add_argument("command"); s.set_defaults(f=lambda a: ssh(a.command, check=False).returncode)
    s = sub.add_parser("screenshot"); s.add_argument("path", nargs="?", default=str(STATE / "screen.png"))
    s.set_defaults(f=lambda a: (qmp("screendump", filename=str(Path(a.path).resolve()), format="png"), print(a.path))[0] or 0)
    a = p.parse_args(argv)
    return a.f(a)


if __name__ == "__main__":
    sys.exit(main())
