#!/usr/bin/env python3
"""Input-to-photon latency from high-speed-camera frame annotations.

Film the mouse (or space bar) and the scene's bottom-left flash patch in one
shot. For each press, note two video frame numbers: the frame where the button
reaches the bottom of its travel, and the first frame where the patch is
visibly lit. Record them in a CSV:

    condition,trial,camera_fps,press_frame,photon_frame
    direct,1,240,1012,1018
    stream-2,1,240,2210,2223

    python3 bench/camera_latency.py latency.csv [--refresh 120]

Reports median/p95 per condition and, for every non-"direct" condition, the
added delay versus "direct" alongside the handoff target (p95 added delay
within two refresh intervals of the primary monitor).
"""

from __future__ import annotations

import argparse
import csv
import json
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from analyze_frames import pct  # noqa: E402


def summarize(rows: list[dict], refresh_hz: float | None) -> dict:
    by: dict[str, list[float]] = {}
    for r in rows:
        if not str(r.get("press_frame", "")).strip():
            continue  # no reliable press for this trial (e.g. no isolated click)
        ms = (float(r["photon_frame"]) - float(r["press_frame"])) * 1000.0 / float(r["camera_fps"])
        by.setdefault(r["condition"], []).append(ms)
    out: dict = {"conditions": {}}
    for cond, vals in by.items():
        out["conditions"][cond] = {
            "trials": len(vals), "median_ms": round(pct(vals, 50), 2), "p95_ms": round(pct(vals, 95), 2),
            "min_ms": round(min(vals), 2), "max_ms": round(max(vals), 2),
            "resolution_ms": round(1000.0 / float(next(r["camera_fps"] for r in rows if r["condition"] == cond)), 2),
        }
    base = out["conditions"].get("direct")
    if base:
        target = 2 * 1000.0 / refresh_hz if refresh_hz else None
        for cond, s in out["conditions"].items():
            if cond == "direct":
                continue
            s["added_median_ms"] = round(s["median_ms"] - base["median_ms"], 2)
            s["added_p95_ms"] = round(s["p95_ms"] - base["p95_ms"], 2)
            if target:
                s["target_added_p95_ms"] = round(target, 2)
                s["meets_target"] = s["added_p95_ms"] <= target
    return out


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("csv", type=Path)
    ap.add_argument("--refresh", type=float, help="primary monitor refresh (Hz) for the target")
    a = ap.parse_args(argv)
    with a.csv.open(newline="") as f:
        rows = list(csv.DictReader(f))
    print(json.dumps(summarize(rows, a.refresh), indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
