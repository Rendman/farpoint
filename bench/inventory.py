#!/usr/bin/env python3
"""Read-only bench inventory for one Linux machine (Farpoint milestone 0).

Standard library only, so it can be piped to a remote machine:

    ssh user@host python3 - --role client < bench/inventory.py > client.json

Every field is either an observed value or an explicit ``{"unknown": reason}``.
Nothing is changed on the machine. Identifiers that could single out a device
(hostname, MAC addresses, EDID/USB serial numbers) are replaced by short
SHA-256 digests: still stable for matching across runs, but not the raw value.
Horizon/VDI isolation: USB inventory is limited to HID devices and hubs (the
KVM path); other USB devices are only counted, never identified.
"""

from __future__ import annotations

import argparse
import datetime as _dt
import hashlib
import json
import os
import platform
import re
import shutil
import socket
import subprocess
import sys
from pathlib import Path

SCHEMA = "farpoint.bench.inventory/1"
SYS = Path("/sys")


def unknown(reason: str) -> dict:
    return {"unknown": reason}


def digest(value: str | bytes, length: int = 12) -> str:
    if isinstance(value, str):
        value = value.encode()
    return hashlib.sha256(value).hexdigest()[:length]


def read(path: Path, binary: bool = False):
    try:
        return path.read_bytes() if binary else path.read_text(errors="replace").strip()
    except OSError:
        return None


def run(cmd: list[str], timeout: float = 8.0, env: dict | None = None) -> dict:
    exe = shutil.which(cmd[0])
    if not exe:
        return {"status": "missing", "command": cmd[0]}
    try:
        res = subprocess.run([exe, *cmd[1:]], capture_output=True, text=True,
                             errors="replace", timeout=timeout, check=False,
                             env={**os.environ, **(env or {})})
    except subprocess.TimeoutExpired:
        return {"status": "timeout", "command": cmd[0]}
    except OSError as exc:
        return {"status": "error", "command": cmd[0], "error": str(exc)}
    return {"status": "ok" if res.returncode == 0 else "failed",
            "exit_code": res.returncode, "stdout": res.stdout, "stderr": res.stderr[:2000]}


# --------------------------------------------------------------------------- EDID

def _pnp_id(b: bytes) -> str:
    v = (b[0] << 8) | b[1]
    return "".join(chr(((v >> s) & 0x1F) + 64) for s in (10, 5, 0))


def parse_edid(raw: bytes) -> dict:
    """Parse the identity and preferred timing from an EDID base block."""
    if len(raw) < 128 or raw[:8] != b"\x00\xff\xff\xff\xff\xff\xff\x00":
        return {"valid": False, "bytes": len(raw)}
    out: dict = {
        "valid": True,
        "bytes": len(raw),
        "sha256": digest(raw, 16),
        "manufacturer": _pnp_id(raw[8:10]),
        "product_code": int.from_bytes(raw[10:12], "little"),
        "serial_number_digest": digest(raw[12:16]) if any(raw[12:16]) else None,
        "manufacture_week": raw[16],
        "manufacture_year": raw[17] + 1990,
        "edid_version": f"{raw[18]}.{raw[19]}",
        "extension_blocks": raw[126],
        "checksum_ok": sum(raw[:128]) % 256 == 0,
        "name": None,
        "serial_string_digest": None,
        "preferred_timing": None,
    }
    for off in (54, 72, 90, 108):
        d = raw[off:off + 18]
        pixclk = int.from_bytes(d[0:2], "little")
        if pixclk:
            ha = d[2] | (d[4] >> 4) << 8
            hb = d[3] | (d[4] & 0xF) << 8
            va = d[5] | (d[7] >> 4) << 8
            vb = d[6] | (d[7] & 0xF) << 8
            if out["preferred_timing"] is None and (ha + hb) and (va + vb):
                out["preferred_timing"] = {
                    "width": ha, "height": va,
                    "pixel_clock_khz": pixclk * 10,
                    "refresh_hz": round(pixclk * 10_000 / ((ha + hb) * (va + vb)), 3),
                }
            continue
        text = d[5:18].split(b"\n")[0].decode("ascii", "replace").strip()
        if d[3] == 0xFC:
            out["name"] = text
        elif d[3] == 0xFF and text:
            out["serial_string_digest"] = digest(text)
    return out


# --------------------------------------------------------------------------- sections

def section_system() -> dict:
    osr = {}
    try:
        osr = platform.freedesktop_os_release()
    except OSError:
        pass
    cpu = None
    for line in (read(Path("/proc/cpuinfo")) or "").splitlines():
        if line.startswith("model name"):
            cpu = line.split(":", 1)[1].strip()
            break
    mem_kb = None
    m = re.search(r"MemTotal:\s+(\d+)", read(Path("/proc/meminfo")) or "")
    if m:
        mem_kb = int(m.group(1))
    libc = run(["ldd", "--version"])
    return {
        "hostname_digest": digest(socket.gethostname()),
        "os": {k: osr.get(k) for k in ("ID", "NAME", "VERSION_ID", "PRETTY_NAME", "BUILD_ID")},
        "kernel": platform.release(),
        "kernel_cmdline_has": {
            k: k in (read(Path("/proc/cmdline")) or "")
            for k in ("amdgpu.", "i915.", "nomodeset", "video=")
        },
        "architecture": platform.machine(),
        "cpu_model": cpu or unknown("no model name in /proc/cpuinfo"),
        "cpu_count": os.cpu_count(),
        "memory_gib": round(mem_kb / 1048576, 1) if mem_kb else unknown("no MemTotal"),
        "libc": (libc.get("stdout") or "").splitlines()[0] if libc["status"] == "ok" else unknown(libc["status"]),
        "python": platform.python_version(),
    }


def _processes() -> set[str]:
    names = set()
    for p in Path("/proc").iterdir():
        if p.name.isdigit():
            c = read(p / "comm")
            if c:
                names.add(c)
    return names


COMPOSITORS = {
    "kwin_wayland": "KWin (Wayland)", "kwin_x11": "KWin (X11)", "gnome-shell": "Mutter/GNOME Shell",
    "Xorg": "Xorg server", "Xwayland": "Xwayland", "marco": "Marco (MATE)", "mutter": "Mutter",
    "weston": "Weston", "sway": "Sway", "Hyprland": "Hyprland", "lightdm": "LightDM",
    "gdm": "GDM", "sddm": "SDDM", "horizon-client": "Omnissa Horizon client",
    "vmware-view": "Omnissa Horizon client", "sunshine": "Sunshine", "moonlight": "Moonlight",
}


def section_session() -> dict:
    procs = _processes()
    return {
        "xdg_session_type": os.environ.get("XDG_SESSION_TYPE") or unknown("not set in this environment (e.g. SSH)"),
        "xdg_current_desktop": os.environ.get("XDG_CURRENT_DESKTOP") or unknown("not set in this environment"),
        "running": sorted(v for k, v in COMPOSITORS.items() if k in procs),
    }


def _gpu_name(slot: str) -> str | None:
    r = run(["lspci", "-s", slot, "-nn"])
    if r["status"] == "ok" and r["stdout"].strip():
        return r["stdout"].strip().split(" ", 1)[1]
    return None


def _module_version(driver: str):
    v = read(SYS / "module" / driver / "version")
    return v or None


def _vaapi(render: Path) -> dict:
    r = run(["vainfo", "--display", "drm", "--device", str(render)])
    if r["status"] != "ok":
        detail = (r.get("stderr") or r.get("stdout") or "").strip().splitlines()
        return unknown(f"vainfo {r['status']}" + (f": {' | '.join(detail[-3:])}" if detail else ""))
    text = r["stdout"] + r.get("stderr", "")
    drv = re.search(r"Driver version:\s*(.+)", text)
    decode, encode = set(), set()
    for prof, ep in re.findall(r"(VAProfile\w+)\s*:\s*(VAEntrypoint\w+)", text):
        p = prof.removeprefix("VAProfile")
        if ep == "VAEntrypointVLD":
            decode.add(p)
        elif ep.startswith("VAEntrypointEnc"):
            encode.add(f"{p} ({ep.removeprefix('VAEntrypoint')})")
    return {"driver": drv.group(1).strip() if drv else None,
            "decode": sorted(decode), "encode": sorted(encode)}


def _gl_renderer() -> dict:
    for cmd in (["eglinfo", "-B"], ["glxinfo", "-B"]):
        r = run(cmd)
        if r["status"] == "ok":
            text = r["stdout"]
            ren = re.findall(r"OpenGL (?:core profile |ES profile )?renderer(?: string)?:\s*(.+)", text)
            ver = re.findall(r"OpenGL (?:core profile |ES profile )?version string:\s*(.+)", text)
            if ren:
                return {"tool": cmd[0], "renderers": sorted(set(ren)), "versions": sorted(set(ver))}
    return unknown("eglinfo/glxinfo unavailable, failed, or reported no renderer")


def _vulkan() -> dict | list:
    r = run(["vulkaninfo", "--summary"], timeout=15)
    if r["status"] != "ok":
        return unknown(f"vulkaninfo {r['status']}")
    devs, cur = [], None
    for line in r["stdout"].splitlines():
        m = re.match(r"\s*(deviceName|driverName|driverInfo|apiVersion|deviceType)\s*=\s*(.+)", line)
        if not m:
            continue
        if m.group(1) == "apiVersion" and cur and "apiVersion" in cur:
            cur = None
        if cur is None:
            cur = {}
            devs.append(cur)
        cur[m.group(1)] = m.group(2).strip()
    return devs


def section_gpus() -> list:
    gpus = []
    for card in sorted((SYS / "class/drm").glob("card[0-9]*")):
        if "-" in card.name:
            continue
        dev = card / "device"
        driver_link = dev / "driver"
        driver = os.path.basename(os.readlink(driver_link)) if driver_link.exists() else None
        slot = os.path.basename(os.path.realpath(dev))
        renders = sorted(p.name for p in (dev / "drm").glob("renderD*")) if (dev / "drm").exists() else []
        entry = {
            "card": card.name,
            "bus_id": slot,
            "pci_id": f"{(read(dev / 'vendor') or '?')[2:]}:{(read(dev / 'device') or '?')[2:]}",
            "name": _gpu_name(slot) or unknown("lspci unavailable"),
            "kernel_driver": driver or unknown("no bound driver"),
            "module_version": _module_version(driver) if driver else None,
            "boot_vga": read(dev / "boot_vga") == "1",
            "render_nodes": renders,
            "vaapi": _vaapi(Path("/dev/dri") / renders[0]) if renders else unknown("no render node"),
        }
        gpus.append(entry)
    return gpus


def section_connectors() -> list:
    conns = []
    for c in sorted((SYS / "class/drm").glob("card[0-9]*-*")):
        status = read(c / "status")
        if status is None:
            continue
        raw = read(c / "edid", binary=True) or b""
        conns.append({
            "connector": c.name.split("-", 1)[1],
            "card": c.name.split("-", 1)[0],
            "connector_id": read(c / "connector_id"),
            "status": status,
            "enabled": read(c / "enabled"),
            "dpms": read(c / "dpms"),
            "modes": list(dict.fromkeys((read(c / "modes") or "").split())),
            "edid": parse_edid(raw) if raw else None,
        })
    return conns


def _kscreen() -> dict | None:
    r = run(["kscreen-doctor", "-j"])
    if r["status"] != "ok":
        return None
    try:
        data = json.loads(r["stdout"])
    except ValueError:
        return None
    outs = []
    for o in data.get("outputs", []):
        cur = next((m for m in o.get("modes", []) if m.get("id") == o.get("currentModeId")), None)
        outs.append({
            "connector": o.get("name"), "enabled": o.get("enabled"),
            "width": cur["size"]["width"] if cur else None,
            "height": cur["size"]["height"] if cur else None,
            "refresh_hz": round(cur["refreshRate"], 3) if cur else None,
            "position": [o.get("pos", {}).get("x"), o.get("pos", {}).get("y")],
            "scale": o.get("scale"), "rotation": o.get("rotation"),
            "primary": o.get("priority") == 1 if "priority" in o else o.get("primary"),
            "vrr_policy": o.get("vrrPolicy"), "hdr": o.get("hdr"),
        })
    return {"source": "kscreen-doctor", "outputs": outs}


_XRANDR_OUT = re.compile(r"^(\S+) connected (primary )?(?:(\d+)x(\d+)\+(-?\d+)\+(-?\d+))?\s*(\w+)?")


def _xrandr() -> dict | None:
    r = run(["xrandr", "--query"])
    if r["status"] != "ok":
        return None
    outs, cur = [], None
    for line in r["stdout"].splitlines():
        m = _XRANDR_OUT.match(line)
        if m:
            cur = {"connector": m.group(1), "primary": bool(m.group(2)),
                   "enabled": m.group(3) is not None,
                   "width": int(m.group(3)) if m.group(3) else None,
                   "height": int(m.group(4)) if m.group(4) else None,
                   "position": [int(m.group(5)), int(m.group(6))] if m.group(5) else None,
                   "rotation": m.group(7) if m.group(7) and not m.group(7).startswith("(") else "normal",
                   "refresh_hz": None}
            outs.append(cur)
        elif cur is not None and line.startswith("   ") and "*" in line:
            rate = re.search(r"([\d.]+)\*", line)
            cur["refresh_hz"] = float(rate.group(1)) if rate else None
        elif not line.startswith(" "):
            cur = None
    return {"source": "xrandr", "outputs": outs}


def section_active_layout() -> dict:
    """The desktop's actual arrangement; only visible from inside the session."""
    for probe in (_kscreen, _xrandr):
        got = probe()
        if got and got["outputs"]:
            return got
    return unknown("no kscreen-doctor/xrandr access from this environment; "
                   "run from a terminal inside the graphical session")


def section_network() -> list:
    nics = []
    for n in sorted((SYS / "class/net").iterdir()):
        if not (n / "device").exists():
            continue
        speed = read(n / "speed")
        drv = n / "device/driver"
        nics.append({
            "interface": n.name,
            "kind": "wireless" if (n / "wireless").exists() else "wired",
            "driver": os.path.basename(os.readlink(drv)) if drv.exists() else None,
            "operstate": read(n / "operstate"),
            "speed_mbps": int(speed) if speed and speed.lstrip("-").isdigit() and int(speed) > 0 else None,
            "duplex": read(n / "duplex"),
            "mtu": int(read(n / "mtu") or 0) or None,
            "mac_digest": digest(read(n / "address") or ""),
        })
    return nics


HID, HUB = "03", "09"


def section_usb() -> dict:
    """HID devices and hubs only (the KVM-switched path). Others are counted."""
    devices, other = [], 0
    for d in sorted((SYS / "bus/usb/devices").glob("*")):
        if ":" in d.name or not (d / "idVendor").exists():
            continue
        classes = {read(d / "bDeviceClass")}
        for intf in d.glob(f"{d.name}:*"):
            classes.add(read(intf / "bInterfaceClass"))
        classes.discard(None)
        if not classes & {HID, HUB}:
            other += 1
            continue
        devices.append({
            "port_path": d.name,  # bus-port.port...; stable per physical port
            "vid_pid": f"{read(d / 'idVendor')}:{read(d / 'idProduct')}",
            "product": read(d / "product"),
            "manufacturer": read(d / "manufacturer"),
            "classes": sorted(classes),
            "speed_mbps": read(d / "speed"),
            "serial_digest": digest(read(d / "serial")) if read(d / "serial") else None,
        })
    return {"hid_and_hubs": devices, "other_devices_count": other,
            "policy": "non-HID/non-hub devices are not identified (Horizon/VDI isolation)"}


def section_tools() -> dict:
    return {t: bool(shutil.which(t)) for t in (
        "vainfo", "vulkaninfo", "eglinfo", "glxinfo", "edid-decode", "modetest", "kscreen-doctor",
        "xrandr", "ethtool", "ffmpeg", "qemu-system-x86_64", "sunshine", "moonlight", "gcc", "g++",
        "clang", "make", "ninja", "cmake", "pkg-config", "iperf3")}


def collect(role: str) -> dict:
    return {
        "schema": SCHEMA,
        "role": role,
        "collected_utc": _dt.datetime.now(_dt.timezone.utc).isoformat(timespec="seconds"),
        "collected_from": "ssh" if os.environ.get("SSH_CONNECTION") else "local",
        "system": section_system(),
        "session": section_session(),
        "gpus": section_gpus(),
        "gl": _gl_renderer(),
        "vulkan": _vulkan(),
        "connectors": section_connectors(),
        "active_layout": section_active_layout(),
        "network": section_network(),
        "usb": section_usb(),
        "tools": section_tools(),
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--role", required=True, choices=["dev", "client", "guest", "host"],
                    help="bench role of this machine")
    ap.add_argument("-o", "--output", help="write JSON here instead of stdout")
    args = ap.parse_args(argv)
    if sys.platform != "linux":
        print("inventory.py supports Linux only", file=sys.stderr)
        return 2
    text = json.dumps(collect(args.role), indent=2) + "\n"
    if args.output:
        Path(args.output).write_text(text)
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
