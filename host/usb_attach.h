// Host remote USB: Farstation's devices on virtual USB ports (vhci-hcd), one per connection, for the
// length of a session (common/farpoint_usb.h).
#pragma once

#include "../common/farpoint_usb.h"

#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace fp {

class UsbHost {
public:
    using Log = std::function<void(const std::string& json)>;
    explicit UsbHost(Log log) : log_(std::move(log)) {}
    ~UsbHost() { stop_all(); }

    // A device connection (its USB line already read): attach it, answer, relay in a thread.
    void add(std::unique_ptr<TlsConn> conn, const Msg& m) {
        reap();
        long long devid = m.num("devid", -1), speed = m.num("speed", 0);
        std::string busid = m.get("busid"), id = m.get("id"), name = m.get("name");
        for (std::string* s : {&busid, &id, &name}) for (char& c : *s) if (c == '"' || c == '\\') c = '_';
        if (devid < 0 || devid > 0xffffffffLL || speed < 1 || speed > 6) {
            conn->write_all("USB_FAIL what=bad_request\n");
            return;
        }
        auto a = std::make_unique<Att>();
        int kfd = -1;
        std::string why;
        {
            std::lock_guard<std::mutex> l(attach_m());   // one port pick + attach at a time (all sessions)
            a->port = free_port(speed >= 5, &why);
            if (a->port >= 0 && !loopback_pair(kfd, a->fd)) { a->port = -1; why = "loopback socket"; }
            if (a->port >= 0) {
                char cmd[64];
                std::snprintf(cmd, sizeof cmd, "%d %d %lld %lld", a->port, kfd, devid, speed);
                if (!write_sysfs(kVhci + std::string("attach"), cmd)) { why = std::string("vhci attach: ") + std::strerror(errno); a->port = -1; }
                close(kfd);   // the kernel holds its own reference
            }
        }
        if (a->port < 0) {
            if (a->fd >= 0) close(a->fd);
            conn->write_all("USB_FAIL what=" + why.substr(0, why.find(' ')) + "\n");
            log_("{\"event\":\"usb\",\"busid\":\"" + busid + "\",\"id\":\"" + id + "\",\"attached\":false,\"what\":\"" + why + "\"}");
            return;
        }
        conn->write_all("USB_OK port=" + std::to_string(a->port) + "\n");
        log_("{\"event\":\"usb\",\"busid\":\"" + busid + "\",\"id\":\"" + id + "\",\"name\":\"" + name +
             "\",\"attached\":true,\"port\":" + std::to_string(a->port) + "}");
        a->conn = std::move(conn);
        Att* ap = a.get();
        a->th = std::thread([this, ap, busid] {
            uint64_t up = 0, down = 0;
            relay(*ap->conn, ap->fd, stop_, &up, &down);
            close(ap->fd);   // vhci sees the end
            ap->fd = -1;
            ap->conn->close();
            {
                std::lock_guard<std::mutex> l(attach_m());
                if (port_in_use(ap->port)) write_sysfs(kVhci + std::string("detach"), std::to_string(ap->port));
            }
            log_("{\"event\":\"usb\",\"busid\":\"" + busid + "\",\"detached\":true,\"port\":" + std::to_string(ap->port) +
                 ",\"kb_to_farstation\":" + std::to_string(up / 1024) + ",\"kb_from_farstation\":" + std::to_string(down / 1024) + "}");
            ap->done = true;
        });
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
        for (auto& a : all)
            if (a->th.joinable()) a->th.join();
        stop_ = false;
    }

    size_t attached() {
        reap();
        std::lock_guard<std::mutex> l(m_);
        return atts_.size();
    }

    static void load_driver() {
        if (access((kVhci + std::string("attach")).c_str(), F_OK) != 0 &&
            std::system("/usr/bin/modprobe vhci-hcd >/dev/null 2>&1") != 0) {}   // the attach below reports it
    }

private:
    struct Att {
        std::unique_ptr<TlsConn> conn;
        int fd = -1, port = -1;
        std::thread th;
        std::atomic<bool> done{false};
    };
    static constexpr const char* kVhci = "/sys/devices/platform/vhci_hcd.0/";

    static std::mutex& attach_m() {
        static std::mutex m;
        return m;
    }

    // vhci status lines: "hs  0000 004 000 00000000 000000 0-0" (hub, port, status 4 = free, ...).
    static int free_port(bool superspeed, std::string* why) {
        load_driver();
        std::ifstream f(kVhci + std::string("status"));
        if (!f) { *why = "vhci-hcd not loaded"; return -1; }
        std::string line;
        while (std::getline(f, line)) {
            std::istringstream is(line);
            std::string hub;
            int port = -1, sta = -1;
            if (!(is >> hub >> port >> sta)) continue;
            if (hub == (superspeed ? "ss" : "hs") && sta == 4) return port;
        }
        *why = "no free virtual USB port";
        return -1;
    }

    static bool port_in_use(int port) {
        std::ifstream f(kVhci + std::string("status"));
        std::string line;
        while (std::getline(f, line)) {
            std::istringstream is(line);
            std::string hub;
            int p = -1, sta = -1;
            if (is >> hub >> p >> sta && p == port) return sta != 4;
        }
        return false;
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
