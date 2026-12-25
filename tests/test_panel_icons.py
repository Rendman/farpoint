"""The sidebar's session and power controls: an icon bar above the footer (client/panel.h)."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
FONTS = [Path('/usr/share/fonts/TTF'), Path('/usr/share/fonts/truetype/dejavu')]


def font(name):
    for d in FONTS:
        if (d / name).exists():
            return str(d / name)
    return None


def pkg(*args):
    try:
        return subprocess.run(['pkg-config', *args, 'freetype2'], check=True, capture_output=True,
                              text=True).stdout.split()
    except (OSError, subprocess.CalledProcessError):
        return None


@unittest.skipUnless(shutil.which('g++') and pkg('--cflags') is not None and font('DejaVuSans.ttf'),
                     'needs g++, freetype2 and DejaVu fonts')
class IconBar(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.exe = Path(cls.tmp.name) / 'panel_harness'
        subprocess.run(['g++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-O1', f'-I{ROOT / "client"}',
                        *pkg('--cflags'), str(ROOT / 'tests' / 'panel_harness.cpp'), '-o', str(cls.exe),
                        *pkg('--libs'), '-pthread'], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_layout_pointer_keyboard_and_confirmation(self):
        out = subprocess.run([str(self.exe), font('DejaVuSans.ttf'), font('DejaVuSans-Bold.ttf'),
                              os.environ.get('PANEL_SCREENSHOTS', '')] if os.environ.get('PANEL_SCREENSHOTS')
                             else [str(self.exe), font('DejaVuSans.ttf'), font('DejaVuSans-Bold.ttf')],
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
        self.assertIn('ok (0 failures)', out.stdout)

    def test_power_still_needs_two_clicks(self):
        src = (ROOT / 'client' / 'panel.h').read_text()
        self.assertIn('if (confirm_ != r.action) {   // a second click within 4 s does it', src)
        self.assertIn('"Click again to restart"', src)
        self.assertIn('"Click again to power off"', src)


if __name__ == '__main__':
    unittest.main()
