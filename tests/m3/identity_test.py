#!/usr/bin/env python3
"""farpoint-drm display identity and native mode (FARPOINT_IOC_SET_IDENTITY / SET_MODE).

Runs as root in the test guest (no compositor needed):
    sudo python3 identity_test.py KO [EDID_FILE]

Gives output 0 a client monitor's identity (EDID_FILE, else a synthetic one) and the
2560x1440@59.951 CVT-RB mode that Farstation's panels run, then checks what the kernel exposes
to the desktop: the connector's EDID (identity bytes, name, serial text, preferred timing,
checksum), its mode list (only one 2560x1440 timing, preferred first), and INFO's serial.
Also checks that output 1 is untouched, reset, SET_TIMING still works, and bad input is refused.
"""
import ctypes
import errno
import fcntl
import glob
import os
import struct
import subprocess
import sys
import time

def IOC(d, nr, size):
    return (d << 30) | (size << 16) | (ord("F") << 8) | nr

W, R = 1, 2
INFO = IOC(R, 0x00, 16 + 4 * 80)
SET_CONNECTED = IOC(W, 0x01, 8)
SET_TIMING = IOC(R | W, 0x04, 16)
SET_MODE = IOC(R | W, 0x06, 32)
SET_IDENTITY = IOC(W, 0x07, 136)

# Farstation's AW2725DM mode: 241.5 MHz, 2560 2608 2640 2720, 1440 1443 1448 1481, +hsync -vsync
MODE_1440 = (241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, 0x1 | 0x8)

failures = []

def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what)
    if not ok:
        failures.append(what)

def synthetic_edid():
    e = bytearray(128)
    e[0:8] = b"\x00\xff\xff\xff\xff\xff\xff\x00"
    mfg = ((ord("T") - 64) << 10) | ((ord("S") - 64) << 5) | (ord("T") - 64)
    e[8], e[9] = mfg >> 8, mfg & 0xFF
    e[10:12] = struct.pack("<H", 0x1234)
    e[12:16] = struct.pack("<I", 0x0BADF00D)
    e[16], e[17], e[18], e[19], e[20] = 12, 2025 - 1990, 1, 4, 0xA5
    e[21], e[22], e[23] = 60, 34, 120
    e[25:35] = bytes(range(1, 11))
    e[54:56] = struct.pack("<H", 24150)          # a timing, with image size 597 x 336 mm
    e[66], e[67], e[68] = 597 & 0xFF, 336 & 0xFF, ((597 >> 8) << 4) | (336 >> 8)
    for off, tag, text in ((72, 0xFF, b"SN12345"), (90, 0xFC, b"TESTPANEL")):
        e[off + 3] = tag
        e[off + 5:off + 18] = (text + b"\n").ljust(13, b" ")
    e[127] = (-sum(e[:127])) & 0xFF
    return bytes(e)

def text_desc(e, tag):
    for d in range(54, 126, 18):
        if e[d] == 0 and e[d + 1] == 0 and e[d + 3] == tag:
            return e[d + 5:d + 18].split(b"\n")[0].rstrip(b" ").decode()
    return None

def dtd(e, d=54):
    pclk = struct.unpack_from("<H", e, d)[0]
    ha = e[d + 2] | (e[d + 4] >> 4) << 8
    va = e[d + 5] | (e[d + 7] >> 4) << 8
    return pclk, ha, va

def connector_dir(serial):
    """sysfs connector dir whose EDID carries this serial (bytes 12-15)."""
    for c in glob.glob("/sys/class/drm/card*-*"):
        try:
            e = open(c + "/edid", "rb").read()
        except OSError:
            continue
        if len(e) >= 128 and struct.unpack_from("<I", e, 12)[0] == serial:
            return c
    return None

def info(fd):
    buf = bytearray(16 + 4 * 80)
    fcntl.ioctl(fd, INFO, buf)
    outs = []
    for i in range(4):
        o = struct.unpack_from("<8I6Q", buf, 16 + i * 80)
        outs.append({"connected": o[1], "width": o[3], "height": o[4], "edid_serial": o[7]})
    return outs

def ioctl_err(fd, req, buf):
    try:
        fcntl.ioctl(fd, req, buf)
        return 0
    except OSError as ex:
        return ex.errno

def settle():
    """Re-probe every connector, as a compositor does on a hotplug event (the EDID is rebuilt then)."""
    time.sleep(0.2)
    for st in glob.glob("/sys/class/drm/card*-*/status"):
        try:
            with open(st, "w") as f:
                f.write("detect")
        except OSError:
            pass
    time.sleep(0.2)

def main():
    ko = sys.argv[1]
    client = open(sys.argv[2], "rb").read()[:128] if len(sys.argv) > 2 else synthetic_edid()
    subprocess.run(["rmmod", "farpoint_drm"], stderr=subprocess.DEVNULL)
    subprocess.run(["insmod", ko, "num_outputs=2", "start_connected=0"], check=True)
    settle()
    fd = os.open("/dev/farpoint-ctl", os.O_RDWR)
    try:
        run(fd, client)
    finally:
        for o in range(2):
            fcntl.ioctl(fd, SET_CONNECTED, struct.pack("<II", o, 0))
        os.close(fd)
        settle()
        subprocess.run(["rmmod", "farpoint_drm"])
    print("PASS" if not failures else f"FAIL ({len(failures)})")
    return 1 if failures else 0

def run(fd, client):
    serial = struct.unpack_from("<I", client, 12)[0]
    fcntl.ioctl(fd, SET_IDENTITY, struct.pack("<II", 0, 0) + client)
    mode = bytearray(struct.pack("<II8HII", 0, *MODE_1440, 0))
    fcntl.ioctl(fd, SET_MODE, mode)
    refresh = struct.unpack_from("<I", mode, 28)[0]
    check(59950 <= refresh <= 59951, f"SET_MODE 2560x1440 -> {refresh} mHz")
    for o in range(2):
        fcntl.ioctl(fd, SET_CONNECTED, struct.pack("<II", o, 1))
    settle()

    c0 = connector_dir(serial)
    check(c0 is not None, f"connector with the client serial {serial:08x}: {c0}")
    if not c0:
        return
    e = open(c0 + "/edid", "rb").read()
    check(len(e) == 128 and sum(e) % 256 == 0, "EDID 128 bytes, checksum valid")
    check(e[8:18] == client[8:18], "manufacturer, product, serial, week, year copied (bytes 8-17)")
    check(e[21:24] == client[21:24] and e[25:35] == client[25:35], "size, gamma, chromaticity copied")
    check(text_desc(e, 0xFC) == text_desc(client, 0xFC), f"name {text_desc(e, 0xFC)!r}")
    check(text_desc(e, 0xFF) == text_desc(client, 0xFF), f"serial text {text_desc(e, 0xFF)!r}")
    check(dtd(e) == (24150, 2560, 1440), f"preferred timing {dtd(e)}")
    check(dtd(e, 72)[1:] == (1920, 1080), f"second timing {dtd(e, 72)}")
    modes = open(c0 + "/modes").read().split()
    check(modes[:1] == ["2560x1440"] and modes.count("2560x1440") == 1,
          f"modes: 2560x1440 first and only once ({' '.join(modes[:6])} ...)")
    outs = info(fd)
    check(outs[0]["edid_serial"] == serial, f"INFO edid_serial {outs[0]['edid_serial']:08x}")

    c1 = connector_dir(0xFA000002)
    e1 = open(c1 + "/edid", "rb").read() if c1 else b""
    check(bool(c1) and text_desc(e1, 0xFC) == "FARPOINT-2" and dtd(e1)[1:] == (1920, 1080),
          "output 1 keeps the farpoint identity and 1920x1080")

    fcntl.ioctl(fd, SET_IDENTITY, struct.pack("<II", 0, 1) + bytes(128))
    settle()
    c0r = connector_dir(0xFA000001)
    er = open(c0r + "/edid", "rb").read() if c0r else b""
    check(bool(c0r) and text_desc(er, 0xFC) == "FARPOINT-1" and dtd(er)[1:] == (2560, 1440),
          "reset: farpoint identity back, mode kept")

    t = bytearray(struct.pack("<4I", 0, 1920, 1080, 59951))
    fcntl.ioctl(fd, SET_TIMING, t)
    settle()
    er = open(connector_dir(0xFA000001) + "/edid", "rb").read()
    check(dtd(er) == (14838, 1920, 1080) and dtd(er, 72)[1:] == (2560, 1440),
          f"SET_TIMING still gives 1920x1080 preferred ({dtd(er)}), 2560x1440 second")

    bad = bytearray(client)
    bad[0] = 1
    check(ioctl_err(fd, SET_IDENTITY, struct.pack("<II", 0, 0) + bytes(bad)) == errno.EINVAL,
          "identity without an EDID header refused")
    check(ioctl_err(fd, SET_IDENTITY, struct.pack("<II", 7, 0) + client) == errno.EINVAL,
          "identity for a missing output refused")
    vfp = list(MODE_1440)
    vfp[6], vfp[7] = 1440 + 64, 1440 + 69                  # vsync offset 64: no room in the EDID
    check(ioctl_err(fd, SET_MODE, bytearray(struct.pack("<II8HII", 0, *vfp, 0))) == errno.EINVAL,
          "mode with a vsync offset over 63 refused")
    slow = list(MODE_1440)
    slow[0] = 24150                                        # 6 Hz
    check(ioctl_err(fd, SET_MODE, bytearray(struct.pack("<II8HII", 0, *slow, 0))) == errno.EINVAL,
          "6 Hz mode refused")

if __name__ == "__main__":
    sys.exit(main())
