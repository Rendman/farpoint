#!/bin/sh
# Runs inside a release container (tools/release starts it): the checkout is at /src (read-only), results
# go to /out, owned by OWNER (uid:gid).
#   build-in-container.sh deb VERSION      farpoint-host_VERSION-1~deb13_amd64.deb (Debian, Ubuntu)
#   build-in-container.sh rpm VERSION      farpoint-host-VERSION-1.fcNN.x86_64.rpm (Fedora)
#   build-in-container.sh client VERSION   farpoint-client for Farstation (Debian 13)
set -eu
KIND=$1 VER=$2
W=/w
rm -rf "$W" && mkdir -p "$W/driver"
cp -r /src/client /src/common /src/host /src/tools /src/deploy /src/packaging /src/docs "$W/"
cp -r /src/driver/linux "$W/driver/"
cp /src/LICENSE "$W/"
HARDEN='-O2 -g -fstack-protector-strong -D_FORTIFY_SOURCE=2 -fPIE -pie -Wl,-z,relro,-z,now'

finish() { chown -R "${OWNER:-0:0}" /out; }
trap finish EXIT

case $KIND in
client)
    make -s -C "$W/tools" OUT="$W/build" "$W/build/farpoint-client"
    cp "$W/build/farpoint-client" /out/farpoint-client
    ;;
deb)
    CXXFLAGS="$(dpkg-buildflags --get CXXFLAGS) $(dpkg-buildflags --get CPPFLAGS) $(dpkg-buildflags --get LDFLAGS)"
    export CXXFLAGS
    make -s -C "$W/tools" OUT="$W/build" "$W/build/farpoint-host"
    P=$W/pkg
    sh "$W/packaging/linux/stage.sh" "$P" "$VER" "$W/build/farpoint-host"
    # shellcheck source=/dev/null
    . /etc/os-release
    case $ID in
        debian) SUFFIX=deb$VERSION_ID HEADERS=linux-headers-amd64 ;;
        ubuntu) SUFFIX=ubuntu$VERSION_ID HEADERS=linux-headers-generic ;;
        *) SUFFIX=$ID$VERSION_ID HEADERS=linux-headers ;;
    esac
    # Library dependencies from the binary, as dh_shlibdeps does.
    mkdir -p "$W/debian"
    printf 'Source: farpoint-host\n\nPackage: farpoint-host\nArchitecture: amd64\n' >"$W/debian/control"
    SHLIBS=$(cd "$W" && dpkg-shlibdeps -O pkg/usr/bin/farpoint-host 2>/dev/null | sed -n 's/^shlibs:Depends=//p')
    [ -n "$SHLIBS" ] || { echo "dpkg-shlibdeps found no library dependencies" >&2; exit 1; }
    install -d "$P/DEBIAN"
    cat >"$P/DEBIAN/control" <<CONTROL
Package: farpoint-host
Version: $VER-1~$SUFFIX
Architecture: amd64
Maintainer: Farpoint <farpoint@localhost>
Installed-Size: $(du -sk --exclude=DEBIAN "$P" | cut -f1)
Depends: $SHLIBS, dkms, pipewire, kmod, iproute2, openssh-server
Recommends: $HEADERS, v4l2loopback-dkms
Suggests: ufw | firewalld, network-manager
Section: x11
Priority: optional
Description: Farpoint host: virtual monitors streamed to a Farstation thin client
 farpoint-drm (DKMS) gives the desktop virtual monitors named and sized like a
 Farstation's own; farpoint-host encodes them on the GPU (VA-API) and streams
 them, with sound, input, microphone, webcam and USB devices, to Farstation.
CONTROL
    echo /etc/farpoint/host.conf >"$P/DEBIAN/conffiles"
    cat >"$P/DEBIAN/postinst" <<'SCRIPT'
#!/bin/sh
set -e
if [ "$1" = configure ]; then
    if [ -z "${2:-}" ]; then /usr/lib/farpoint/package-scripts configure 1; else /usr/lib/farpoint/package-scripts configure 0; fi
fi
SCRIPT
    cat >"$P/DEBIAN/prerm" <<'SCRIPT'
#!/bin/sh
set -e
case "$1" in remove|deconfigure) /usr/lib/farpoint/package-scripts remove ;; esac
SCRIPT
    cat >"$P/DEBIAN/postrm" <<'SCRIPT'
#!/bin/sh
set -e
case "$1" in remove|purge) systemctl daemon-reload >/dev/null 2>&1 || true ;; esac
if [ "$1" = purge ]; then rmdir /etc/farpoint 2>/dev/null || true; fi
SCRIPT
    chmod 755 "$P/DEBIAN/postinst" "$P/DEBIAN/prerm" "$P/DEBIAN/postrm"
    dpkg-deb --root-owner-group -Zxz --build "$P" "/out/farpoint-host_$VER-1~${SUFFIX}_amd64.deb" >/dev/null
    ;;
rpm)
    export CXXFLAGS="$HARDEN"
    make -s -C "$W/tools" OUT="$W/build" "$W/build/farpoint-host"
    sh "$W/packaging/linux/stage.sh" "$W/pkg" "$VER" "$W/build/farpoint-host"
    rpmbuild -bb --quiet --define "_topdir $W/rpm" --define "fp_version $VER" --define "fp_stage $W/pkg" \
        "$W/packaging/rpm/farpoint-host.spec"
    cp "$W"/rpm/RPMS/x86_64/farpoint-host-*.rpm /out/
    ;;
*)
    echo "usage: $0 deb|rpm|client VERSION" >&2
    exit 2
    ;;
esac
