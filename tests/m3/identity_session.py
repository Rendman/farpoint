#!/usr/bin/env python3
"""Host side of display identity, end to end, without Farstation.

Runs as root in the test guest with farpoint-drm loaded (start_connected=0) and farpoint-host
running with --hotplug-session:
    sudo python3 identity_session.py EDID_FILE [HOST]

Acts as a client with one monitor (the given EDID, 2560x1440@59.951 like Farstation's panels):
HELLO / MONITOR / READY, then checks that the host offered a 2560x1440 stream and that the
farpoint output now carries the monitor's identity and mode. Ends the session and checks that
the output is disconnected and back to the farpoint identity.
"""
import glob
import socket
import struct
import sys
import time

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from identity_test import check, connector_dir, dtd, failures, settle, text_desc  # noqa: E402

MODELINE = "241500,2560,2608,2640,2720,1440,1443,1448,1481,9"


def main():
    edid = open(sys.argv[1], "rb").read()[:128]
    host = sys.argv[2] if len(sys.argv) > 2 else "127.0.0.1"
    serial = struct.unpack_from("<I", edid, 12)[0]
    s = socket.create_connection((host, 47100), timeout=10)
    f = s.makefile("rw", newline="\n")
    f.write("HELLO version=1 udp_port=47999 udp_addr=127.0.0.1 client=identity-test\n")
    f.write(f"MONITOR index=0 id={serial:08x} model=test conn=DP-1 w=2560 h=1440 mhz=59951 "
            f"modeline={MODELINE} edid={edid.hex()}\n")
    f.write("READY\n")
    f.flush()
    streams = []
    while True:
        line = f.readline().strip()
        if not line or line == "GO" or line.startswith("BYE"):
            break
        if line.startswith("STREAM"):
            streams.append(dict(kv.split("=", 1) for kv in line.split()[1:]))
    check(len(streams) == 1 and streams[0].get("w") == "2560" and streams[0].get("h") == "1440",
          f"host offered a 2560x1440 stream: {streams}")
    settle()
    c = connector_dir(serial)
    check(c is not None, f"farpoint output has the monitor's serial {serial:08x}: {c}")
    if c:
        e = open(c + "/edid", "rb").read()
        check(open(c + "/status").read().strip() == "connected", "output connected for the session")
        check(e[8:18] == edid[8:18] and text_desc(e, 0xFC) == text_desc(edid, 0xFC),
              f"identity {text_desc(e, 0xFC)!r} {text_desc(e, 0xFF)!r}")
        check(dtd(e)[1:] == (2560, 1440), f"preferred mode {dtd(e)}")
    f.close()   # the makefile wrapper keeps the socket open otherwise
    s.close()
    time.sleep(1.5)
    settle()
    check(connector_dir(serial) is None, "after the session: client identity gone")
    card = c.rsplit("/", 1)[1].split("-", 1)[0] if c else "none"    # e.g. card1
    statuses = {p.split("/")[-2]: open(p).read().strip() for p in glob.glob(f"/sys/class/drm/{card}-*/status")}
    check(bool(statuses) and all(v == "disconnected" for v in statuses.values()),
          f"farpoint outputs disconnected: {statuses}")
    print("PASS" if not failures else f"FAIL ({len(failures)})")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
