#!/usr/bin/env python3
"""Run matched direct-attached scene baselines (Farpoint M0).

One fullscreen farpoint-scene instance per selected display runs concurrently;
each condition (GPU load level) is repeated ``--runs`` times. Every run's raw
CSV is kept (published, per the handoff) with identifying strings redacted,
alongside per-run metrics, an across-run aggregate and an inventory snapshot.

    make -C bench/scene
    python3 bench/baseline.py run --displays 0 1 --runs 3 --duration 60 --load 0 --load 400

The same command, pointed at the remote displays, provides the matched
streamed comparison once Farpoint streams (M2+); ``--condition`` labels it.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import analyze_frames  # noqa: E402
import inventory  # noqa: E402

SCENE = ROOT / "build/bench/farpoint-scene"


def redact_csv(path: Path) -> dict:
    """Replace the SDL display name (contains the panel serial) with a digest."""
    lines = path.read_text().splitlines(keepends=True)
    meta = json.loads(lines[0][2:])
    name = meta.get("display_name") or ""
    parts = name.rsplit(" ", 1)
    if len(parts) == 2 and re.fullmatch(r"[A-Z0-9]{5,}", parts[1]):
        meta["display_name"] = f"{parts[0]} #{inventory.digest(parts[1])}"
    lines[0] = "# " + json.dumps(meta, separators=(",", ":")) + "\n"
    path.write_text("".join(lines))
    return meta


def connector_by_serial(inv: dict) -> dict[str, str]:
    """Map EDID serial-string digest -> DRM connector, to label scene displays."""
    out = {}
    for c in inv.get("connectors", []):
        e = c.get("edid") or {}
        if e.get("serial_string_digest"):
            out[e["serial_string_digest"]] = c["connector"]
    return out


def run_once(displays: list[int], duration: float, load: int, vsync: int, speed: int,
             outdir: Path, tag: str, connectors: dict[str, str] | None = None) -> list[dict]:
    procs = []
    for d in displays:
        csv = outdir / f"{tag}-d{d}.csv"
        cmd = [str(SCENE), "--display", str(d), "--duration", str(duration), "--load", str(load),
               "--vsync", str(vsync), "--speed", str(speed), "--label", f"{tag}-d{d}", "--out", str(csv)]
        procs.append((d, csv, subprocess.Popen(cmd)))
    results = []
    for d, csv, p in procs:
        rc = p.wait(timeout=duration + 60)
        if rc != 0 or not csv.exists():
            results.append({"display_index": d, "error": f"scene exited {rc}"})
            continue
        meta = redact_csv(csv)
        _, inputs, rows = analyze_frames.load(csv)
        serial = meta["display_name"].rpartition("#")[2]
        results.append({"display_index": d, "connector": (connectors or {}).get(serial),
                        "csv": csv.name, "display": meta["display_name"],
                        "mode": meta["display_mode"], "drawable": meta["drawable"],
                        "fullscreen": meta["fullscreen"], "vsync_actual": meta["vsync_actual"],
                        "video_driver": meta["video_driver"], "gl_renderer": meta["gl_renderer"],
                        **analyze_frames.analyze(meta, inputs, rows)})
    return results


def aggregate(runs: list[dict]) -> dict:
    """Median across runs of the headline metrics, per (load, display)."""
    groups: dict[tuple, list[dict]] = {}
    for run in runs:
        for res in run["displays"]:
            if "error" not in res:
                groups.setdefault((run["load"], res["display_index"]), []).append(res)
    out = []
    for (load, disp), rs in sorted(groups.items()):
        def med(get):
            vals = [v for v in (get(x) for x in rs) if v is not None]
            return round(statistics.median(vals), 4) if vals else None
        out.append({
            "load": load, "display_index": disp, "connector": rs[0].get("connector"),
            "display": rs[0]["display"], "runs": len(rs),
            "mode": rs[0]["mode"],
            "mean_fps": med(lambda x: x["mean_fps"]),
            "interval_median_ms": med(lambda x: x["interval_ms"]["median"]),
            "interval_p95_ms": med(lambda x: x["interval_ms"]["p95"]),
            "interval_p99_ms": med(lambda x: x["interval_ms"]["p99"]),
            "low_1pct_fps": med(lambda x: x["low_1pct_fps"]),
            "gpu_median_ms": med(lambda x: x["gpu_ms"]["median"]),
            "gpu_p95_ms": med(lambda x: x["gpu_ms"]["p95"]),
            "missed_refreshes_per_run": [x.get("estimated_missed_refreshes") for x in rs],
        })
    return {"by_load_and_display": out}


def _kscreen_json() -> dict:
    r = subprocess.run(["kscreen-doctor", "-j"], capture_output=True, text=True, timeout=10, check=True)
    return json.loads(r.stdout)


def parse_mode_spec(spec: str) -> tuple[str, int, int, float]:
    m = re.fullmatch(r"([\w-]+)=(\d+)x(\d+)@([\d.]+)", spec)
    if not m:
        raise ValueError(f"bad --set-mode {spec!r}; expected CONNECTOR=WxH@HZ")
    return m.group(1), int(m.group(2)), int(m.group(3)), float(m.group(4))


def resolve_modes(specs: list[str], screen: dict) -> list[str]:
    """Turn CONNECTOR=WxH@HZ specs into kscreen-doctor mode-id arguments."""
    args = []
    for spec in specs:
        name, w, h, hz = parse_mode_spec(spec)
        out = next((o for o in screen["outputs"] if o["name"] == name), None)
        if out is None:
            raise ValueError(f"no output {name}")
        cands = [m for m in out["modes"] if m["size"] == {"width": w, "height": h}]
        if not cands:
            raise ValueError(f"{name} has no {w}x{h} mode")
        best = min(cands, key=lambda m: abs(m["refreshRate"] - hz))
        if abs(best["refreshRate"] - hz) > 1.0:
            raise ValueError(f"{name} has no {w}x{h} mode near {hz} Hz")
        args.append(f"output.{name}.mode.{best['id']}")
    return args


def current_mode_args(screen: dict, names: list[str]) -> list[str]:
    return [f"output.{o['name']}.mode.{o['currentModeId']}"
            for o in screen["outputs"] if o["name"] in names and o.get("currentModeId")]


def apply_kscreen(args: list[str]) -> None:
    subprocess.run(["kscreen-doctor", *args], check=True, capture_output=True, timeout=20)
    time.sleep(3)  # let the compositor and monitors settle after the modeset


def cmd_run(a) -> int:
    restore: list[str] = []
    if a.set_mode:
        screen = _kscreen_json()
        names = [parse_mode_spec(x)[0] for x in a.set_mode]
        target = resolve_modes(a.set_mode, screen)
        restore = current_mode_args(screen, names)
        print(f"setting modes {a.set_mode} (will restore afterwards)", flush=True)
        apply_kscreen(target)
    try:
        return _run(a)
    finally:
        if restore:
            print("restoring original display modes", flush=True)
            apply_kscreen(restore)


def _run(a) -> int:
    if not SCENE.exists():
        print(f"{SCENE} missing; build it with: make -C bench/scene", file=sys.stderr)
        return 2
    stamp = dt.datetime.now(dt.timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    outdir = Path(a.out) if a.out else ROOT / "bench/results" / f"{stamp}-{a.condition}"
    outdir.mkdir(parents=True, exist_ok=False)
    inv = inventory.collect(a.role)
    (outdir / "inventory.json").write_text(json.dumps(inv, indent=2) + "\n")

    plan = [(load, i) for load in a.load for i in range(1, a.runs + 1)]
    print(f"{len(plan)} runs x {a.duration:.0f}s on displays {a.displays} -> {outdir}", flush=True)
    if a.countdown:
        print(f"Starting in {a.countdown}s; keep hands off the mouse and keyboard.", flush=True)
        time.sleep(a.countdown)
    runs = []
    for load, i in plan:
        tag = f"load{load}-run{i}"
        print(f"  {tag} ...", flush=True)
        res = run_once(a.displays, a.duration, load, a.vsync, a.speed, outdir, tag,
                       connector_by_serial(inv))
        runs.append({"load": load, "run": i, "displays": res})
        for x in res:
            print("    d{display_index} ({conn}): {msg}".format(
                display_index=x["display_index"], conn=x.get("connector") or "?",
                msg=x.get("error") or f"{x['mean_fps']} fps, p95 {x['interval_ms']['p95']} ms, "
                                     f"1% low {x['low_1pct_fps']}, gpu {x['gpu_ms']['median']} ms, "
                                     f"missed {x.get('estimated_missed_refreshes')}"), flush=True)
        time.sleep(a.gap)
    results = {
        "schema": "farpoint.bench.baseline/1",
        "condition": a.condition,
        "started_utc": stamp,
        "parameters": {"displays": a.displays, "runs": a.runs, "duration_s": a.duration,
                       "loads": a.load, "vsync": a.vsync, "speed_px_per_frame": a.speed,
                       "set_mode": a.set_mode},
        "runs": runs,
        "aggregate": aggregate(runs),
    }
    (outdir / "results.json").write_text(json.dumps(results, indent=2) + "\n")
    print(json.dumps(results["aggregate"], indent=2))
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run", help="run the scene baseline")
    r.add_argument("--displays", type=int, nargs="+", default=[0])
    r.add_argument("--runs", type=int, default=3)
    r.add_argument("--duration", type=float, default=60.0)
    r.add_argument("--load", type=int, action="append", help="GPU load level; repeatable (default 0)")
    r.add_argument("--vsync", type=int, default=1)
    r.add_argument("--speed", type=int, default=8)
    r.add_argument("--condition", default="direct", help="label, e.g. direct, stream-1, stream-2")
    r.add_argument("--role", default="dev")
    r.add_argument("--countdown", type=int, default=5)
    r.add_argument("--gap", type=float, default=3.0, help="seconds between runs")
    r.add_argument("--out", help="output directory (default bench/results/<utc>-<condition>)")
    r.add_argument("--set-mode", action="append", metavar="CONNECTOR=WxH@HZ",
                   help="KDE only: set this mode for the run, restore afterwards; repeatable")
    a = ap.parse_args(argv)
    a.load = a.load or [0]
    return cmd_run(a)


if __name__ == "__main__":
    raise SystemExit(main())
