"""The host's log (common/farpoint_log.h): events on stdout, every line in compressed daily files, idle stats
lines collapsed, old files deleted. Builds a small driver that feeds stdin's lines through the logger."""
from compression import zstd
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]


def _group(name):
    import grp
    try:
        return grp.getgrnam(name)
    except KeyError:
        return None

DRIVER = r'''
#include "farpoint_log.h"
#include <iostream>
int main(int argc, char** argv) {
    std::string why;
    if (argc > 1 && !fp::host_log().open(argv[1], 30, &why)) { std::cerr << why << "\n"; return 1; }
    for (std::string l; std::getline(std::cin, l);) fp::host_log().line(l);
    fp::host_log().close();
}
'''

ACTIVE = '{"kind":"host_stream","stream":0,"output":0,"frames_in":60,"encoded":60,"packets":900,"send_errors":0,"kbps":71000}'
IDLE = '{"kind":"host_stream","stream":0,"output":0,"frames_in":0,"encoded":0,"packets":0,"send_errors":0,"kbps":0}'
AUDIO_IDLE = '{"kind":"client_stream","received":0,"lost":0,"decode_errors":0,"stream":"audio","underrun_ms":1002.7}'
AUDIO = '{"kind":"client_stream","received":200,"lost":0,"decode_errors":0,"stream":"audio","underrun_ms":0.0}'
HOST_AUDIO = '{"kind":"host_audio","packets":200,"kbps":193}'
CONNECT = '{"event":"connect","peer":"192.168.1.50","session":"1"}'
PHASE = '{"event":"phase_adjust","stream":0,"output":0,"adjust_us":-12,"ok":true}'
ERROR = '{"event":"error","what":"handshake timeout"}'


@unittest.skipUnless(shutil.which('g++') and shutil.which('pkg-config'), 'needs g++')
class HostLogTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / 'driver.cpp'
        src.write_text(DRIVER)
        cls.exe = Path(cls.tmp.name) / 'driver'
        subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-O1', f'-I{ROOT / "common"}', str(src),
                        '-o', str(cls.exe), '-lzstd'], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_log(self, lines, log_dir=None):
        args = [str(self.exe)] + ([str(log_dir)] if log_dir else [])
        out = subprocess.run(args, input='\n'.join(lines) + '\n', capture_output=True, text=True, check=True).stdout
        files = sorted(Path(log_dir).glob('host-*.jsonl.zst')) if log_dir else []
        kept = [json.loads(l) for f in files for l in zstd.decompress(f.read_bytes()).decode().splitlines()]
        return out.splitlines(), kept, files

    def test_without_a_directory_everything_goes_to_stdout_unchanged(self):
        lines = [CONNECT, ACTIVE, IDLE, IDLE, PHASE, ERROR]
        out, _, _ = self.run_log(lines)
        self.assertEqual(out, lines)

    def test_events_on_stdout_everything_in_the_file(self):
        with tempfile.TemporaryDirectory() as d:
            out, kept, files = self.run_log([CONNECT, ACTIVE, HOST_AUDIO, PHASE, ERROR], d)
            self.assertEqual(out, [CONNECT, ERROR])   # no stats, no phase-lock steps in the journal
            self.assertEqual(len(files), 1)
            self.assertRegex(files[0].name, r'^host-\d{4}-\d\d-\d\dT\d\d-\d\d-\d\d\.jsonl\.zst$')
            self.assertEqual([k.get('event') or k.get('kind') for k in kept],
                             ['connect', 'host_stream', 'host_audio', 'phase_adjust', 'error'])
            for k in kept:
                self.assertRegex(k['ts'], r'^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}[+-]\d\d:\d\d$')
            self.assertEqual(kept[1]['kbps'], 71000)
            self.assertEqual(os.stat(files[0]).st_mode & 0o777, 0o640)
            admins = next((g for g in ('wheel', 'adm') if _group(g)), None)
            if admins and _group(admins).gr_gid in os.getgroups():   # a group we may give files to
                self.assertEqual(os.stat(files[0]).st_gid, _group(admins).gr_gid)

    def test_idle_lines_are_collapsed_per_stream(self):
        with tempfile.TemporaryDirectory() as d:
            lines = [ACTIVE, IDLE, AUDIO_IDLE, IDLE, AUDIO_IDLE, IDLE, HOST_AUDIO, ACTIVE, AUDIO, IDLE]
            _, kept, _ = self.run_log(lines, d)
            video = [k for k in kept if k['kind'] == 'host_stream']
            self.assertEqual([(k['frames_in'], k.get('idle'), k.get('idle_skipped')) for k in video],
                             [(60, None, None), (0, True, None), (60, None, 2), (0, True, None)])
            audio = [k for k in kept if k['kind'] == 'client_stream']
            self.assertEqual([(k['received'], k.get('idle'), k.get('idle_skipped')) for k in audio],
                             [(0, True, None), (200, None, 1)])
            self.assertEqual(sum(k['kind'] == 'host_audio' for k in kept), 1)   # never collapsed

    def test_a_loss_is_never_idle(self):
        lossy = IDLE.replace('"send_errors":0', '"send_errors":3')
        with tempfile.TemporaryDirectory() as d:
            _, kept, _ = self.run_log([IDLE, lossy, IDLE, IDLE], d)
            self.assertEqual([(k['send_errors'], k.get('idle')) for k in kept],
                             [(0, True), (3, None), (0, True)])

    def test_a_new_session_starts_fresh(self):
        with tempfile.TemporaryDirectory() as d:
            _, kept, _ = self.run_log([IDLE, IDLE, CONNECT, IDLE, ACTIVE], d)
            self.assertEqual([(k.get('event') or k.get('idle'), k.get('idle_skipped')) for k in kept],
                             [(True, None), ('connect', None), (True, None), (None, None)])

    def test_old_files_are_deleted_and_restarts_get_their_own_file(self):
        with tempfile.TemporaryDirectory() as d:
            old = Path(d) / 'host-2026-01-01T00-00-00.jsonl.zst'
            recent = Path(d) / 'host-2026-11-30T00-00-00.jsonl.zst'
            other = Path(d) / 'trace-1.csv'
            for f in (old, recent, other):
                f.write_bytes(zstd.compress(b'{"event":"x"}\n'))
            os.utime(old, (time.time() - 31 * 86400,) * 2)
            os.utime(recent, (time.time() - 2 * 86400,) * 2)
            self.run_log([ERROR], d)
            self.run_log([ERROR], d)
            self.assertFalse(old.exists())
            self.assertEqual(os.stat(recent).st_mode & 0o777, 0o640)   # older files get the same access
            self.assertTrue(recent.exists() and other.exists())
            self.assertEqual(len(list(Path(d).glob('host-*.jsonl.zst'))), 3)   # recent + one per run

    def test_client_lines_are_stamped(self):
        client = (ROOT / 'client/farpoint_client.cpp').read_text()
        self.assertIn('fp::stamped(line, fp::wall_stamp())', client)
        session = (ROOT / 'deploy/farstation/farpoint-session').read_text()
        # in 16 MB pieces, each compressed once full, tidying (age, 100 MB cap) as each starts: a days-long
        # session's plain log filled FarStation's storage (2026-12-19)
        self.assertIn('split -d -a 3 --line-bytes=16M', session)
        self.assertIn('{ cat > "$FILE" || cat > /dev/null; } 2>/dev/null; "$SELF" --tidy', session)
        self.assertIn('in_use "$f" && continue', session)
        self.assertIn('if [ "${1:-}" = --tidy ]; then tidy_logs; exit 0; fi', session)
        self.assertIn('tidy_logs\n', session)
        self.assertIn('zstd', (ROOT / 'deploy/farstation/packages.txt').read_text().split())

    def test_both_hosts_use_it(self):
        linux = (ROOT / 'host/farpoint_host.cpp').read_text()
        win = (ROOT / 'host/win/farpoint_host_win.cpp').read_text()
        for name, src in (('linux', linux), ('windows', win)):
            for needle in ('farpoint_log.h"', 'fp::host_log().line(', '"--log-dir"'):
                self.assertTrue(needle in src, f'{name}: {needle}')
        self.assertIn('--log-dir /var/log/farpoint', (ROOT / 'deploy/host/farpoint-host.service').read_text())
        self.assertIn('--log-dir', (ROOT / 'host/win/service.h').read_text())


if __name__ == '__main__':
    unittest.main()
