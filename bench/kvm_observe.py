#!/usr/bin/env python3
"""Observe what a KVM switch does to this machine's displays and USB input (M0).

Run it, then flip the KVM away and back several times. It polls sysfs (no
root needed) and records, with monotonic timestamps:

* DRM connector status changes (connected/disconnected), per connector;
* whether the EDID read after each reconnect matches the one before it;
* whether the kernel's advertised mode list changed;
* HID/hub USB devices appearing or disappearing (keyboard/mouse detach);
* the desktop's active layout (kscreen-doctor or xrandr) once the connector
  state has been stable for ``--settle`` seconds after a change.

Events go to a JSONL file; a summary JSON is written when the run ends
(``--duration`` elapses, or Ctrl-C / SIGTERM). Nothing is modified.

    python3 bench/kvm_observe.py --duration 300 --out bench/results/kvm-dev
"""

from __future__ import annotations

import argparse
import json
import signal
import statistics
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import inventory  # noqa: E402

SYS = Path("/sys")


def connector_state() -> dict[str, dict]:
    out = {}
    for c in sorted((SYS / "class/drm").glob("card[0-9]*-*")):
        status = inventory.read(c / "status")
        if status is None or "Writeback" in c.name:
            continue
        raw = inventory.read(c / "edid", binary=True) or b""
        out[c.name] = {
            "status": status,
            "edid": inventory.digest(raw, 16) if raw else None,
            "modes": " ".join(dict.fromkeys((inventory.read(c / "modes") or "").split())),
        }
    return out


def usb_state() -> dict[str, str]:
    devs = inventory.section_usb()["hid_and_hubs"]
    return {d["port_path"]: f"{d['vid_pid']} {d['product'] or ''}".strip() for d in devs}


def layout_state():
    # An empty output list (all monitors switched away) is a real observation,
    # not an unknown, so query the tools directly rather than via the fallback.
    got = inventory._kscreen() or inventory._xrandr()
    if got is None:
        return inventory.section_active_layout()
    return {"source": got["source"], "outputs": [
        {k: o.get(k) for k in ("connector", "enabled", "width", "height", "refresh_hz", "position",
                               "scale", "rotation", "primary")}
        for o in got["outputs"]]}


class Observer:
    def __init__(self, out: Path, interval: float, settle: float, usb_group: float):
        self.out = out
        self.interval = interval
        self.settle = settle
        self.usb_group = usb_group
        self.t0 = time.monotonic()
        self.events: list[dict] = []
        out.mkdir(parents=True, exist_ok=True)
        self.log = (out / "events.jsonl").open("w")

    def t(self) -> float:
        return round(time.monotonic() - self.t0, 4)

    def emit(self, kind: str, **fields):
        ev = {"t": self.t(), "unix": round(time.time(), 4), "event": kind, **fields}
        self.events.append(ev)
        self.log.write(json.dumps(ev) + "\n")
        self.log.flush()
        print(json.dumps(ev), flush=True)

    def run(self, duration: float | None) -> dict:
        stop = {"flag": False}

        def _stop(*_):
            stop["flag"] = True
        signal.signal(signal.SIGINT, _stop)
        signal.signal(signal.SIGTERM, _stop)

        conns, usb = connector_state(), usb_state()
        last_edid = {k: v["edid"] for k, v in conns.items() if v["edid"]}
        last_modes = {k: v["modes"] for k, v in conns.items() if v["modes"]}
        initial_layout = layout_state()
        self.emit("start", connectors=conns, usb=usb, layout=initial_layout)
        pending_layout_since: float | None = None
        # Connectors that reconnected but whose EDID/modes are not populated yet.
        pending_identity: dict[str, dict] = {}

        while not stop["flag"] and (duration is None or self.t() < duration):
            time.sleep(self.interval)
            now_c, now_u = connector_state(), usb_state()
            changed = False
            for name in sorted(set(conns) | set(now_c)):
                a, b = conns.get(name), now_c.get(name)
                if a is None or b is None:
                    self.emit("connector_node", connector=name, present=b is not None)
                    changed = True
                    continue
                if a["status"] != b["status"]:
                    changed = True
                    self.emit("connector_status", connector=name, **{"from": a["status"]}, to=b["status"])
                    if b["status"] == "connected":
                        pending_identity[name] = {"edid": last_edid.get(name),
                                                  "modes": last_modes.get(name), "since": self.t()}
                    else:
                        pending_identity.pop(name, None)
                elif a["edid"] != b["edid"] or a["modes"] != b["modes"]:
                    changed = True
                    self.emit("connector_detail", connector=name,
                              edid_from=a["edid"], edid_to=b["edid"],
                              modes_changed=a["modes"] != b["modes"])
                pend = pending_identity.get(name)
                if pend and b["status"] == "connected" and b["edid"] and b["modes"]:
                    del pending_identity[name]
                    first = pend["edid"] is None
                    self.emit("connector_identity", connector=name, first_sighting=first,
                              edid=b["edid"],
                              edid_retained=None if first else b["edid"] == pend["edid"],
                              modes_retained=None if pend["modes"] is None else b["modes"] == pend["modes"],
                              populated_after_s=round(self.t() - pend["since"], 4))
                if b["edid"]:
                    last_edid[name] = b["edid"]
                if b["modes"]:
                    last_modes[name] = b["modes"]
            for port in sorted(set(usb) - set(now_u)):
                self.emit("usb_remove", port=port, device=usb[port])
            for port in sorted(set(now_u) - set(usb)):
                self.emit("usb_add", port=port, device=now_u[port])
            conns, usb = now_c, now_u
            if changed:
                pending_layout_since = time.monotonic()
            elif pending_layout_since and time.monotonic() - pending_layout_since >= self.settle:
                pending_layout_since = None
                self.emit("layout", layout=layout_state())

        final_layout = layout_state()
        self.emit("stop", connectors=conns, usb=usb, layout=final_layout)
        self.log.close()
        summary = summarize(self.events, self.usb_group)
        (self.out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
        return summary


def _median(vals: list[float]) -> float | None:
    vals = sorted(v for v in vals if v is not None)
    return round(statistics.median(vals), 3) if vals else None


def summarize(events: list[dict], usb_group: float = 1.0, arrival_window: float = 12.0) -> dict:
    """Reduce an event list to per-connector, arrival-timing and USB statistics."""
    start = next(e for e in events if e["event"] == "start")
    stop = next((e for e in reversed(events) if e["event"] == "stop"), events[-1])
    per: dict[str, dict] = {}
    down_at: dict[str, float] = {}
    status = {k: v["status"] for k, v in start["connectors"].items()}
    arrivals: list[dict] = []
    departures: list[dict] = []

    for i, e in enumerate(events):
        if e["event"] == "connector_identity":
            s = per.setdefault(e["connector"], _new_conn())
            if e["first_sighting"]:
                s["first_sightings"] += 1
            s["edid_retained"].append(e["edid_retained"])
            s["modes_retained"].append(e["modes_retained"])
            s["identity_populated_after_s"].append(e["populated_after_s"])
            continue
        if e["event"] != "connector_status":
            continue
        to = e["to"]
        was_any = any(v == "connected" for v in status.values())
        was_all = [k for k, v in status.items() if v == "connected"]
        status[e["connector"]] = to
        s = per.setdefault(e["connector"], _new_conn())
        if to == "disconnected":
            s["disconnects"] += 1
            down_at[e["connector"]] = e["t"]
            if len(was_all) > 1 and sum(v == "connected" for v in status.values()) == len(was_all) - 1:
                near = [x["t"] for x in events if x["event"] == "usb_remove" and abs(x["t"] - e["t"]) < 3]
                departures.append({"t": e["t"], "usb_removed_after_s": round(min(near) - e["t"], 3) if near else None})
        elif to == "connected":
            s["reconnects"] += 1
            if e["connector"] in down_at:
                s["disconnected_s"].append(round(e["t"] - down_at.pop(e["connector"]), 3))
            if "edid_retained" in e:  # events from the first observer version
                if s["reconnects"] == 1 and not start["connectors"].get(e["connector"], {}).get("edid"):
                    s["first_sightings"] += 1  # nothing to compare with yet
                    s["edid_retained"].append(None)
                    s["modes_retained"].append(None)
                else:
                    s["edid_retained"].append(e["edid_retained"])
                    s["modes_retained"].append(e["modes_retained"])
            if not was_any:  # first display back: one KVM arrival
                t0 = e["t"]
                win = []
                for x in events[i:]:  # until the window closes or the KVM leaves again
                    if x["t"] - t0 > arrival_window or (
                            x["event"] == "connector_status" and x["to"] == "disconnected"):
                        break
                    win.append(x)
                others = [x["t"] - t0 for x in win[1:] if x["event"] == "connector_status" and x["to"] == "connected"]
                devices: dict[str, float] = {}
                for x in win:
                    if x["event"] == "usb_add" and "Hub" not in x["device"]:
                        devices.setdefault(x["device"], round(x["t"] - t0, 3))
                arrivals.append({"t": t0, "other_displays_after_s": [round(v, 3) for v in others],
                                 "devices_after_s": devices})
    for s in per.values():
        known_e = [x for x in s["edid_retained"] if x is not None]
        known_m = [x for x in s["modes_retained"] if x is not None]
        s["all_edids_retained"] = all(known_e) if known_e else None
        s["all_modes_retained"] = all(known_m) if known_m else None

    # Group USB removals/additions that occur close together into episodes.
    episodes: list[dict] = []
    for e in (e for e in events if e["event"] in ("usb_remove", "usb_add")):
        if episodes and e["t"] - episodes[-1]["last"] <= usb_group:
            ep = episodes[-1]
        else:
            ep = {"first": e["t"], "last": e["t"], "removed": [], "added": []}
            episodes.append(ep)
        ep["last"] = e["t"]
        ep["removed" if e["event"] == "usb_remove" else "added"].append(e["device"])
    layouts = [e["layout"] for e in events if e["event"] in ("start", "layout", "stop")]
    distinct = []
    for lay in layouts:
        if lay not in distinct:
            distinct.append(lay)
    device_names = sorted({d for a in arrivals for d in a["devices_after_s"]})
    return {
        "duration_s": stop["t"],
        "connectors": per,
        "connectors_without_changes": sorted(set(start["connectors"]) - set(per)),
        "arrivals": arrivals,
        "arrival_medians_s": {
            "other_displays": _median([v for a in arrivals for v in a["other_displays_after_s"]]),
            **{d: _median([a["devices_after_s"].get(d) for a in arrivals]) for d in device_names},
        },
        "departures": departures,
        "usb_episodes": [{**ep, "first": round(ep["first"], 3), "last": round(ep["last"], 3)} for ep in episodes],
        "usb_devices_detached_at_least_once": sorted({d for ep in episodes for d in ep["removed"]}),
        "layout_snapshots": len(layouts),
        "distinct_layouts": distinct,
        "final_layout_matches_initial": start["layout"] == stop["layout"],
    }


def _new_conn() -> dict:
    return {"disconnects": 0, "reconnects": 0, "first_sightings": 0, "disconnected_s": [],
            "edid_retained": [], "modes_retained": [], "identity_populated_after_s": []}


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--out", required=True, help="output directory (events.jsonl, summary.json)")
    ap.add_argument("--resummarize", action="store_true",
                    help="recompute summary.json from an existing events.jsonl in --out")
    ap.add_argument("--duration", type=float, help="seconds to observe (default: until Ctrl-C)")
    ap.add_argument("--interval", type=float, default=0.05, help="poll interval, seconds")
    ap.add_argument("--settle", type=float, default=3.0,
                    help="seconds of stable connectors before snapshotting the layout")
    ap.add_argument("--usb-group", type=float, default=1.0,
                    help="USB changes closer than this many seconds form one episode")
    a = ap.parse_args(argv)
    if a.resummarize:
        events = [json.loads(line) for line in (Path(a.out) / "events.jsonl").read_text().splitlines()]
        summary = summarize(events, a.usb_group)
        (Path(a.out) / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
        print(json.dumps({k: summary[k] for k in ("connectors", "arrival_medians_s")}, indent=2))
        return 0
    summary = Observer(Path(a.out), a.interval, a.settle, a.usb_group).run(a.duration)
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
