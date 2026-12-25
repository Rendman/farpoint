#!/usr/bin/env python3
"""Summarize a farpoint-scene CSV log into frame-pacing metrics.

    python3 bench/analyze_frames.py run.csv [--warmup 2] [--refresh 119.998]

Metrics use the interval between successive swap-buffer returns. With vsync
on and the compositor keeping up, that interval tracks the display's refresh;
it is the host-side render cadence, *not* photon timing. Input-to-photon needs
the high-speed-camera procedure in docs/m0-bench.md.
"""

from __future__ import annotations

import argparse
import json
import math
import statistics
import sys
from pathlib import Path


def load(path: Path) -> tuple[dict, list[dict], list[dict]]:
    meta: dict = {}
    inputs: list[dict] = []
    rows: list[dict] = []
    header = None
    for line in path.read_text().splitlines():
        if line.startswith("# {"):
            meta = json.loads(line[2:])
        elif line.startswith("# input"):
            kv = dict(p.split("=") for p in line.split()[2:])
            inputs.append({"t_ns": int(kv["t_ns"]), "pressed": int(kv["pressed"])})
        elif header is None:
            header = line.split(",")
        elif line:
            rows.append(dict(zip(header, map(int, line.split(",")))))
    return meta, inputs, rows


def pct(values: list[float], p: float) -> float | None:
    if not values:
        return None
    s = sorted(values)
    k = (len(s) - 1) * p / 100
    lo, hi = math.floor(k), math.ceil(k)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def low_fps(intervals_ms: list[float], fraction: float) -> float | None:
    """'1% low' FPS: frame rate implied by the slowest `fraction` of frames."""
    if not intervals_ms:
        return None
    n = max(1, int(len(intervals_ms) * fraction))
    worst = sorted(intervals_ms)[-n:]
    return 1000.0 / statistics.fmean(worst)


def r(x: float | None, nd: int = 3):
    return None if x is None else round(x, nd)


def analyze(meta: dict, inputs: list[dict], rows: list[dict], warmup_s: float = 2.0,
            refresh_hz: float | None = None) -> dict:
    refresh = refresh_hz or float((meta.get("display_mode") or {}).get("refresh_hz") or 0) or None
    nominal_ms = 1000.0 / refresh if refresh else None
    steady = [row for row in rows if row["t_ns"] >= warmup_s * 1e9]
    iv = [(b["t_ns"] - a["t_ns"]) / 1e6 for a, b in zip(steady, steady[1:])]
    gpu = [row["gpu_ns"] / 1e6 for row in steady if row["gpu_ns"] >= 0]
    cpu = [row["cpu_ns"] / 1e6 for row in steady]
    span_s = (steady[-1]["t_ns"] - steady[0]["t_ns"]) / 1e9 if len(steady) > 1 else 0.0

    out = {
        "frames_total": len(rows),
        "frames_steady": len(steady),
        "warmup_s": warmup_s,
        "steady_span_s": r(span_s),
        "nominal_refresh_hz": refresh,
        "mean_fps": r((len(steady) - 1) / span_s if span_s else None),
        "interval_ms": {
            "median": r(pct(iv, 50)), "p95": r(pct(iv, 95)), "p99": r(pct(iv, 99)),
            "max": r(max(iv) if iv else None),
            "stdev": r(statistics.pstdev(iv) if len(iv) > 1 else None),
        },
        "low_1pct_fps": r(low_fps(iv, 0.01)),
        "low_0_1pct_fps": r(low_fps(iv, 0.001)),
        "gpu_ms": {"median": r(pct(gpu, 50), 4), "p95": r(pct(gpu, 95), 4), "samples": len(gpu)},
        "cpu_submit_ms": {"median": r(pct(cpu, 50), 4), "p95": r(pct(cpu, 95), 4)},
        "input_transitions": len(inputs),
    }
    if nominal_ms:
        late = [x for x in iv if x > 1.5 * nominal_ms]
        out["late_intervals"] = len(late)
        out["estimated_missed_refreshes"] = sum(max(0, round(x / nominal_ms) - 1) for x in late)
        out["early_intervals"] = sum(1 for x in iv if x < 0.5 * nominal_ms)
        out["interval_p95_vs_nominal"] = r(pct(iv, 95) / nominal_ms if iv else None)
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("csv", nargs="+", type=Path)
    ap.add_argument("--warmup", type=float, default=2.0, help="seconds to discard at start")
    ap.add_argument("--refresh", type=float, help="override nominal refresh rate (Hz)")
    a = ap.parse_args(argv)
    for p in a.csv:
        meta, inputs, rows = load(p)
        res = {"file": str(p), "label": meta.get("label"), "display": meta.get("display_name"),
               **analyze(meta, inputs, rows, a.warmup, a.refresh)}
        json.dump(res, sys.stdout, indent=2)
        sys.stdout.write("\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
