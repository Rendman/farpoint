"""The Debian/RPM file layout (packaging/linux/stage.sh) matches the RPM spec and the Arch package."""

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def staged(version="0.1.99"):
    with tempfile.TemporaryDirectory() as d:
        binary = Path(d) / "farpoint-host"
        binary.write_text("#!/bin/sh\n")
        dest = Path(d) / "pkg"
        subprocess.run(["sh", str(ROOT / "packaging/linux/stage.sh"), str(dest), version, str(binary)], check=True)
        files = {"/" + str(p.relative_to(dest)) for p in dest.rglob("*") if p.is_file()}
        scripts = (dest / "usr/lib/farpoint/package-scripts").read_text()
        dkms = (dest / f"usr/src/farpoint-drm-{version}/dkms.conf").read_text()
        unit = (dest / "usr/lib/systemd/system/farpoint-host.service").read_text()
    return files, scripts, dkms, unit


class LinuxPackageTest(unittest.TestCase):
    def test_spec_lists_every_staged_file(self):
        files, *_ = staged()
        entries = []
        for line in (ROOT / "packaging/rpm/farpoint-host.spec").read_text().split("%files", 1)[1].splitlines():
            line = re.sub(r"^%(config\(noreplace\)|dir|doc)\s+", "", line.strip())
            if line.startswith("%"):
                break
            if line.startswith("/"):
                entries.append(line.replace("%{version}", "0.1.99"))
        for f in files:
            self.assertTrue(any(f == e or f.startswith(e.rstrip("/") + "/") for e in entries), f"{f} not in %files")

    def test_same_files_as_the_arch_package(self):
        files, *_ = staged()
        pkgbuild = (ROOT / "packaging/arch/PKGBUILD").read_text()
        for f in files:
            if f.startswith(("/usr/lib/farpoint/", "/usr/src/")):
                continue   # Debian/RPM only (pacman hooks instead), and the versioned DKMS directory
            self.assertIn(f.rsplit("/", 1)[0].lstrip("/"), pkgbuild.replace("$pkgdir/", "").replace("$pkgname", "farpoint-host"),
                          f"{f}: not installed by the Arch package")

    def test_gpu_stays_awake(self):
        # amdgpu powered a headless host's GPU down between frames; a failed wake-up froze a test host (2026-12-06)
        files, *_ = staged()
        self.assertIn("/usr/lib/udev/rules.d/80-farpoint-gpu-awake.rules", files)
        rule = (ROOT / "deploy/host/farpoint-gpu-awake.rules").read_text()
        self.assertIn('ATTR{vendor}=="0x1002", ATTR{class}=="0x030000", ATTR{power/control}="on"', rule)
        setup = (ROOT / "deploy/host/farpoint-host-setup").read_text()
        self.assertIn("gpu_awake\n", setup)    # applied at once on install and upgrade
        self.assertIn("    gpu_release\n", setup)   # undone by --remove (Debian/RPM removal, uninstall.sh)
        self.assertIn("80-farpoint-gpu-awake.rules", (ROOT / "packaging/arch/farpoint-host.install").read_text())
        self.assertIn("/etc/udev/rules.d/80-farpoint-gpu-awake.rules", (ROOT / "deploy/host/install.sh").read_text())
        self.assertIn("/etc/udev/rules.d/80-farpoint-gpu-awake.rules", (ROOT / "deploy/host/uninstall.sh").read_text())

    def test_versions_and_paths_filled_in(self):
        _, scripts, dkms, unit = staged("0.1.99")
        self.assertIn("VER=0.1.99\n", scripts)
        self.assertIn('PACKAGE_VERSION="0.1.99"', dkms)
        self.assertNotIn("CLEAN=", dkms)
        self.assertIn("ExecStart=/usr/bin/farpoint-host ", unit)
        self.assertNotIn("/usr/local/bin", unit)

    def test_console_port_released_after_any_stop(self):
        # A crash must not leave the recovery console's port switched off (docs/install.md: Recovery console)
        _, _, _, unit = staged()
        self.assertIn("ExecStopPost=-+/usr/bin/farpoint-host --release-console $FARPOINT_HOST_ARGS", unit)
        host = (ROOT / "host/farpoint_host.cpp").read_text()
        self.assertEqual(host.count("ioctl(ctl, FARPOINT_IOC_SET_CONNECTED"), 1)   # only in set_connected()
        self.assertIn("if (!c.connected) g_console.show();", host)


if __name__ == "__main__":
    unittest.main()
