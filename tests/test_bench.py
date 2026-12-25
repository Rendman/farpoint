"""Unit tests for M0 bench tooling (run: python3 -m unittest discover tests)."""

import json
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "bench"))

import analyze_frames  # noqa: E402
import baseline  # noqa: E402
import camera_latency  # noqa: E402
import camera_extract  # noqa: E402
import netbench  # noqa: E402
import inventory  # noqa: E402
import kvm_observe  # noqa: E402


def make_edid(name="AW2725DM", serial=0x12345678, mfg="DEL", product=53663) -> bytes:
    e = bytearray(128)
    e[0:8] = b"\x00\xff\xff\xff\xff\xff\xff\x00"
    v = sum((ord(ch) - 64) << s for ch, s in zip(mfg, (10, 5, 0)))
    e[8:10] = v.to_bytes(2, "big")
    e[10:12] = product.to_bytes(2, "little")
    e[12:16] = serial.to_bytes(4, "little")
    e[16], e[17], e[18], e[19] = 10, 34, 1, 4
    # Detailed timing: 2560x1440, 241.5 MHz, hblank 160, vblank 41 -> 59.951 Hz
    d = bytearray(18)
    d[0:2] = (24150).to_bytes(2, "little")
    d[2], d[3], d[4] = 2560 & 0xFF, 160 & 0xFF, ((2560 >> 8) << 4) | (160 >> 8)
    d[5], d[6], d[7] = 1440 & 0xFF, 41, ((1440 >> 8) << 4) | (41 >> 8)
    e[54:72] = d
    name_desc = bytearray(18)
    name_desc[3] = 0xFC
    name_desc[5:18] = (name.encode() + b"\n").ljust(13, b" ")
    e[72:90] = name_desc
    e[127] = (-sum(e[:127])) % 256
    return bytes(e)


class EdidTests(unittest.TestCase):
    def test_identity_and_timing(self):
        p = inventory.parse_edid(make_edid())
        self.assertTrue(p["valid"])
        self.assertTrue(p["checksum_ok"])
        self.assertEqual(p["manufacturer"], "DEL")
        self.assertEqual(p["product_code"], 53663)
        self.assertEqual(p["name"], "AW2725DM")
        self.assertEqual(p["preferred_timing"]["width"], 2560)
        self.assertEqual(p["preferred_timing"]["height"], 1440)
        self.assertAlmostEqual(p["preferred_timing"]["refresh_hz"], 59.951, places=2)

    def test_identical_models_distinguished_by_serial(self):
        a = inventory.parse_edid(make_edid(serial=1))
        b = inventory.parse_edid(make_edid(serial=2))
        self.assertEqual((a["manufacturer"], a["product_code"]), (b["manufacturer"], b["product_code"]))
        self.assertNotEqual(a["serial_number_digest"], b["serial_number_digest"])
        self.assertNotEqual(a["sha256"], b["sha256"])

    def test_raw_serial_not_present(self):
        p = inventory.parse_edid(make_edid(serial=0x12345678))
        self.assertNotIn(str(0x12345678), json.dumps(p))

    def test_invalid(self):
        self.assertFalse(inventory.parse_edid(b"\x00" * 128)["valid"])
        self.assertFalse(inventory.parse_edid(b"")["valid"])


def rows_from_intervals(intervals_ms, start_ns=0):
    rows, t = [], start_ns
    for i, iv in enumerate([0.0, *intervals_ms]):
        t += int(iv * 1e6)
        rows.append({"frame": i, "t_ns": t, "cpu_ns": 1000, "gpu_ns": 2_000_000, "input": 0})
    return rows


class AnalyzeTests(unittest.TestCase):
    meta = {"display_mode": {"refresh_hz": 60}}

    def test_steady_60(self):
        res = analyze_frames.analyze(self.meta, [], rows_from_intervals([1000 / 60] * 600), warmup_s=0)
        self.assertAlmostEqual(res["mean_fps"], 60, places=1)
        self.assertEqual(res["late_intervals"], 0)
        self.assertEqual(res["estimated_missed_refreshes"], 0)
        self.assertAlmostEqual(res["gpu_ms"]["median"], 2.0)

    def test_missed_refreshes_and_lows(self):
        iv = [1000 / 60] * 594 + [1000 / 60 * 3] * 6   # 6 frames each missing 2 refreshes
        res = analyze_frames.analyze(self.meta, [], rows_from_intervals(iv), warmup_s=0)
        self.assertEqual(res["late_intervals"], 6)
        self.assertEqual(res["estimated_missed_refreshes"], 12)
        self.assertAlmostEqual(res["low_1pct_fps"], 20.0, places=1)

    def test_warmup_discarded(self):
        iv = [1.0] * 50 + [1000 / 60] * 300            # startup burst under 0.1 s
        res = analyze_frames.analyze(self.meta, [], rows_from_intervals(iv), warmup_s=0.1)
        self.assertEqual(res["early_intervals"], 0)

    def test_csv_roundtrip(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "x.csv"
            p.write_text('# {"label":"t","display_name":"Dell Inc. AW2725DM ABC1234",'
                         '"display_mode":{"w":1,"h":1,"refresh_hz":60}}\n'
                         "# input t_ns=5 pressed=1\nframe,t_ns,cpu_ns,gpu_ns,input\n"
                         "0,0,1,2,0\n1,16666667,1,2,1\n")
            meta, inputs, rows = analyze_frames.load(p)
            self.assertEqual(inputs, [{"t_ns": 5, "pressed": 1}])
            self.assertEqual(rows[1]["input"], 1)
            red = baseline.redact_csv(p)
            self.assertNotIn("ABC1234", p.read_text())
            self.assertTrue(red["display_name"].startswith("Dell Inc. AW2725DM #"))


class KvmSummaryTests(unittest.TestCase):
    def test_switch_cycle(self):
        lay = {"source": "x", "outputs": []}
        conns = {"card1-DP-1": {"status": "connected", "edid": "e1", "modes": "m"}}
        ev = [
            {"t": 0.0, "event": "start", "connectors": conns, "usb": {}, "layout": lay},
            {"t": 1.0, "event": "connector_status", "connector": "card1-DP-1", "from": "connected", "to": "disconnected"},
            {"t": 1.2, "event": "usb_remove", "port": "3-2", "device": "kbd"},
            {"t": 1.4, "event": "usb_remove", "port": "3-3", "device": "mouse"},
            {"t": 4.0, "event": "connector_status", "connector": "card1-DP-1", "from": "disconnected",
             "to": "connected", "edid_retained": True, "modes_retained": True},
            {"t": 4.1, "event": "usb_add", "port": "3-2", "device": "kbd"},
            {"t": 9.0, "event": "stop", "connectors": conns, "usb": {}, "layout": lay},
        ]
        s = kvm_observe.summarize(ev)
        c = s["connectors"]["card1-DP-1"]
        self.assertEqual((c["disconnects"], c["reconnects"]), (1, 1))
        self.assertEqual(c["disconnected_s"], [3.0])
        self.assertTrue(c["all_edids_retained"])
        self.assertEqual(len(s["usb_episodes"]), 2)
        self.assertEqual(s["usb_devices_detached_at_least_once"], ["kbd", "mouse"])
        self.assertTrue(s["final_layout_matches_initial"])

    def test_first_sighting_and_arrival_timing(self):
        lay = {"source": "x", "outputs": []}
        conns = {n: {"status": "disconnected", "edid": None, "modes": ""} for n in ("c-DP-1", "c-DP-2")}
        ev = [
            {"t": 0.0, "event": "start", "connectors": conns, "usb": {}, "layout": lay},
            {"t": 5.0, "event": "connector_status", "connector": "c-DP-2", "from": "disconnected", "to": "connected"},
            {"t": 5.4, "event": "connector_status", "connector": "c-DP-1", "from": "disconnected", "to": "connected"},
            {"t": 5.5, "event": "connector_identity", "connector": "c-DP-2", "first_sighting": True, "edid": "e2",
             "edid_retained": None, "modes_retained": None, "populated_after_s": 0.5},
            {"t": 7.0, "event": "usb_add", "port": "1-3", "device": "05e3:0610 USB2.1 Hub"},
            {"t": 7.2, "event": "usb_add", "port": "1-3.3", "device": "1532:054a Soundbar"},
            {"t": 8.9, "event": "usb_add", "port": "1-3.1", "device": "1b1c:1b49 Keyboard"},
            {"t": 10.0, "event": "connector_status", "connector": "c-DP-1", "from": "connected", "to": "disconnected"},
            {"t": 10.0, "event": "usb_remove", "port": "1-3.1", "device": "1b1c:1b49 Keyboard"},
            {"t": 10.1, "event": "connector_status", "connector": "c-DP-2", "from": "connected", "to": "disconnected"},
            {"t": 15.0, "event": "connector_status", "connector": "c-DP-2", "from": "disconnected", "to": "connected"},
            {"t": 15.3, "event": "connector_identity", "connector": "c-DP-2", "first_sighting": False, "edid": "e2",
             "edid_retained": True, "modes_retained": True, "populated_after_s": 0.3},
            {"t": 18.6, "event": "usb_add", "port": "1-3.1", "device": "1b1c:1b49 Keyboard"},
            {"t": 20.0, "event": "stop", "connectors": conns, "usb": {}, "layout": lay},
        ]
        s = kvm_observe.summarize(ev)
        c = s["connectors"]["c-DP-2"]
        self.assertEqual(c["first_sightings"], 1)
        self.assertTrue(c["all_edids_retained"])          # first sighting is not counted as a change
        self.assertEqual(len(s["arrivals"]), 2)
        self.assertEqual(s["arrivals"][0]["other_displays_after_s"], [0.4])
        self.assertNotIn("05e3:0610 USB2.1 Hub", s["arrivals"][0]["devices_after_s"])
        self.assertEqual(s["arrival_medians_s"]["1b1c:1b49 Keyboard"], 3.75)
        self.assertEqual(s["departures"], [{"t": 10.0, "usb_removed_after_s": 0.0}])


class CameraLatencyTests(unittest.TestCase):
    def test_added_delay_and_target(self):
        rows = [{"condition": "direct", "trial": i, "camera_fps": 240, "press_frame": 0, "photon_frame": 6}
                for i in range(10)]
        rows += [{"condition": "stream", "trial": i, "camera_fps": 240, "press_frame": 0, "photon_frame": 9}
                 for i in range(10)]
        rows.append({"condition": "direct", "trial": 99, "camera_fps": 240, "press_frame": "", "photon_frame": 50})
        s = camera_latency.summarize(rows, refresh_hz=120)
        self.assertEqual(s["conditions"]["direct"]["trials"], 10)   # blank press skipped
        self.assertEqual(s["conditions"]["direct"]["median_ms"], 25.0)
        st = s["conditions"]["stream"]
        self.assertEqual(st["added_p95_ms"], 12.5)
        self.assertEqual(st["target_added_p95_ms"], 16.67)
        self.assertTrue(st["meets_target"])


class KscreenModeTests(unittest.TestCase):
    screen = {"outputs": [{"name": "DP-1", "currentModeId": "40", "modes": [
        {"id": "40", "size": {"width": 2560, "height": 1440}, "refreshRate": 119.998},
        {"id": "41", "size": {"width": 2560, "height": 1440}, "refreshRate": 59.951},
        {"id": "43", "size": {"width": 1920, "height": 1080}, "refreshRate": 60.0}]}]}

    def test_resolve_nearest_refresh(self):
        self.assertEqual(baseline.resolve_modes(["DP-1=2560x1440@60"], self.screen), ["output.DP-1.mode.41"])
        self.assertEqual(baseline.resolve_modes(["DP-1=2560x1440@120"], self.screen), ["output.DP-1.mode.40"])

    def test_reject_unavailable(self):
        for bad in ("DP-1=1920x1080@144", "DP-1=3840x2160@60", "DP-9=1920x1080@60", "DP-1:1080p"):
            with self.assertRaises(ValueError):
                baseline.resolve_modes([bad], self.screen)

    def test_restore_args(self):
        self.assertEqual(baseline.current_mode_args(self.screen, ["DP-1"]), ["output.DP-1.mode.40"])


class CameraExtractTests(unittest.TestCase):
    def test_onsets_need_dark_run(self):
        import numpy as np
        b = np.array([0] * 10 + [255] * 5 + [0] * 3 + [255] * 3 + [0] * 10 + [120] + [255] * 4, float)
        on, lv = camera_extract.onsets_from(b)
        self.assertEqual(on, [10, 31])     # the 3-frame gap is too short to be a new press
        self.assertEqual(lv["dark"], 0.0)

    def test_frame_ms_from_refresh_clock(self):
        phase = [(i // 2) % 8 for i in range(600)]          # 240 fps camera, 120 Hz clock
        ms = camera_extract.frame_ms_near(phase, [50.0] * 600, 300, 120.0)
        self.assertAlmostEqual(1000 / ms, 240, delta=2)
        phase = [(i * 2) % 8 for i in range(600)]           # 60 fps camera: 2 refreshes/frame
        ms = camera_extract.frame_ms_near(phase, [50.0] * 600, 300, 120.0)
        self.assertAlmostEqual(1000 / ms, 60, delta=1)

    def test_transient_onset(self):
        import numpy as np
        env = np.full(1000, 1.0)
        env[400:405] = [5, 20, 40, 30, 10]                  # a click at bin 400 (1 ms bins)
        t, snr = camera_extract.transient_onset(env, 0.001, 0.3, 0.6)
        self.assertAlmostEqual(t, 0.401, places=3)         # onset: first bin above 30% of the peak
        self.assertGreater(snr, 30)
        self.assertIsNone(camera_extract.transient_onset(env, 0.001, 0.402, 0.6))  # mid-click start

    def test_suggest_press_is_end_of_motion(self):
        import numpy as np
        m = np.zeros(60)
        m[38:45] = 5.0                     # finger moving into frames 38..44
        self.assertEqual(camera_extract.suggest_press(m, 50, 31), 44)


class NetbenchTests(unittest.TestCase):
    def test_stream_stats(self):
        ms = 1_000_000
        # seq, sent_ns, recv_ns: 10 sent, #3 lost, #5 duplicated, #7/#8 swapped
        arr = [(i, i * ms, i * ms + 500_000) for i in (0, 1, 2, 4, 5, 5, 6, 8, 7, 9)]
        r = netbench.stream_stats(arr, expected=10)
        self.assertEqual((r["lost"], r["duplicates"], r["reordered"]), (1, 1, 1))
        self.assertEqual(r["loss_pct"], 10.0)
        self.assertEqual(r["jitter_ms"], 0.0)          # constant transit time
        jittery = [(i, i * ms, i * ms + (0 if i % 2 else 2 * ms)) for i in range(200)]
        self.assertGreater(netbench.stream_stats(jittery, 200)["jitter_ms"], 1.5)


if __name__ == "__main__":
    unittest.main()
