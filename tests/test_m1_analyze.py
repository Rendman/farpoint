"""Unit tests for tests/m1/analyze_session.py (synthetic runs, no guest needed)."""
import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("analyze_session", Path(__file__).parent / "m1" / "analyze_session.py")
an = importlib.util.module_from_spec(spec)
spec.loader.exec_module(an)

FRAME_NS = 16_666_667


def write_run(d: Path, client: list[dict], frames: list[tuple]):
    (d / "wl.jsonl").write_text("".join(json.dumps(e) + "\n" for e in client))
    (d / "frames.log").write_text("".join(" ".join(str(x) for x in f) + "\n" for f in frames))


class AnalyzeSession(unittest.TestCase):
    def run_case(self, frames, moves=(), timing_only=False, extra_lines=""):
        client = [{"event": "gl", "renderer": "test"}, {"event": "start", "mono_ns": 0, "farpoint_index": 0}]
        client += [{"event": "move", "t": m[0], "mono_ns": m[1], "frame": m[2], "farpoint_index": m[3]} for m in moves]
        client.append({"kind": "summary", "frames": 10, "discarded": 0,
                       "outputs": {"Virtual-2": {"presented": 10, "zero_copy": 0,
                                                 "interval_ms": {"p50": 16.67, "p99": 16.7, "max": 16.8}}}})
        with tempfile.TemporaryDirectory() as t:
            d = Path(t)
            write_run(d, client, frames)
            if extra_lines:
                with (d / "frames.log").open("a") as f:
                    f.write(extra_lines)
            return an.analyze(*an.load(d), timing_only=timing_only)

    def test_move_counter_continuity_and_latency(self):
        # app on output 0 for counters 0-4, then on output 1 from 6 (5 lost in the move)
        frames = [(0, i, i, 0, 1_000 + i * FRAME_NS) for i in range(5)]
        frames += [(1, i, c, 1, 1_000 + c * FRAME_NS) for i, c in enumerate(range(6, 10))]
        r = self.run_case(frames, moves=[(0.08, 1_000 + 5 * FRAME_NS - 10_000_000, 5, 1)])
        self.assertEqual(r["counter"]["missing_list"], [5])
        self.assertEqual(r["counter"]["repeated"], 0)
        self.assertEqual(r["moves"][0]["first_frame_on_new_output"], 6)
        self.assertAlmostEqual(r["moves"][0]["latency_ms"], 10 + FRAME_NS / 1e6, places=1)
        self.assertEqual(r["outputs"][0]["app_frames"], 5)
        self.assertAlmostEqual(r["outputs"][1]["app_interval_ms"]["p50"], FRAME_NS / 1e6, places=3)

    def test_wrong_output_blank_and_torn(self):
        frames = [(0, 0, 0, 0, 0), (0, 1, -1, -1, FRAME_NS), (0, 2, 2, 0, 2 * FRAME_NS),  # torn mid-stream
                  (0, 3, -2, -1, 3 * FRAME_NS),                                         # blank desktop
                  (0, 4, 4, 1, 4 * FRAME_NS)]                                           # encoded for output 1
        r = self.run_case(frames)
        o = r["outputs"][0]
        self.assertEqual((o["torn_suspects"], o["blank"], o["undecodable"], o["wrong_output"]), (1, 1, 1, 1))

    def test_counter_going_backwards_is_not_a_tear(self):
        frames = [(0, 0, 18, 0, 0), (0, 1, -1, -1, FRAME_NS), (0, 2, 11, 0, 2 * FRAME_NS)]
        self.assertEqual(self.run_case(frames)["outputs"][0]["torn_suspects"], 0)

    def test_timing_only_ignores_pixels_and_idle_gaps(self):
        frames = [(0, i, 750, 0, i * FRAME_NS) for i in range(4)] + [(0, 4, 750, 0, 3 * FRAME_NS + 500_000_000)]
        r = self.run_case(frames, moves=[(1.0, 0, 2, 1)], timing_only=True)
        self.assertEqual(r["counter"]["unique"], 0)
        self.assertEqual(r["moves"], [])
        self.assertEqual(r["outputs"][0]["frame_interval_ms"]["idle_gaps"], 1)
        self.assertAlmostEqual(r["outputs"][0]["frame_interval_ms"]["max"], FRAME_NS / 1e6, places=3)

    def test_truncated_last_line_is_skipped(self):
        r = self.run_case([(0, 0, 0, 0, 0), (0, 1, 1, 0, FRAME_NS)], extra_lines="0 2 2")
        self.assertEqual(r["outputs"][0]["frames"], 2)


if __name__ == "__main__":
    unittest.main()
