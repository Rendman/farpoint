#!/usr/bin/env python3
"""Find input-to-photon events in a high-speed phone video of farpoint-scene.

Film the mouse button together with the scene's bottom-left flash patch and the
8-cell refresh clock to its right. Then:

  1. probe   - frame rate/metadata, plus preview.png and activity.png with a
               coordinate grid, for choosing regions of interest (ROIs).
  2. extract - per-frame patch brightness, clock phase and button-area motion;
               detects every patch onset (photon frame), derives the camera's
               true frame rate from the on-screen refresh clock, writes one
               numbered contact sheet per press and a latency CSV. With
               --press-audio, each press is the mouse switch's click in the
               soundtrack (recommended: the finger's motion is rarely visible).
  3. sync    - audio/video offset of the phone from sync taps (a pen tapped
               on the desk in view, before the first click), for
               --av-offset-frames.

    python3 bench/camera_extract.py probe VIDEO --out DIR
    python3 bench/camera_extract.py extract VIDEO --out DIR \\
        --patch X,Y,W,H --clock X,Y,W,H --press X,Y,W,H [--refresh 120]

ROI coordinates are pixels in the decoded frame, which is scaled to --width
(default 960) after applying the video's rotation. Use the same --width for
probe and extract. Needs ffmpeg/ffprobe, numpy and Pillow.
"""

from __future__ import annotations

import argparse
import csv
import json
import subprocess
import sys
from fractions import Fraction
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFont

FONT_PATHS = ["/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
              "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"]


def font(size: int):
    for p in FONT_PATHS:
        if Path(p).exists():
            return ImageFont.truetype(p, size)
    return ImageFont.load_default()


# --------------------------------------------------------------------------- video io

def probe_video(path: Path) -> dict:
    r = subprocess.run(["ffprobe", "-v", "error", "-print_format", "json", "-show_streams",
                        "-show_format", str(path)], capture_output=True, text=True, check=True)
    info = json.loads(r.stdout)
    v = next(s for s in info["streams"] if s["codec_type"] == "video")
    tags = {**info.get("format", {}).get("tags", {}), **v.get("tags", {})}
    # Phones embed GPS coordinates; never carry them into saved results.
    tags = {k: val for k, val in tags.items() if "location" not in k.lower() and "gps" not in k.lower()}
    rotation = 0
    for sd in v.get("side_data_list", []):
        if "rotation" in sd:
            rotation = int(sd["rotation"])
    if "rotate" in tags:
        rotation = int(tags["rotate"])
    w, h = int(v["width"]), int(v["height"])
    if rotation % 180:
        w, h = h, w
    return {
        "width": w, "height": h, "rotation": rotation,
        "codec": v.get("codec_name"),
        "nb_frames": int(v["nb_frames"]) if v.get("nb_frames", "").isdigit() else None,
        "r_frame_rate": float(Fraction(v["r_frame_rate"])) if v.get("r_frame_rate") else None,
        "avg_frame_rate": float(Fraction(v["avg_frame_rate"])) if v.get("avg_frame_rate", "0/0") != "0/0" else None,
        "duration_s": float(v.get("duration") or info["format"].get("duration") or 0),
        "capture_fps_tag": next((float(val) for key, val in tags.items()
                                 if "capture.fps" in key or "capture_fps" in key), None),
        "tags": tags,
    }


def frames(path: Path, width: int, meta: dict):
    """Yield (index, HxWx3 uint8 RGB) for every frame, rotated and scaled."""
    height = round(meta["height"] * width / meta["width"] / 2) * 2
    cmd = ["ffmpeg", "-v", "error", "-i", str(path), "-vf", f"scale={width}:{height}",
           "-fps_mode", "passthrough", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"]
    size = width * height * 3
    i = 0
    with subprocess.Popen(cmd, stdout=subprocess.PIPE) as p:
        try:
            while True:
                buf = p.stdout.read(size)
                if len(buf) < size:
                    break
                yield i, np.frombuffer(buf, np.uint8).reshape(height, width, 3)
                i += 1
        finally:  # the caller may stop early; end ffmpeg quietly
            if p.poll() is None:
                p.kill()
    if i == 0:
        raise SystemExit(f"ffmpeg decoded no frames from {path} (exit {p.returncode})")


def roi(spec: str) -> tuple[int, int, int, int]:
    x, y, w, h = (int(v) for v in spec.split(","))
    return x, y, w, h


def crop(img: np.ndarray, r: tuple[int, int, int, int]) -> np.ndarray:
    x, y, w, h = r
    return img[y:y + h, x:x + w]


def gray(a: np.ndarray) -> np.ndarray:
    return a.astype(np.float32) @ np.array([0.299, 0.587, 0.114], np.float32)


def grid(img: Image.Image, step: int = 50) -> Image.Image:
    img = img.convert("RGB")
    d = ImageDraw.Draw(img)
    f = font(11)
    for x in range(0, img.width, step):
        d.line([(x, 0), (x, img.height)], fill=(0, 255, 255) if x % 100 == 0 else (0, 110, 110))
        if x % 100 == 0:
            d.text((x + 2, 2), str(x), fill=(0, 255, 255), font=f)
    for y in range(0, img.height, step):
        d.line([(0, y), (img.width, y)], fill=(0, 255, 255) if y % 100 == 0 else (0, 110, 110))
        if y % 100 == 0:
            d.text((2, y + 2), str(y), fill=(0, 255, 255), font=f)
    return img


# --------------------------------------------------------------------------- probe

def cmd_probe(a) -> int:
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    meta = probe_video(Path(a.video))
    print(json.dumps({k: v for k, v in meta.items() if k != "tags"}, indent=2))
    n = meta["nb_frames"] or 1
    mid = n // 2
    lo = hi = None
    preview = None
    for i, f in frames(Path(a.video), a.width, meta):
        g = gray(f)
        if i % 3 == 0:  # activity: per-pixel brightness range over the video
            lo = g if lo is None else np.minimum(lo, g)
            hi = g if hi is None else np.maximum(hi, g)
        if i == mid:
            preview = f.copy()
    if preview is None:  # nb_frames unknown or wrong: use the last frame decoded
        preview = f
    grid(Image.fromarray(preview)).save(out / "preview.png")
    act = np.clip((hi - lo), 0, 255).astype(np.uint8)
    grid(Image.fromarray(act)).save(out / "activity.png")
    (out / "probe.json").write_text(json.dumps(meta, indent=2) + "\n")
    print(f"wrote {out/'preview.png'} and {out/'activity.png'} (decoded width {a.width})")
    return 0


# --------------------------------------------------------------------------- extract

def onsets_from(b: np.ndarray, min_dark: int = 5) -> tuple[list[int], dict]:
    """Photon frames: first frame above 25% of the dark->lit contrast."""
    dark, lit = np.percentile(b, 5), np.percentile(b, 95)
    contrast = lit - dark
    if contrast < 30:
        raise SystemExit(f"flash patch contrast too low ({contrast:.0f}); check --patch")
    low_thr = dark + 0.25 * contrast
    on, run = [], 0
    for i in range(1, len(b)):
        if b[i] < low_thr:
            run += 1
            continue
        if b[i - 1] < low_thr and run >= min_dark:
            on.append(i)
        run = 0
    return on, {"dark": round(float(dark), 1), "lit": round(float(lit), 1),
                "threshold": round(float(low_thr), 1)}


def clock_phase(img: np.ndarray, r) -> tuple[int, float]:
    c = crop(img, r).astype(np.float32)
    yellow = (c[..., 0] + c[..., 1]) / 2 - c[..., 2] * 0.5   # lit cells are yellow
    cols = np.array_split(yellow.mean(axis=0), 8)
    means = np.array([x.mean() for x in cols])
    order = np.sort(means)
    return int(means.argmax()), float(order[-1] - order[-2])


def frame_ms_near(phase: list[int], conf: list[float], i: int, refresh_hz: float,
                  span: int = 120) -> float | None:
    """Camera frame duration from clock advances around frame i (unwrapped mod 8)."""
    lo, hi = max(1, i - span), min(len(phase) - 1, i + span)
    good = [k for k in range(lo, hi) if conf[k] > 15 and conf[k - 1] > 15]
    if len(good) < span // 2:
        return None
    adv = sum((phase[k] - phase[k - 1]) % 8 for k in good)
    return (adv * 1000.0 / refresh_hz) / len(good) if adv else None


def audio_envelope(path: Path, bin_s: float = 0.001) -> tuple[np.ndarray, float]:
    """High-passed amplitude envelope of the soundtrack, one value per ``bin_s``."""
    r = subprocess.run(["ffmpeg", "-v", "error", "-i", str(path), "-vn", "-ac", "1", "-ar", "48000",
                        "-f", "f32le", "-"], capture_output=True, check=True)
    a = np.frombuffer(r.stdout, np.float32)
    if not len(a):
        raise SystemExit("video has no audio track; --press-audio needs one")
    d = np.abs(np.diff(a))
    w = int(48000 * bin_s)
    return np.add.reduceat(d, np.arange(0, len(d), w)) / w, bin_s


def transient_onset(env: np.ndarray, bin_s: float, t0: float, t1: float) -> tuple[float, float] | None:
    """Onset time (playback seconds) and peak/median ratio of the strongest transient in [t0, t1)."""
    i0, i1 = max(0, int(t0 / bin_s)), min(len(env), int(t1 / bin_s))
    seg = env[i0:i1]
    if len(seg) < 3:
        return None
    pk = int(seg.argmax())
    base = float(np.median(seg)) or 1e-12
    k = pk
    while k > 0 and seg[k - 1] > base + 0.3 * (seg[pk] - base):  # back to where it starts
        k -= 1
    lead = max(1, int(0.01 / bin_s))
    if k < lead or seg[:lead].max() > base + 0.3 * (seg[pk] - base):
        return None  # sound already under way as the window opens: not an isolated click
    return (i0 + k) * bin_s, float(seg[pk] / base)


def suggest_press(motion: np.ndarray, onset: int, before: int) -> int | None:
    """Frame where the strongest button-area motion burst before the onset ends."""
    lo = max(1, onset - before)
    w = motion[lo:onset]
    if not len(w) or w.max() <= 0:
        return None
    peak = int(w.argmax())
    thr = 0.3 * w.max()
    k = peak
    while k + 1 < len(w) and w[k + 1] > thr:
        k += 1
    return lo + k  # motion[k] is the change into frame k: the frame the press completes


class Tracker:
    """Whole-pixel camera shake estimate by phase correlation against a reference frame.

    The region is the strip of screen just above the flash patch and clock:
    it holds strong static edges (bottom of the bright band, screen border)
    but never flashes. A lit patch inside the region would drown out the
    correlation. Shifts are limited to ``max_shift``, each frame searches
    within ``step`` pixels of the previous one, and a weak match keeps the
    previous estimate.
    """

    def __init__(self, ref: np.ndarray, box: tuple[int, int, int, int],
                 max_shift: int = 60, min_peak: float = 0.05):
        self.box = box
        self.max_shift, self.min_peak = max_shift, min_peak
        h, w = box[3] - box[1], box[2] - box[0]
        self.win = np.outer(np.hanning(h), np.hanning(w)).astype(np.float32)
        self.ref = np.conj(np.fft.rfft2(self._prep(ref)))
        self.last = (0, 0)
        self.started = False
        self.step = 8

    def _prep(self, img: np.ndarray) -> np.ndarray:
        x0, y0, x1, y1 = self.box
        g = gray(img[y0:y1, x0:x1])
        return (g - g.mean()) * self.win

    def _corr(self, img: np.ndarray) -> tuple[int, int, float]:
        f = np.fft.rfft2(self._prep(img))
        cross = f * self.ref
        r = np.fft.irfft2(cross / (np.abs(cross) + 1e-6), s=self.win.shape)
        h, w = r.shape
        # Search near the previous shift only: shake changes little between
        # frames, and a wide search can lock onto the clock's repeating cells.
        cx, cy = self.last if self.started else (0, 0)
        rad = self.step if self.started else self.max_shift
        dys = [d for d in range(cy - rad, cy + rad + 1) if abs(d) <= self.max_shift]
        dxs = [d for d in range(cx - rad, cx + rad + 1) if abs(d) <= self.max_shift]
        sub = r[np.ix_([d % h for d in dys], [d % w for d in dxs])]
        iy, ix = np.unravel_index(int(sub.argmax()), sub.shape)
        return dxs[ix], dys[iy], float(sub.max())

    def shift(self, img: np.ndarray) -> tuple[int, int, float]:
        dx, dy, q = self._corr(img)
        if q < self.min_peak:
            return self.last[0], self.last[1], q
        self.last = (dx, dy)
        self.started = True
        return dx, dy, q


class ClockAnchor:
    """Camera shake from the refresh clock's own position in each frame.

    The 8 clock cells are the only warm-coloured (red well above blue) area
    near the patch: unlit cells are dim olive, lit ones yellow, while the
    patch, screen background, desk and bezel are neutral or blue-ish. Their
    bounding box is found directly in every frame, so handheld tilt, blur and
    exposure changes do not accumulate the way reference matching does.
    """

    def __init__(self, ref: np.ndarray, clock: tuple[int, int, int, int], margin: int = 40,
                 min_warm: int = 8):
        x, y, w, h = clock
        self.win = (max(0, x - margin), max(0, y - margin), x + w + margin, y + h + margin)
        self.min_warm = min_warm
        found = self._locate(ref)
        if found is None:
            raise SystemExit("clock strip not found in the reference frame; check --clock")
        self.ref_pos, self.ref_count = found
        self.last = (0, 0)

    def _locate(self, img: np.ndarray):
        x0, y0, x1, y1 = self.win
        c = img[y0:y1, x0:x1].astype(np.int16)
        mask = (c[..., 0] - c[..., 2]) > self.min_warm
        n = int(mask.sum())
        if n < 50:
            return None
        cols, rows = mask.sum(axis=0), mask.sum(axis=1)
        xs = np.nonzero(cols > 0.3 * cols.max())[0]
        ys = np.nonzero(rows > 0.3 * rows.max())[0]
        return (x0 + int(xs[0]), y0 + int(ys[-1])), n   # (left edge, bottom edge), pixel count

    def shift(self, img: np.ndarray) -> tuple[int, int, float]:
        found = self._locate(img)
        if found is None:
            return self.last[0], self.last[1], 0.0
        (lx, by), n = found
        q = n / self.ref_count
        if not 0.5 <= q <= 2.0:          # blurred, occluded or something warm in view
            return self.last[0], self.last[1], q
        self.last = (lx - self.ref_pos[0], by - self.ref_pos[1])
        return self.last[0], self.last[1], q


def moved(r: tuple[int, int, int, int], dx: int, dy: int, shape) -> tuple[int, int, int, int]:
    x, y, w, h = r
    x = min(max(0, x + dx), shape[1] - w)
    y = min(max(0, y + dy), shape[0] - h)
    return x, y, w, h


def grab(video: Path, width: int, meta: dict, index: int) -> np.ndarray:
    for i, f in frames(video, width, meta):
        if i == index:
            return f.copy()
    raise SystemExit(f"frame {index} not found")


def cmd_extract(a) -> int:
    video, out = Path(a.video), Path(a.out)
    (out / "sheets").mkdir(parents=True, exist_ok=True)
    meta = probe_video(video)
    patch, press = roi(a.patch), roi(a.press)
    clock = roi(a.clock) if a.clock else None

    tracker = None
    anchor = a.anchor or ("clock" if clock else "track")
    if anchor != "none":
        ref_index = a.ref_frame if a.ref_frame is not None else (meta["nb_frames"] or 2) // 2
        ref = grab(video, a.width, meta, ref_index)
    if anchor == "clock":
        if not clock:
            raise SystemExit("--anchor clock needs --clock")
        tracker = ClockAnchor(ref, clock)
        print(f"anchoring to the refresh clock's position (reference frame {ref_index}, "
              f"clock left/bottom {tracker.ref_pos})")
    elif anchor == "track":
        parts = [patch] + ([clock] if clock else [])
        top = min(r[1] for r in parts)
        x0 = min(r[0] for r in parts) - 100
        x1 = max(r[0] + r[2] for r in parts) + 100
        box = (max(0, x0), max(0, top - a.track_height), min(ref.shape[1], x1), max(1, top - 5))
        tracker = Tracker(ref, box)
        print(f"tracking camera shake against frame {ref_index}, region {box}")

    bright, phase, conf, motion, shifts = [], [], [], [], []
    prev = None
    for _, f in frames(video, a.width, meta):
        dx, dy, q = tracker.shift(f) if tracker else (0, 0, 1.0)
        shifts.append((dx, dy, q))
        bright.append(float(gray(crop(f, moved(patch, dx, dy, f.shape))).mean()))
        if clock:
            p, c = clock_phase(f, moved(clock, dx, dy, f.shape))
            phase.append(p)
            conf.append(c)
        g = gray(crop(f, moved(press, dx, dy, f.shape)))
        motion.append(0.0 if prev is None else float(np.abs(g - prev).mean()))
        prev = g
    b, m = np.array(bright), np.array(motion)
    onsets, levels = onsets_from(b)
    sx = [s[0] for s in shifts]
    sy = [s[1] for s in shifts]
    print(f"{len(b)} frames, {len(onsets)} patch onsets, levels {levels}, "
          f"shake dx {min(sx)}..{max(sx)} dy {min(sy)}..{max(sy)}")

    # Slow-motion files stretch time: one stored frame per captured frame, so
    # playback seconds map to frame indices at the stored frame rate.
    stored_fps = meta["nb_frames"] / meta["duration_s"] if meta["nb_frames"] and meta["duration_s"] else None
    env = None
    if a.press_audio:
        if not stored_fps:
            raise SystemExit("cannot map audio to frames: frame count or duration unknown")
        env, bin_s = audio_envelope(video)

    events = []
    for k, on in enumerate(onsets, 1):
        fms = frame_ms_near(phase, conf, on, a.refresh) if clock else None
        fps = (1000.0 / fms) if fms else (a.camera_fps or meta["capture_fps_tag"] or meta["r_frame_rate"])
        events.append({"trial": k, "photon_frame": on,
                       "press_frame_suggested": suggest_press(m, on, a.before),
                       "camera_fps": round(fps, 2) if fps else None,
                       "camera_fps_source": "refresh clock" if fms else "metadata/override",
                       "shake_at_photon": list(shifts[on][:2])})
        if env is not None:
            # The mouse switch clicks as it actuates: take the strongest sound
            # in the `before` frames ahead of the flash as the press.
            got = transient_onset(env, bin_s, (on - a.before) / stored_fps, (on - 1) / stored_fps)
            if got and got[1] >= a.min_snr:
                t, snr = got
                frame = t * stored_fps + a.av_offset_frames + a.av_drift * on
                if frame < on:
                    events[-1].update(press_frame_audio=round(frame, 2), audio_snr=round(snr, 1))
                else:  # the flash cannot precede the press: this sound was something else
                    events[-1].update(audio_rejected="sound after the flash once corrected",
                                      audio_frame=round(frame, 2))

    # Pass 2: contact sheets. Each tile shows the patch+clock and the button
    # side by side (shake-compensated), since they can be far apart in frame.
    want: dict[int, list[int]] = {}
    for ev in events:
        for i in range(max(0, ev["photon_frame"] - a.before), ev["photon_frame"] + 3):
            want.setdefault(i, []).append(ev["trial"])
    top = patch if not clock else (min(patch[0], clock[0]), min(patch[1], clock[1]),
                                   max(patch[0] + patch[2], clock[0] + clock[2]) - min(patch[0], clock[0]),
                                   max(patch[1] + patch[3], clock[1] + clock[3]) - min(patch[1], clock[1]))
    pad = 15
    top = (top[0] - pad, top[1] - pad, top[2] + 2 * pad, top[3] + 2 * pad)
    btn = (press[0] - pad, press[1] - pad, press[2] + 2 * pad, press[3] + 2 * pad)
    th = 110
    tiles: dict[int, list] = {ev["trial"]: [] for ev in events}
    last = max(want, default=-1)
    for i, f in frames(video, a.width, meta):
        if i in want:
            dx, dy, _ = shifts[i]
            parts = []
            for r in (top, btn):
                x, y, w, h = moved(r, dx, dy, f.shape)
                im = Image.fromarray(f[y:y + h, x:x + w])
                parts.append(im.resize((max(1, round(w * th / h)), th)))
            tile = Image.new("RGB", (parts[0].width + parts[1].width + 4, th), (60, 60, 60))
            tile.paste(parts[0], (0, 0))
            tile.paste(parts[1], (parts[0].width + 4, 0))
            for t in want[i]:
                tiles[t].append((i, tile))
        if i >= last:
            break
    f_lbl = font(14)
    for ev in events:
        ts = tiles[ev["trial"]]
        if not ts:
            continue
        tw = ts[0][1].width
        cols = max(1, 1800 // tw)
        rows = (len(ts) + cols - 1) // cols
        sheet = Image.new("RGB", (cols * tw, rows * (th + 18)), (20, 20, 20))
        d = ImageDraw.Draw(sheet)
        for j, (i, img) in enumerate(ts):
            x, y = (j % cols) * tw, (j // cols) * (th + 18)
            sheet.paste(img, (x, y + 18))
            mark = " PHOTON" if i == ev["photon_frame"] else (" press?" if i == ev["press_frame_suggested"] else "")
            colour = (255, 80, 80) if mark == " PHOTON" else ((80, 255, 80) if mark else (220, 220, 220))
            d.text((x + 3, y + 1), f"{i}{mark}", fill=colour, font=f_lbl)
            if mark:
                d.rectangle([x, y + 18, x + tw - 1, y + 18 + th - 1], outline=colour, width=3)
        p = out / "sheets" / f"trial-{ev['trial']:02d}.png"
        sheet.save(p)
        ev["sheet"] = str(p.relative_to(out))

    with (out / "frames.csv").open("w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["frame", "patch_brightness", "clock_phase", "clock_confidence", "press_motion",
                    "shake_dx", "shake_dy", "track_peak"])
        for i in range(len(b)):
            w.writerow([i, round(b[i], 2), phase[i] if clock else "", round(conf[i], 1) if clock else "",
                        round(m[i], 3), shifts[i][0], shifts[i][1], round(shifts[i][2], 3)])
    with (out / "latency.csv").open("w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["condition", "trial", "camera_fps", "press_frame", "photon_frame"])
        for ev in events:
            press = ev.get("press_frame_audio") if env is not None else ev["press_frame_suggested"]
            w.writerow([a.condition, ev["trial"], ev["camera_fps"], "" if press is None else press,
                        ev["photon_frame"]])
    summary = {"video": str(video), "meta": {k: v for k, v in meta.items() if k != "tags"},
               "width": a.width, "rois": {"patch": patch, "clock": clock, "press": press},
               "refresh_hz": a.refresh, "levels": levels,
               "press_source": "audio" if env is not None else "motion suggestion (confirm by eye)",
               "av_sync": {"offset_frames": a.av_offset_frames, "drift_per_frame": a.av_drift,
                           "calibrated": a.av_calibrated} if env is not None else None,
               "events": events}
    (out / "analysis.json").write_text(json.dumps(summary, indent=2) + "\n")
    note = ("press frames from the click sound" + ("" if a.av_calibrated else "; NOT yet corrected for "
            "the phone's audio/video offset (see the sync command)")) if env is not None else \
        f"press frames are suggestions: confirm against {out/'sheets'}"
    print(f"wrote {out/'analysis.json'}, {out/'latency.csv'} ({note}), {out/'frames.csv'}")
    return 0


def cmd_sync(a) -> int:
    """Audio/video offset from sync taps (e.g. a pen tapped on the desk in view).

    Finds isolated sharp sounds before --until-frame, maps each to a frame,
    and writes a contact sheet of --roi around it. Mark the frame in which the
    tap visibly lands in each sheet; the offset is (visible - audio) frames.
    """
    video, out = Path(a.video), Path(a.out)
    (out / "sync").mkdir(parents=True, exist_ok=True)
    meta = probe_video(video)
    stored_fps = meta["nb_frames"] / meta["duration_s"]
    env, bin_s = audio_envelope(video)
    t_end = (a.until_frame or meta["nb_frames"]) / stored_fps
    t_start = (a.from_frame or 0) / stored_fps
    base = float(np.median(env))
    taps, i = [], int(t_start / bin_s)
    while i < min(len(env), int(t_end / bin_s)):
        if env[i] > base * a.min_snr:
            got = transient_onset(env, bin_s, max(0.0, i * bin_s - 0.02), i * bin_s + 0.2)
            if got:
                taps.append({"audio_frame": round(got[0] * stored_fps, 2), "snr": round(got[1], 1)})
            i += int(a.gap_s / bin_s)
        else:
            i += 1
    r = roi(a.roi)
    want = {}
    for n, tp in enumerate(taps, 1):
        tp["tap"] = n
        c = int(round(tp["audio_frame"]))
        for f in range(max(0, c - a.span), c + a.span + 1):
            want.setdefault(f, []).append(n)
    tiles: dict[int, list] = {tp["tap"]: [] for tp in taps}
    last = max(want, default=-1)
    for idx, f in frames(video, a.width, meta):
        if idx in want:
            x, y, w, h = r
            im = Image.fromarray(f[y:y + h, x:x + w]).resize((a.tile, round(h * a.tile / w)))
            for n in want[idx]:
                tiles[n].append((idx, im))
        if idx >= last:
            break
    lbl = font(14)
    for tp in taps:
        ts = tiles[tp["tap"]]
        if not ts:
            continue
        tw, th = ts[0][1].width, ts[0][1].height
        cols = max(1, 1800 // tw)
        sheet = Image.new("RGB", (cols * tw, ((len(ts) + cols - 1) // cols) * (th + 18)), (20, 20, 20))
        d = ImageDraw.Draw(sheet)
        for j, (idx, im) in enumerate(ts):
            x, y = (j % cols) * tw, (j // cols) * (th + 18)
            sheet.paste(im, (x, y + 18))
            hit = idx == int(round(tp["audio_frame"]))
            d.text((x + 3, y + 1), f"{idx}{' audio' if hit else ''}", fill=(80, 255, 80) if hit else (220, 220, 220),
                   font=lbl)
        sheet.save(out / "sync" / f"tap-{tp['tap']:02d}.png")
    (out / "sync.json").write_text(json.dumps({"stored_fps": stored_fps, "taps": taps}, indent=2) + "\n")
    print(json.dumps(taps, indent=2))
    print(f"mark the landing frame in {out/'sync'}/tap-NN.png; offset = landing - audio_frame")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("probe")
    p.add_argument("video")
    p.add_argument("--out", required=True)
    p.add_argument("--width", type=int, default=960)
    e = sub.add_parser("extract")
    e.add_argument("video")
    e.add_argument("--out", required=True)
    e.add_argument("--width", type=int, default=960)
    e.add_argument("--patch", required=True, help="flash patch ROI X,Y,W,H")
    e.add_argument("--press", required=True, help="mouse button/finger ROI X,Y,W,H")
    e.add_argument("--clock", help="refresh clock ROI X,Y,W,H covering all 8 cells")
    e.add_argument("--refresh", type=float, default=120.0, help="display refresh (Hz) for the clock")
    e.add_argument("--camera-fps", type=float, help="fallback if there is no usable clock")
    e.add_argument("--before", type=int, default=31, help="frames before each onset to show")
    e.add_argument("--condition", default="direct")
    e.add_argument("--press-audio", action="store_true",
                   help="take each press from the mouse click in the soundtrack")
    e.add_argument("--min-snr", type=float, default=6.0,
                   help="minimum click peak/median ratio for an audio press")
    e.add_argument("--av-offset-frames", type=float, default=0.0,
                   help="audio-to-video correction added to audio press frames (from sync taps)")
    e.add_argument("--av-drift", type=float, default=0.0,
                   help="additional correction per frame index, for audio/video timebase drift")
    e.add_argument("--av-calibrated", action="store_true",
                   help="record that the offset/drift came from a sync calibration")
    e.add_argument("--anchor", choices=["clock", "track", "none"],
                   help="camera-shake compensation: clock (locate the clock strip each frame; "
                        "default with --clock), track (phase correlation), none")
    e.add_argument("--track-height", type=int, default=140,
                   help="height of the tracking strip above the patch/clock (pixels)")
    e.add_argument("--ref-frame", type=int,
                   help="frame the ROIs were chosen on (default: the probe preview, the middle frame)")
    y = sub.add_parser("sync", help="audio/video offset from sync taps")
    y.add_argument("video")
    y.add_argument("--out", required=True)
    y.add_argument("--width", type=int, default=960)
    y.add_argument("--roi", required=True, help="where the taps land, X,Y,W,H")
    y.add_argument("--from-frame", type=int)
    y.add_argument("--until-frame", type=int, help="only look before this frame (e.g. the first flash)")
    y.add_argument("--min-snr", type=float, default=8.0)
    y.add_argument("--gap-s", type=float, default=1.0, help="minimum playback seconds between taps")
    y.add_argument("--span", type=int, default=10, help="frames either side of each tap to show")
    y.add_argument("--tile", type=int, default=240, help="tile width in the contact sheets")
    a = ap.parse_args(argv)
    return {"probe": cmd_probe, "extract": cmd_extract, "sync": cmd_sync}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
