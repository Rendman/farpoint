#!/usr/bin/env python3
"""Join an M1 compositor run: client log (farpoint-wlclient) + driver-side frame log.

    analyze_session.py RUN_DIR [--json]

RUN_DIR holds wl.jsonl (client) and frames.log (farpoint-capture --frame-log).
Both carry CLOCK_MONOTONIC times, so moves can be timed from the client's
request to the first app frame the driver publishes on the new output.

Reports, per output: app frames decoded; non-app frames (no counter pattern:
the desktop before/after the app or during a move; an all-black desktop counts
as blank); torn suspects (an undecodable frame between two app frames on the
same output, i.e. the pattern was damaged mid-run); and frames whose encoded
output does not match the connector they arrived on (wrong output). Across
outputs: the app's counter continuity (missing and repeated counters),
per-move latency, and pacing at the driver (kernel commit timestamps).

--timing-only skips everything that depends on pixels: for import-mode runs in
the guest, where virgl buffer contents live on the host GPU and the guest reads
stale or black pages.
"""
import argparse
import json
import sys
from pathlib import Path


def pct(v, p):
    if not v:
        return None
    v = sorted(v)
    return v[min(len(v) - 1, int(p * (len(v) - 1) + 0.5))]


def load(run: Path, frames_name: str = "frames.log"):
    client = [json.loads(line) for line in (run / "wl.jsonl").read_text().splitlines() if line.startswith("{")]
    frames = []
    for line in (run / frames_name).read_text().splitlines():
        parts = line.split()
        if len(parts) != 5:  # last line of a consumer killed mid-write
            continue
        o, seq, counter, ident, ts = parts
        frames.append({"output": int(o), "seq": int(seq), "counter": int(counter), "id": int(ident), "ts": int(ts)})
    return client, frames


def analyze(client, frames, timing_only=False):
    events = [e for e in client if "event" in e]
    summary = next((e for e in client if e.get("kind") == "summary"), {})
    gl = next((e for e in events if e["event"] == "gl"), {})
    start = next((e for e in events if e["event"] == "start"), None)
    moves = [e for e in events if e["event"] == "move"]
    outputs = sorted({f["output"] for f in frames})

    per_out = {}
    for o in outputs:
        fs = [f for f in frames if f["output"] == o]
        app = [f for f in fs if f["counter"] >= 0 and f["id"] == o] if not timing_only else []
        torn = sum(1 for a, b, c in zip(fs, fs[1:], fs[2:])
                   if b["counter"] == -1 and a["counter"] >= 0 and c["counter"] >= 0 and a["id"] == c["id"] == o
                   and 0 < c["counter"] - a["counter"] <= 3)  # inside a running stream
        iv = [(b["ts"] - a["ts"]) / 1e6 for a, b in zip(app, app[1:]) if b["counter"] == a["counter"] + 1]
        # All frames, whatever their pixels (import mode can't read them back): intervals
        # between consecutive commits, splitting runs at idle gaps (> 100 ms, output not repainted).
        all_iv = [(b["ts"] - a["ts"]) / 1e6 for a, b in zip(fs, fs[1:])]
        busy = [v for v in all_iv if v <= 100]
        per_out[o] = {
            "frames": len(fs),
            "torn_suspects": None if timing_only else torn,
            "app_frames": len(app),
            "blank": sum(f["counter"] == -2 for f in fs),
            "undecodable": sum(f["counter"] == -1 for f in fs),
            "wrong_output": sum(f["counter"] >= 0 and f["id"] != o for f in fs),
            "app_interval_ms": {"p50": pct(iv, 0.5), "p99": pct(iv, 0.99), "max": max(iv) if iv else None},
            "frame_interval_ms": {"p50": pct(busy, 0.5), "p99": pct(busy, 0.99), "max": max(busy) if busy else None,
                                  "idle_gaps": len(all_iv) - len(busy)},
        }

    counters = [] if timing_only else [f["counter"] for f in frames if f["counter"] >= 0 and f["id"] == f["output"]]
    seen = set(counters)
    lo, hi = (min(seen), max(seen)) if seen else (0, -1)
    missing = [c for c in range(lo, hi + 1) if c not in seen]
    repeated = len(counters) - len(seen)

    move_results = []
    for m in moves if not timing_only else []:
        to = m["farpoint_index"]
        first_new = next((f for f in frames if f["output"] == to and f["id"] == to and f["counter"] >= m["frame"]
                          and f["ts"] >= m["mono_ns"]), None)
        move_results.append({
            "t": m["t"], "to_output": to, "request_frame": m["frame"],
            "first_frame_on_new_output": first_new["counter"] if first_new else None,
            "latency_ms": round((first_new["ts"] - m["mono_ns"]) / 1e6, 2) if first_new else None,
        })

    return {
        "timing_only": timing_only,
        "renderer": gl.get("renderer"),
        "client": {"frames": summary.get("frames"), "discarded": summary.get("discarded"),
                   "presented": {k: v["presented"] for k, v in summary.get("outputs", {}).items()},
                   "zero_copy": sum(v["zero_copy"] for v in summary.get("outputs", {}).values()),
                   "interval_ms": {k: v["interval_ms"] for k, v in summary.get("outputs", {}).items()}},
        "start_output": start["farpoint_index"] if start else None,
        "outputs": per_out,
        "counter": {"first": lo, "last": hi, "unique": len(seen), "missing": len(missing),
                    "missing_list": missing[:20], "repeated": repeated},
        "moves": move_results,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("run", type=Path)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--frames", default="frames.log", help="frame log name inside RUN_DIR")
    ap.add_argument("--timing-only", action="store_true", help="ignore pixels (import mode in the guest)")
    a = ap.parse_args(argv)
    r = analyze(*load(a.run, a.frames), timing_only=a.timing_only)
    if a.json:
        print(json.dumps(r, indent=2))
        return 0
    print(f"renderer: {r['renderer']}")
    print(f"client: {r['client']['frames']} frames, discarded {r['client']['discarded']}, "
          f"zero-copy {r['client']['zero_copy']}")
    for o, s in r["outputs"].items():
        iv, fv = s["app_interval_ms"], s["frame_interval_ms"]
        r2 = lambda x: None if x is None else round(x, 2)
        timing = (f"frame interval p50/p99/max {r2(fv['p50'])}/{r2(fv['p99'])}/{r2(fv['max'])} ms, "
                  f"idle gaps {fv['idle_gaps']}")
        if r["timing_only"]:
            print(f"output {o}: {s['frames']} frames; {timing}")
            continue
        print(f"output {o}: {s['frames']} frames, app {s['app_frames']}, non-app {s['blank'] + s['undecodable']}, "
              f"torn suspects {s['torn_suspects']}, wrong-output {s['wrong_output']}; "
              f"app interval p50/p99/max {r2(iv['p50'])}/{r2(iv['p99'])}/{r2(iv['max'])} ms; {timing}")
    if r["timing_only"]:
        return 0
    c = r["counter"]
    print(f"app counter {c['first']}..{c['last']}: {c['unique']} unique, {c['missing']} missing "
          f"{c['missing_list']}, {c['repeated']} repeated")
    for m in r["moves"]:
        print(f"move at {m['t']:.2f} s to output {m['to_output']}: first app frame there {m['first_frame_on_new_output']}"
              f" (requested at {m['request_frame']}), {m['latency_ms']} ms")
    return 0


if __name__ == "__main__":
    sys.exit(main())
