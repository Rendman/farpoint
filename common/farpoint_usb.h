// Remote USB: devices on Farstation attached to the workstation with the kernels' USB/IP (usbip-host on
// Farstation, vhci-hcd on the workstation), each over its own paired TLS connection to farpoint-host.
//
// The kernels speak USB/IP on a socket handed to them through sysfs (usbip_sockfd on Farstation, the
// vhci "attach" file on the workstation). Plain USB/IP has neither authentication nor encryption, so
// each kernel gets one end of a loopback TCP pair and Farpoint relays the other end through TLS:
//
//   usbip-host <-> loopback <-> farpoint-client ==TLS== farpoint-host <-> loopback <-> vhci-hcd
//
// One connection per device. Its first line says what it carries:
//   USB busid=1-3.1.4.2 devid=<busnum << 16 | devnum> speed=<enum usb_device_speed> id=072f:b100 name=...
// answered by USB_OK port=N (attached) or USB_FAIL what=...; then the bytes are USB/IP's.
#pragma once

#include "farpoint_tls.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <string>

namespace fp {

// A connected loopback TCP pair: kernel_fd for the kernel, relay_fd for the relay. False on failure.
inline bool loopback_pair(int& kernel_fd, int& relay_fd) {
    kernel_fd = relay_fd = -1;
    int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls < 0) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof a;
    bool ok = bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && listen(ls, 1) == 0 &&
              getsockname(ls, reinterpret_cast<sockaddr*>(&a), &al) == 0;
    if (ok) {
        kernel_fd = socket(AF_INET, SOCK_STREAM, 0);   // no CLOEXEC needed: handed to the kernel at once
        ok = kernel_fd >= 0 && connect(kernel_fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
        if (ok) relay_fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
        ok = ok && relay_fd >= 0;
    }
    close(ls);
    if (!ok) {
        if (kernel_fd >= 0) close(kernel_fd);
        if (relay_fd >= 0) close(relay_fd);
        kernel_fd = relay_fd = -1;
        return false;
    }
    int one = 1;
    setsockopt(kernel_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(relay_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return true;
}

// Copies between the kernel's loopback socket and the TLS connection until either side closes or stop
// is set. Returns the bytes moved each way.
inline void relay(TlsConn& conn, int fd, const std::atomic<bool>& stop, uint64_t* to_net = nullptr,
                  uint64_t* from_net = nullptr) {
    char buf[65536];
    std::string pending = conn.take_buffered();   // what came after the first line
    auto write_fd = [&](const char* p, size_t n) {
        while (n) {
            ssize_t w = write(fd, p, n);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return false;
            p += w;
            n -= size_t(w);
        }
        return true;
    };
    if (!pending.empty() && !write_fd(pending.data(), pending.size())) return;
    while (!stop) {
        pollfd p[2] = {{fd, POLLIN, 0}, {conn.fd, POLLIN, 0}};
        if (poll(p, 2, 200) < 0 && errno != EINTR) return;
        if (p[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n <= 0) return;   // the kernel closed (device gone, detached)
            if (!conn.write_all(std::string(buf, size_t(n)), 5000)) return;
            if (to_net) *to_net += uint64_t(n);
        }
        // TLS may hold more than one wake-up's worth: read until it has nothing.
        for (;;) {
            ssize_t n = conn.read(buf, sizeof buf);
            if (n == -2) break;
            if (n <= 0) return;   // the other side closed
            if (!write_fd(buf, size_t(n))) return;
            if (from_net) *from_net += uint64_t(n);
        }
    }
}

// enum usb_device_speed from sysfs "speed" (Mb/s).
inline int usb_speed_enum(const std::string& mbps) {
    double v = std::atof(mbps.c_str());
    if (v <= 1.6) return 1;      // low
    if (v <= 12.1) return 2;     // full
    if (v <= 480.1) return 3;    // high
    if (v <= 5000.1) return 5;   // super
    return 6;                    // super plus
}

inline std::string read_sysfs(const std::string& path) {
    std::ifstream f(path);
    std::string s;
    std::getline(f, s);
    return s;
}

inline bool write_sysfs(const std::string& path, const std::string& value) {
    std::ofstream f(path);
    f << value;
    f.flush();
    return bool(f);
}

}  // namespace fp
