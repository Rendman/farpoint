// Host remote USB on Windows: Farstation's devices attached through usbip-win2 (github.com/vadimgrn/usbip-win2,
// BSD-2-Clause, Microsoft-signed drivers), one per connection, for the length of a session. The Windows
// counterpart of host/usb_attach.h (protocol: common/farpoint_usb.h).
//
// Linux hands vhci-hcd a socket already past USB/IP's import handshake. usbip-win2's driver instead connects
// to a USB/IP server itself and imports the device by bus id. So for each device the host plays a one-device
// USB/IP server on a loopback port:
//
//   usbip-win2 (kernel) <-> 127.0.0.1:P <-> farpoint-host ==TLS== farpoint-client <-> loopback <-> usbip-host
//
//   1. listen on 127.0.0.1:P and run `usbip.exe -t P attach -r 127.0.0.1 -b BUSID --once`
//   2. the driver connects and sends OP_REQ_IMPORT; the host answers OP_REP_IMPORT with what the client's
//      USB line says (bus id, devid = busnum << 16 | devnum, speed, vendor:product: the fields the driver uses)
//   3. USB_OK to the client, then both kernels' USB/IP traffic is relayed as on Linux
//   4. when either side ends: the loopback socket closes and `usbip.exe detach -p PORT` unplugs it
#pragma once

#include "../../common/farpoint_platform.h"
#include "../../common/farpoint_tls.h"

#include <shlobj.h>

#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fp {

// usbip-win2's command-line tool, or "" if it isn't installed.
inline std::string usbip_exe() {
    char base[MAX_PATH] = "C:\\Program Files";
    SHGetFolderPathA(nullptr, CSIDL_PROGRAM_FILES, nullptr, 0, base);
    std::string p = std::string(base) + "\\USBip\\usbip.exe";
    return GetFileAttributesA(p.c_str()) == INVALID_FILE_ATTRIBUTES ? "" : p;
}

// Runs a command line without a window, collecting its output; its exit code, or -1 (not started / timed out).
inline int run_capture(const std::string& cmdline, std::string* out, DWORD timeout_ms) {
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::vector<char> cl(cmdline.begin(), cmdline.end());
    cl.push_back(0);
    bool ok = CreateProcessA(nullptr, cl.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return -1; }
    std::thread reader([rd, out] {
        char buf[512];
        DWORD n;
        while (ReadFile(rd, buf, sizeof buf, &n, nullptr) && n) if (out) out->append(buf, n);
    });
    DWORD w = WaitForSingleObject(pi.hProcess, timeout_ms);
    DWORD code = 0;
    if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    else GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    reader.join();   // (the pipe ends with the process)
    CloseHandle(rd);
    return w == WAIT_OBJECT_0 ? int(code) : -1;
}

// Copies between a loopback socket and the TLS connection until either side closes or stop is set.
// tick(), if given, runs about once a second (throughput logging).
inline void relay_win(TlsConn& conn, SOCKET s, const std::atomic<bool>& stop, uint64_t* to_net, uint64_t* from_net,
                      const std::function<void()>& tick = {}) {
    uint64_t next_tick = mono_ns() + 1000000000ull;
    char buf[65536];
    auto send_all = [&](const char* p, size_t n) {
        while (n) {
            int w = ::send(s, p, int(std::min<size_t>(n, 1 << 20)), 0);
            if (w <= 0) {
                if (WSAGetLastError() == WSAEWOULDBLOCK) { wait_socket(int(s), true, 1000); continue; }
                return false;
            }
            p += w;
            n -= size_t(w);
        }
        return true;
    };
    std::string pending = conn.take_buffered();
    if (!pending.empty() && !send_all(pending.data(), pending.size())) return;
    while (!stop) {
        if (tick && mono_ns() >= next_tick) { next_tick += 1000000000ull; tick(); }
        WSAPOLLFD p[2] = {{s, POLLRDNORM, 0}, {SOCKET(conn.fd), POLLRDNORM, 0}};
        if (WSAPoll(p, 2, 200) < 0) return;
        if (p[0].revents & (POLLRDNORM | POLLHUP | POLLERR)) {
            int n = ::recv(s, buf, sizeof buf, 0);
            if (n <= 0 && !(n < 0 && WSAGetLastError() == WSAEWOULDBLOCK)) return;   // the driver closed (detached)
            if (n > 0) {
                if (!conn.write_all(std::string(buf, size_t(n)), 5000)) return;
                if (to_net) *to_net += uint64_t(n);
            }
        }
        for (;;) {   // TLS may hold more than one wake-up's worth
            long long n = conn.read(buf, sizeof buf);
            if (n == -2) break;
            if (n <= 0) return;   // the client closed
            if (!send_all(buf, size_t(n))) return;
            if (from_net) *from_net += uint64_t(n);
        }
    }
}

namespace usbip_wire {   // USB/IP's import handshake (big-endian on the wire)
constexpr uint16_t kVersion = 0x0111, kReqImport = 0x8003, kRepImport = 0x0003;
#pragma pack(push, 1)
struct OpCommon { uint16_t version, code; uint32_t status; };
struct UsbDevice {
    char path[256], busid[32];
    uint32_t busnum, devnum, speed;
    uint16_t idVendor, idProduct, bcdDevice;
    uint8_t bDeviceClass, bDeviceSubClass, bDeviceProtocol, bConfigurationValue, bNumConfigurations, bNumInterfaces;
};
#pragma pack(pop)
static_assert(sizeof(UsbDevice) == 312, "usbip_usb_device");
inline bool recv_all(SOCKET s, void* p, size_t n, int timeout_ms) {
    char* c = static_cast<char*>(p);
    while (n) {
        if (wait_socket(int(s), false, timeout_ms) <= 0) return false;
        int r = ::recv(s, c, int(n), 0);
        if (r <= 0) return false;
        c += r;
        n -= size_t(r);
    }
    return true;
}
}  // namespace usbip_wire

class UsbHostWin {
public:
    using Log = std::function<void(const std::string& json)>;
    explicit UsbHostWin(Log log) : log_(std::move(log)) {}
    ~UsbHostWin() { stop_all(); }

    // A device connection (its USB line already read): attached and relayed in a thread of its own (the
    // attach takes a moment; the client waits up to 8 s for the answer).
    void add(std::unique_ptr<TlsConn> conn, const Msg& m) {
        reap();
        auto a = std::make_unique<Att>();
        a->conn = std::move(conn);
        a->busid = m.get("busid");
        a->id = m.get("id");
        a->name = m.get("name");
        for (std::string* s : {&a->busid, &a->id, &a->name}) for (char& c : *s) if (c == '"' || c == '\\') c = '_';
        a->devid = m.num("devid", -1);
        a->speed = m.num("speed", 0);
        Att* ap = a.get();
        a->th = std::thread([this, ap] { run(*ap); ap->done = true; });
        std::lock_guard<std::mutex> l(m_);
        atts_.push_back(std::move(a));
    }

    // End of the session: every device detached.
    void stop_all() {
        stop_ = true;
        std::vector<std::unique_ptr<Att>> all;
        {
            std::lock_guard<std::mutex> l(m_);
            all.swap(atts_);
        }
        for (auto& a : all) if (a->th.joinable()) a->th.join();
        stop_ = false;
    }

private:
    struct Att {
        std::unique_ptr<TlsConn> conn;
        std::string busid, id, name;
        long long devid = -1, speed = 0;
        std::thread th;
        std::atomic<bool> done{false};
    };

    void fail(Att& a, const std::string& what, const std::string& detail) {
        a.conn->write_all("USB_FAIL what=" + what + "\n");
        log_("{\"event\":\"usb\",\"busid\":\"" + a.busid + "\",\"id\":\"" + a.id + "\",\"attached\":false,\"what\":\"" +
             what + (detail.empty() ? "" : ": " + detail) + "\"}");
    }

    void run(Att& a) {
        using namespace usbip_wire;
        if (a.devid < 0 || a.devid > 0xffffffffLL || a.speed < 1 || a.speed > 6 || a.busid.empty() || a.busid.size() >= 32) {
            fail(a, "bad_request", "");
            return;
        }
        std::string exe = usbip_exe();
        if (exe.empty()) { fail(a, "usbip-win2_not_installed", ""); return; }
        // 1. a one-device USB/IP server on a loopback port, and the attach
        SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int al = sizeof addr;
        if (ls == INVALID_SOCKET || ::bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || ::listen(ls, 1) != 0 ||
            getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &al) != 0) {
            if (ls != INVALID_SOCKET) closesocket(ls);
            fail(a, "loopback_socket", "");
            return;
        }
        unsigned port = ntohs(addr.sin_port);
        std::string att_out;
        std::atomic<int> att_code{-2};
        std::thread attach([&] {
            att_code = run_capture("\"" + exe + "\" -t " + std::to_string(port) + " attach -r 127.0.0.1 -b " + a.busid + " --once",
                                   &att_out, 15000);
        });
        // 2. the driver's import request, answered from the client's description
        SOCKET s = INVALID_SOCKET;
        if (wait_socket(int(ls), false, 7000) > 0) s = ::accept(ls, nullptr, nullptr);
        closesocket(ls);
        bool ok = s != INVALID_SOCKET;
        OpCommon req{};
        char busid[32] = {};
        if (ok) ok = recv_all(s, &req, sizeof req, 3000) && ntohs(req.code) == kReqImport && recv_all(s, busid, sizeof busid, 3000);
        busid[31] = 0;
        if (ok && a.busid != busid) ok = false;
        if (ok) {
            unsigned vid = 0, pid = 0;
            std::sscanf(a.id.c_str(), "%x:%x", &vid, &pid);
            struct { OpCommon h; UsbDevice d; } rep{};
            rep.h.version = req.version;   // (the version it spoke)
            rep.h.code = htons(kRepImport);
            rep.h.status = 0;
            std::snprintf(rep.d.path, sizeof rep.d.path, "farstation/%s", a.busid.c_str());
            std::memcpy(rep.d.busid, a.busid.data(), a.busid.size());
            rep.d.busnum = htonl(uint32_t(a.devid) >> 16);
            rep.d.devnum = htonl(uint32_t(a.devid) & 0xffff);
            rep.d.speed = htonl(uint32_t(a.speed));
            rep.d.idVendor = htons(uint16_t(vid));
            rep.d.idProduct = htons(uint16_t(pid));
            rep.d.bNumConfigurations = 1;
            ok = ::send(s, reinterpret_cast<const char*>(&rep), sizeof rep, 0) == int(sizeof rep);
        }
        if (!ok) {
            if (s != INVALID_SOCKET) closesocket(s);
            attach.join();
            fail(a, "attach_failed", att_out.substr(0, att_out.find_first_of("\r\n")));
            return;
        }
        // 3. live: the client relays once it has USB_OK
        int nb = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nb), sizeof nb);
        a.conn->write_all("USB_OK port=0\n");
        std::atomic<bool> relay_done{false};
        uint64_t up = 0, down = 0;
        // Throughput while data moves: every 5 s, MB/s each way (to_farstation: what the driver sends,
        // commands and writes; from_farstation: reads).
        uint64_t last_up = 0, last_down = 0, last_ns = mono_ns();
        auto tick = [&] {
            uint64_t now = mono_ns();
            if (now - last_ns < 5000000000ull) return;
            double sec = double(now - last_ns) / 1e9;
            if (double(up - last_up + down - last_down) / sec > 50000) {   // (not a device's idle chatter)
                char line[256];
                std::snprintf(line, sizeof line,
                              "{\"event\":\"usb_rate\",\"busid\":\"%s\",\"mb_s_from_farstation\":%.2f,\"mb_s_to_farstation\":%.2f}",
                              a.busid.c_str(), double(down - last_down) / 1e6 / sec, double(up - last_up) / 1e6 / sec);
                log_(line);
            }
            last_up = up; last_down = down; last_ns = now;
        };
        std::thread relay([&] { relay_win(*a.conn, s, stop_, &up, &down, tick); relay_done = true; });
        attach.join();   // (returns once the driver has the device)
        int hub_port = 0;
        size_t at = att_out.find("port ");
        if (at != std::string::npos) hub_port = std::atoi(att_out.c_str() + at + 5);
        log_("{\"event\":\"usb\",\"busid\":\"" + a.busid + "\",\"id\":\"" + a.id + "\",\"name\":\"" + a.name +
             "\",\"attached\":" + (att_code == 0 ? "true" : "false") + ",\"port\":" + std::to_string(hub_port) + "}");
        relay.join();
        // 4. unplugged on this side
        closesocket(s);
        a.conn->close();
        if (hub_port > 0) run_capture("\"" + exe + "\" detach -p " + std::to_string(hub_port), nullptr, 5000);
        log_("{\"event\":\"usb\",\"busid\":\"" + a.busid + "\",\"detached\":true,\"port\":" + std::to_string(hub_port) +
             ",\"kb_to_farstation\":" + std::to_string(up / 1024) + ",\"kb_from_farstation\":" + std::to_string(down / 1024) + "}");
    }

    void reap() {
        std::lock_guard<std::mutex> l(m_);
        for (auto it = atts_.begin(); it != atts_.end();) {
            if ((*it)->done) {
                if ((*it)->th.joinable()) (*it)->th.join();
                it = atts_.erase(it);
            } else {
                ++it;
            }
        }
    }

    Log log_;
    std::mutex m_;
    std::vector<std::unique_ptr<Att>> atts_;
    std::atomic<bool> stop_{false};
};

}  // namespace fp
