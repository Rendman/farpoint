# Farpoint host for Fedora: packs the files packaging/linux/stage.sh laid out (fp_stage), built by
# packaging/linux/build-in-container.sh rpm inside tools/release's Fedora container.
%global debug_package %{nil}

Name:           farpoint-host
Version:        %{fp_version}
Release:        1%{?dist}
Summary:        Farpoint host: virtual monitors streamed to a Farstation thin client
License:        GPL-3.0-or-later AND GPL-2.0-or-later
ExclusiveArch:  x86_64
Requires:       dkms pipewire kmod iproute openssh-server
Recommends:     kernel-devel v4l2loopback
Suggests:       firewalld NetworkManager

%description
farpoint-drm (DKMS) gives the desktop virtual monitors named and sized like a
Farstation's own; farpoint-host encodes them on the GPU (VA-API) and streams
them, with sound, input, microphone, webcam and USB devices, to Farstation.

%install
cp -a %{fp_stage}/. %{buildroot}/

%files
/usr/bin/farpoint-host
/usr/bin/farpoint-host-setup
/usr/lib/systemd/system/farpoint-host.service
/usr/lib/systemd/system/farpoint-monitors.service
/usr/lib/modprobe.d/farpoint-drm.conf
/usr/lib/udev/rules.d/80-farpoint-gpu-awake.rules
%dir /etc/farpoint
%config(noreplace) /etc/farpoint/host.conf
/usr/src/farpoint-drm-%{version}
/usr/lib/farpoint
/usr/share/doc/farpoint-host

%post
if [ "$1" -eq 1 ]; then /usr/lib/farpoint/package-scripts configure 1; else /usr/lib/farpoint/package-scripts configure 0; fi

%preun
if [ "$1" -eq 0 ]; then /usr/lib/farpoint/package-scripts remove; fi

%postun
systemctl daemon-reload >/dev/null 2>&1 || :
