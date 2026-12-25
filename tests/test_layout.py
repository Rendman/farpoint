"""The client's monitor order from the FarStation desktop's monitors.xml (client/layout.h): left to right by the
saved x/y, only from a configuration whose switched-on outputs are exactly the connected ones."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

DRIVER = r'''
#include "layout.h"
#include <fstream>
#include <iostream>
#include <iterator>
int main(int argc, char** argv) {
    std::ifstream f(argv[1]);
    std::string xml((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<std::string> conns(argv + 2, argv + argc);
    std::string why;
    auto order = fp::layout_order(xml, conns, &why);
    if (order.empty()) { std::cout << "none: " << why << "\n"; return 0; }
    for (size_t i = 0; i < order.size(); ++i) std::cout << (i ? "," : "") << order[i];
    std::cout << "\n";
}
'''


def output(name, x=None, y=0, on=True):
    if not on:
        return f'      <output name="{name}">\n      </output>\n'
    return (f'      <output name="{name}">\n          <vendor>DEL</vendor>\n          <width>2560</width>\n'
            f'          <height>1440</height>\n          <rate>60</rate>\n          <x>{x}</x>\n          <y>{y}</y>\n'
            f'          <rotation>normal</rotation>\n          <primary>no</primary>\n      </output>\n')


def monitors(*configs):
    body = ''.join('  <configuration>\n      <clone>no</clone>\n' + ''.join(c) + '  </configuration>\n' for c in configs)
    return f'<monitors version="1">\n{body}</monitors>\n'


@unittest.skipUnless(shutil.which('g++'), 'needs g++')
class LayoutTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / 'driver.cpp').write_text(DRIVER)
        cls.exe = d / 'driver'
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Werror', '-I', str(ROOT / 'client'), str(d / 'driver.cpp'),
                        '-o', str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def order(self, xml, *conns):
        f = Path(self.tmp.name) / 'monitors.xml'
        f.write_text(xml)
        return subprocess.run([str(self.exe), str(f), *conns], capture_output=True, text=True,
                              check=True).stdout.strip()

    def test_follows_saved_positions(self):
        # A desk cabled with DP-2 on the left, as saved by MATE's Displays tool (empty entries = absent outputs).
        xml = monitors([output('DP-1', 2560), output('HDMI-1', on=False), output('DP-2', 0), output('DP-3', on=False)])
        self.assertEqual(self.order(xml, 'DP-1', 'DP-2'), 'DP-2,DP-1')
        self.assertEqual(self.order(xml, 'DP-2', 'DP-1'), 'DP-2,DP-1')

    def test_picks_the_configuration_for_the_connected_monitors(self):
        one = [output('DP-1', 0), output('DP-2', on=False)]
        two = [output('DP-1', 0), output('DP-2', -2560)]
        three = [output('DP-1', 2560), output('DP-2', 5120), output('HDMI-1', 0)]
        xml = monitors(one, two, three)
        self.assertEqual(self.order(xml, 'DP-1'), 'DP-1')
        self.assertEqual(self.order(xml, 'DP-1', 'DP-2'), 'DP-2,DP-1')
        # KMS calls it HDMI-A-1, X HDMI-1.
        self.assertEqual(self.order(xml, 'DP-1', 'DP-2', 'HDMI-A-1'), 'HDMI-A-1,DP-1,DP-2')

    def test_stacked_monitors_go_top_to_bottom(self):
        xml = monitors([output('DP-1', 0, 1440), output('DP-2', 0, 0)])
        self.assertEqual(self.order(xml, 'DP-1', 'DP-2'), 'DP-2,DP-1')

    def test_no_match_means_no_order(self):
        xml = monitors([output('DP-1', 2560), output('DP-2', 0)])
        self.assertEqual(self.order(xml, 'DP-1', 'DP-3'), 'none: no saved layout for these monitors')
        self.assertEqual(self.order('<monitors version="2"></monitors>', 'DP-1'),
                         'none: not a version 1 monitors.xml')
        self.assertEqual(self.order('', 'DP-1'), 'none: not a version 1 monitors.xml')
        broken = monitors([output('DP-1', 2560), '      <output name="DP-2">\n          <width>2560</width>\n      </output>\n'])
        self.assertEqual(self.order(broken, 'DP-1', 'DP-2'), 'none: no saved layout for these monitors')


if __name__ == '__main__':
    unittest.main()
