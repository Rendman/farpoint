#!/bin/sh
# First-boot provisioning for the Farpoint M1 guest (runs once, as root, via cloud-init).
set -eu

# Keep the serial console usable for recovery under the host kernel too.
systemctl enable serial-getty@ttyS0.service

# Record what was installed (Debian repositories are not snapshot-pinned).
dpkg-query -W -f '${Package} ${Version}\n' > /root/packages.txt

# Don't let a later Debian kernel upgrade change the boot path silently.
apt-mark hold linux-image-cloud-amd64 >/dev/null 2>&1 || true

echo "farpoint-m1 provisioned" > /etc/farpoint-guest
