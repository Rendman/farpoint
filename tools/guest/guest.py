#!/usr/bin/env python3
"""Disposable Debian 13 test guest for Farpoint driver work (M1).

The guest runs the *same kernel* as the dev machine, so one farpoint-drm build
loads in the guest now and on the host later (M3). QEMU boots the host kernel
directly. The host's module tree for that kernel is shared read-only over
virtiofs (built into the kernel), and a tiny initramfs (tools/guest/init.c,
statically linked; busybox is only the rescue shell) mounts it at
/usr/lib/modules/<release> before handing over to Debian's init. Nothing is
copied, and the guest follows host kernel updates.

(Debian's own 6.12 kernel resets in a loop under this host's KVM before it
prints anything, so the guest never uses it.)

    python3 tools/guest/guest.py prepare        # verify image, create disk/seed/key
    python3 tools/guest/guest.py up             # boot; first boot runs cloud-init
    python3 tools/guest/guest.py ssh 'uname -r'
    python3 tools/guest/guest.py push FILE...   # copy files to ~/ in the guest
    python3 tools/guest/guest.py status | serial | down | destroy

Recovery: the serial console is logged to build/guest/serial.log. Everything
lives under build/guest (ignored by git, owner-only). No host packages,
services, devices or firewall rules are changed; SSH is forwarded on
127.0.0.1 only.
"""

from __future__ import annotations

import argparse
import base64
import hashlib
import json
import os
import platform
import resource
import signal
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
STATE = ROOT / "build/guest"
IMAGE = "debian-13-generic-amd64-20261001-2618.qcow2"
URL = f"https://cloud.debian.org/images/cloud/trixie/20261001-2618/{IMAGE}"
SHA512 = ("6f0f93335bdef4ccf523c4317cc663ea52ca23b862667785f3d6d186ab4674a9"
          "37385ccff0c55996b4b2e4c19e440cdf211e2a75ffa2f6548037ab43950c841d")
LOCAL_COPY = Path(os.environ.get("FARPOINT_GUEST_IMAGE_CACHE", "/nonexistent")) / IMAGE  # optional: a folder holding the image, to avoid re-downloading
PORT = 48322
DISK_GB = 24
PACKAGES = ["libdrm-tests", "kmod", "zstd", "rsync", "python3", "strace", "pciutils", "usbutils",
            "g++", "make", "pkg-config", "libdrm-dev",
            # M1 compositor checks (render GPU is virtio-gpu with virgl)
            "kwin-wayland", "mutter", "libkscreen-bin", "weston", "mesa-utils", "libgl1-mesa-dri",
            "libegl-mesa0", "mesa-vulkan-drivers", "wayland-utils", "libwayland-dev", "wayland-protocols",
            "libegl-dev", "libgles-dev", "dbus-user-session", "xwayland", "qt6-wayland",
            # M2 host sender and client builds (the guest has no hardware H.264 encoder: x264)
            "libavcodec-dev", "libavutil-dev", "libswscale-dev", "libva-dev", "libx264-dev", "ffmpeg",
            "vainfo", "mesa-va-drivers", "konsole", "breeze",
            # session audio (host capture + Opus, client playback + resampling)
            "libpipewire-0.3-dev", "libopus-dev", "libspeexdsp-dev", "pipewire", "wireplumber",
            # client: Farstation controls sidebar text
            "libfreetype-dev"]
KREL = platform.release()
MODDIR = Path(f"/usr/lib/modules/{KREL}")
VMLINUZ = MODDIR / "vmlinuz"
VIRTIOFSD = Path("/usr/lib/virtiofsd")
BUSYBOX = Path("/usr/lib/initcpio/busybox")
MEM_MB = 6144
CONTROL_PORT = 47100  # common/farpoint_proto.h
RENDER_NODE = Path("/dev/dri/renderD128")  # host GPU that renders virgl (RX 6800 on the bench)

INIT_SRC = Path(__file__).with_name("init.c")  # static /init (busybox lacks mount)


def cpio_newc(entries: list[tuple[str, int, bytes]]) -> bytes:
    """Minimal 'newc' cpio writer: (path, mode, data) entries, owned by root."""
    out = bytearray()
    for ino, (name, mode, data) in enumerate(entries + [("TRAILER!!!", 0, b"")], 1):
        nb = name.encode() + b"\0"
        hdr = "070701" + "".join(f"{v:08X}" for v in (
            ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(nb), 0))
        out += hdr.encode() + nb
        out += b"\0" * (-len(out) % 4)
        out += data
        out += b"\0" * (-len(out) % 4)
    return bytes(out)


def build_initramfs() -> Path:
    libs = ["/usr/lib/libc.so.6", "/usr/lib/libcrypt.so.2", "/usr/lib64/ld-linux-x86-64.so.2"]
    dirs = ["bin", "lib64", "usr", "usr/lib", "usr/lib64"]
    entries = [(d, 0o040755, b"") for d in dirs]
    entries.append(("bin/busybox", 0o100755, BUSYBOX.read_bytes()))
    for lib in libs:
        data = Path(lib).resolve().read_bytes()
        name = Path(lib).name
        for d in ("usr/lib", "lib64", "usr/lib64"):
            entries.append((f"{d}/{name}", 0o100755, data))
    init_bin = STATE / "init"
    run(["gcc", "-static", "-Os", "-Wall", "-Werror", "-o", init_bin, INIT_SRC])
    entries.append(("init", 0o100755, init_bin.read_bytes()))
    path = STATE / "initrd.cpio"
    path.write_bytes(cpio_newc(entries))
    return path


def run(args, **kw):
    return subprocess.run([str(a) for a in args], check=True, **kw)


def ssh_base() -> list[str]:
    return ["ssh", "-i", str(STATE / "id_ed25519"), "-p", str(PORT),
            "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes", "-o", "LogLevel=ERROR",
            "-o", "StrictHostKeyChecking=accept-new", "-o", "ConnectTimeout=3",
            "-o", f"UserKnownHostsFile={STATE / 'known_hosts'}", "farpoint@127.0.0.1"]


def ssh(command: str, check: bool = True, **kw):
    return subprocess.run(ssh_base() + [command], check=check, **kw)


def qmp(command: str, **arguments):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
        c.settimeout(5)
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


def qemu_pid() -> int | None:
    """PID of this guest's QEMU process if it still exists (even after QMP is gone)."""
    try:
        pid = int((STATE / "qemu.pid").read_text().strip())
        cmdline = Path(f"/proc/{pid}/cmdline").read_bytes()
    except (OSError, ValueError):
        return None
    return pid if b"farpoint-m1" in cmdline else None


def wait_qemu_exit(timeout: float = 60) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if not qemu_pid():
            return True
        time.sleep(0.5)
    return False


def running() -> bool:
    try:
        qmp("query-status")
        return True
    except (OSError, RuntimeError, ValueError):
        return False


def cloud_config(pubkey: str) -> str:
    provision = (ROOT / "tools/guest/provision.sh").read_bytes()
    cfg = {
        "hostname": "farpoint-m1",
        "ssh_pwauth": False, "disable_root": True,
        "users": [{"name": "farpoint", "shell": "/bin/bash", "lock_passwd": True,
                   "groups": ["video", "render"], "sudo": "ALL=(ALL) NOPASSWD:ALL",
                   "ssh_authorized_keys": [pubkey]}],
        "package_update": True, "packages": PACKAGES,
        "write_files": [{"path": "/root/provision.sh", "permissions": "0700", "encoding": "b64",
                         "content": base64.b64encode(provision).decode()}],
        "runcmd": [["sh", "/root/provision.sh"]],
    }
    return "#cloud-config\n" + json.dumps(cfg, indent=2) + "\n"  # JSON is valid YAML


def cmd_prepare(_a) -> int:
    for tool in ("qemu-system-x86_64", "qemu-img", "ssh", "ssh-keygen", "mkfs.fat", "mcopy"):
        if not shutil.which(tool):
            raise SystemExit(f"missing tool: {tool}")
    if (STATE / "guest.qcow2").exists():
        raise SystemExit(f"{STATE/'guest.qcow2'} exists; use `destroy` first for a fresh guest")
    STATE.mkdir(parents=True, exist_ok=True)
    os.chmod(STATE, 0o700)
    base = STATE / IMAGE
    if not base.exists():
        if LOCAL_COPY.exists():
            shutil.copyfile(LOCAL_COPY, base)
        else:
            run(["curl", "-fL", "--proto", "=https", "-o", base, URL])
    with base.open("rb") as fh:
        if hashlib.file_digest(fh, "sha512").hexdigest() != SHA512:
            base.unlink()
            raise SystemExit("base image SHA-512 mismatch; removed it")
    run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "qcow2", "-b", base, STATE / "guest.qcow2",
         f"{DISK_GB}G"])
    key = STATE / "id_ed25519"
    run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "farpoint-m1-guest", "-f", key])
    (STATE / "user-data").write_text(cloud_config(key.with_suffix(".pub").read_text().strip()))
    (STATE / "meta-data").write_text("instance-id: farpoint-m1\nlocal-hostname: farpoint-m1\n")
    seed = STATE / "seed.img"
    run(["mkfs.fat", "-n", "CIDATA", "-C", seed, "2048"], stdout=subprocess.DEVNULL)
    run(["mcopy", "-i", seed, STATE / "user-data", STATE / "meta-data", "::"])
    (STATE / "provenance.json").write_text(json.dumps({
        "image_url": URL, "sha512": SHA512, "packages": PACKAGES, "host_kernel": KREL,
        "packages_snapshot_pinned": False}, indent=2) + "\n")
    print(f"prepared {STATE}; next: up")
    return 0


def stop_virtiofsd() -> None:
    """Stop a leftover virtiofsd for this guest (normally it exits when QEMU disconnects)."""
    pidfile = STATE / "vfs.sock.pid"
    try:
        pid = int(pidfile.read_text().strip())
        cmdline = Path(f"/proc/{pid}/cmdline").read_bytes()
    except (OSError, ValueError):
        return
    if b"virtiofsd" in cmdline and str(STATE / "vfs.sock").encode() in cmdline:
        os.kill(pid, signal.SIGTERM)
        for _ in range(30):
            if not Path(f"/proc/{pid}").exists():
                break
            time.sleep(0.1)


def start_virtiofsd() -> None:
    stop_virtiofsd()
    sock = STATE / "vfs.sock"
    sock.unlink(missing_ok=True)
    log = (STATE / "virtiofsd.log").open("w")
    subprocess.Popen([str(VIRTIOFSD), f"--socket-path={sock}", f"--shared-dir={MODDIR}",
                      "--readonly", "--sandbox=namespace", "--cache=always"],
                     stdout=log, stderr=log, start_new_session=True)
    for _ in range(50):  # it exits by itself when QEMU disconnects
        if sock.exists():
            return
        time.sleep(0.1)
    raise SystemExit(f"virtiofsd did not start; see {STATE/'virtiofsd.log'}")


def launch(gpu: bool = True, lan: bool = False) -> list[str]:
    # --lan: forward the Farpoint control port from every host address into the guest, so
    # Farstation can connect (video goes back out through QEMU's NAT; the client names its address).
    lan_fwd = f",hostfwd=tcp:0.0.0.0:{CONTROL_PORT}-:{CONTROL_PORT}" if lan else ""
    accel = (["-enable-kvm", "-cpu", "host"] if os.access("/dev/kvm", os.R_OK | os.W_OK)
             else ["-accel", "tcg", "-cpu", "max"])
    args = ["qemu-system-x86_64", "-name", "farpoint-m1", "-machine", "q35", *accel,
            "-m", str(MEM_MB), "-smp", "8", "-display", "none", "-vga", "none", "-monitor", "none",
            # virtiofs needs guest RAM shared with virtiofsd
            "-object", f"memory-backend-memfd,id=mem,size={MEM_MB}M,share=on", "-numa", "node,memdev=mem",
            "-chardev", f"socket,id=vfs,path={STATE / 'vfs.sock'}",
            "-device", "vhost-user-fs-pci,chardev=vfs,tag=hostmods",
            "-drive", f"file={STATE / 'guest.qcow2'},format=qcow2,if=virtio",
            "-drive", f"file={STATE / 'seed.img'},format=raw,if=virtio,readonly=on",
            "-netdev", f"user,id=n0,ipv6=off,hostfwd=tcp:127.0.0.1:{PORT}-:22{lan_fwd}",
            "-device", "virtio-net-pci,netdev=n0",
            "-serial", f"file:{STATE / 'serial.log'}",
            "-qmp", f"unix:{STATE / 'qmp.sock'},server=on,wait=off",
            "-pidfile", str(STATE / "qemu.pid"), "-daemonize",
            "-kernel", str(VMLINUZ), "-initrd", str(build_initramfs()),
            "-append", "console=ttyS0,115200 loglevel=6 panic=10"]
    if gpu:
        # A render GPU for compositors in the guest: virtio-gpu with virgl, rendered by the
        # host GPU through QEMU's headless EGL display (nothing is shown on the host).
        i = args.index("-display")
        args[i + 1] = f"egl-headless,rendernode={RENDER_NODE}"
        args += ["-device", "virtio-gpu-gl-pci,max_outputs=1"]
    return args


def cmd_up(a) -> int:
    if running():
        raise SystemExit("guest already running")
    for need in (VMLINUZ, VIRTIOFSD, BUSYBOX):
        if not need.exists():
            raise SystemExit(f"{need} not found")
    (STATE / "serial.log").unlink(missing_ok=True)
    start_virtiofsd()
    if qemu_pid():
        raise SystemExit("a previous QEMU for this guest is still exiting; try again shortly")
    # No core dumps: QEMU 11.1 with egl-headless crashes in Mesa's EGL teardown at exit (after
    # the guest is off), and dumping 6 GB of guest RAM delays the next start by minutes.
    run(launch(gpu=not a.no_gpu, lan=a.lan), preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_CORE, (0, 0)))
    print("waiting for SSH", end="", flush=True)
    first = not (STATE / "provisioned").exists()
    deadline = time.time() + (900 if first else 180)
    while time.time() < deadline:
        if ssh("true", check=False, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
            break
        print(".", end="", flush=True)
        time.sleep(3)
    else:
        print("\ntimed out; see", STATE / "serial.log")
        return 1
    if first:  # wait for cloud-init provisioning to finish
        print()
        r = ssh("cloud-init status --wait >/dev/null; cloud-init status --long | head -3; "
                "test -f /etc/farpoint-guest", check=False)
        if r.returncode == 0:
            (STATE / "provisioned").write_text(time.strftime("%Y-%m-%dT%H:%M:%S\n"))
    print()
    ssh("uname -r")
    return 0


def cmd_down(_a) -> int:
    if not running():
        print("guest not running")
        return 0
    qmp("system_powerdown")
    for _ in range(30):
        time.sleep(1)
        if not running():
            if not wait_qemu_exit():
                print("QEMU process still exiting after 60 s")
            stop_virtiofsd()
            print("guest stopped")
            return 0
    qmp("quit")
    time.sleep(1)
    stop_virtiofsd()
    print("guest did not power down in 30 s; quit QEMU")
    return 0


def cmd_destroy(_a) -> int:
    if running():
        raise SystemExit("stop the guest first (down)")
    for name in ("guest.qcow2", "seed.img", "user-data", "meta-data", "id_ed25519", "id_ed25519.pub",
                 "known_hosts", "serial.log", "provenance.json", "provisioned", "initrd.cpio",
                 "virtiofsd.log"):
        (STATE / name).unlink(missing_ok=True)
    print("removed the disposable guest (base image kept)")
    return 0


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("prepare")
    u = sub.add_parser("up")
    u.add_argument("--no-gpu", action="store_true", help="no virtio-gpu (KMS-only checks)")
    u.add_argument("--lan", action="store_true", help=f"expose the Farpoint control port {CONTROL_PORT} on the LAN")
    sub.add_parser("down")
    sub.add_parser("destroy")
    sub.add_parser("status")
    sub.add_parser("serial")
    s = sub.add_parser("ssh")
    s.add_argument("command", nargs="+")
    p = sub.add_parser("push")
    p.add_argument("files", nargs="+")
    a = ap.parse_args(argv)
    if a.cmd == "ssh":
        return ssh(" ".join(a.command), check=False).returncode
    if a.cmd == "push":
        return subprocess.run(["scp", "-q", "-i", str(STATE / "id_ed25519"), "-P", str(PORT),
                               "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes",
                               "-o", f"UserKnownHostsFile={STATE / 'known_hosts'}",
                               *a.files, "farpoint@127.0.0.1:"]).returncode
    if a.cmd == "status":
        print("running" if running() else "stopped")
        return 0
    if a.cmd == "serial":
        sys.stdout.write((STATE / "serial.log").read_text(errors="replace")[-6000:])
        return 0
    return {"prepare": cmd_prepare, "up": cmd_up,
            "down": cmd_down, "destroy": cmd_destroy}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
