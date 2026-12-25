"""The client's clock offset (common/farpoint_offset.h): it follows the FarStation clock while timesyncd slews it
(2026-12-05: the first sync after boot ran CLOCK_MONOTONIC ~1 % fast for ~15 s, and the old filter, which kept the
fastest exchange ever, was up to 145 ms off for 40 s), and still prefers fast exchanges over queued ones."""
import random
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

DRIVER = r'''
#include "farpoint_offset.h"
#include <iostream>
int main() {
    fp::ClockOffset c;
    std::string op;
    long long t0, th, t1;
    while (std::cin >> op) {
        if (op == "reset") { c.reset(); std::cout << "none\n"; continue; }
        std::cin >> t0 >> th >> t1;
        c.add(t0, th, t1);
        std::cout << c.offset_ns() << " " << c.rtt_ns() << "\n";
    }
}
'''

MS = 1_000_000


def exchanges(seconds, slew=None, seed=1):
    """PING every 200 ms. The host clock is the reference; the client clock = host - true offset, and the true
    offset changes at `slew` (ns per ns) between the times given. One-way delays: 60-200 us, with an occasional
    queued exchange of a few ms. Yields (t0, th, t1, true offset at th)."""
    rnd = random.Random(seed)
    host = 0
    offset = 5_000 * MS   # host - client
    step = 200 * MS
    while host < seconds * 1000 * MS:
        d1 = rnd.randint(60_000, 200_000) + (rnd.random() < 0.1) * rnd.randint(1, 5) * MS
        d2 = rnd.randint(60_000, 200_000) + (rnd.random() < 0.1) * rnd.randint(1, 5) * MS
        def rate(t):
            return slew[2] if slew and slew[0] <= t < slew[1] else 0.0
        t0 = host - offset
        offset -= int(rate(host) * d1)
        th = host + d1
        offset_at_th = offset
        offset -= int(rate(host) * d2)
        t1 = th + d2 - offset
        yield t0, th, t1, offset_at_th
        offset -= int(rate(host) * (step - d1 - d2))
        host += step


@unittest.skipUnless(shutil.which('g++'), 'needs g++')
class ClockOffsetTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / 'driver.cpp'
        src.write_text(DRIVER)
        cls.exe = Path(cls.tmp.name) / 'driver'
        subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-O1', f'-I{ROOT / "common"}', str(src),
                        '-o', str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_filter(self, lines):
        out = subprocess.run([str(self.exe)], input='\n'.join(lines) + '\n', capture_output=True, text=True,
                             check=True).stdout.split('\n')
        return out[:len(lines)]

    def errors(self, ex):
        out = self.run_filter([f'add {t0} {th} {t1}' for t0, th, t1, _ in ex])
        return [abs(int(o.split()[0]) - true) for o, (_, _, _, true) in zip(out, ex)], out

    def test_steady_clocks_stay_sub_millisecond(self):
        err, out = self.errors(list(exchanges(60)))
        self.assertLess(max(err[5:]), 0.3 * MS)
        self.assertLess(max(int(o.split()[1]) for o in out[5:]), 1 * MS)   # a queued exchange never wins

    def test_follows_a_timesyncd_slew(self):
        """The client clock 1 % fast for 15 s (the offset falls 10 ms per second, 150 ms in all)."""
        ex = list(exchanges(60, slew=(10_000 * MS, 25_000 * MS, 0.01)))
        err, _ = self.errors(ex)
        self.assertLess(max(err), 12 * MS)     # at most ~1 s of slew behind, never the whole correction
        after = [e for (_, th, _, _), e in zip(ex, err) if th > 27_000 * MS]
        self.assertLess(max(after), 0.3 * MS)  # back to sub-millisecond within 2 s of the slew ending

    def test_old_fast_exchanges_expire(self):
        """A fast exchange from more than a second ago gives way to a slower recent one."""
        out = self.run_filter(['add 0 1000000 200000',           # rtt 200 us, offset 900 us
                               'add 1500000000 1510000000 1501000000'])   # 1.5 s later: rtt 1 ms, offset 9.5 ms
        self.assertEqual(out[0].split(), ['900000', '200000'])
        self.assertEqual(out[1].split(), ['9500000', '1000000'])

    def test_a_new_connection_starts_over(self):
        out = self.run_filter(['add 0 1000000 200000', 'reset', 'add 10 2000010 1000010'])
        self.assertEqual(out[2].split(), ['1500000', '1000000'])

    def test_client_uses_it(self):
        src = (ROOT / 'client/farpoint_client.cpp').read_text()
        self.assertIn('g_ctrl.clock.add(m.num("t"), m.num("h"), int64_t(fp::mono_ns()))', src)
        self.assertNotIn('best_rtt_ns * 3 / 2', src)
        self.assertIn('now - last_ping > 200000000ull', src)


class AudioIdleTest(unittest.TestCase):
    def test_a_stopped_stream_is_idle_not_underrun(self):
        """The last chunk stays queued for time_of, so once the workstation stopped sending, every second of
        silence counted as underrun (2026-12-05: ~1000 ms/s while a video was paused)."""
        src = (ROOT / 'client/audio_out.h').read_text()
        block = src.split('// The workstation stopped sending', 1)[1].split('return;', 1)[0]
        for needle in ('jitter_.back().index + AUDIO_FRAME', 'kMaxLateNs < want', 'jitter_.clear()',
                       'silence(false)', 'locked_ = false'):
            self.assertIn(needle, block)


if __name__ == '__main__':
    unittest.main()
