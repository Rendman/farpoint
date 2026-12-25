// Client remote USB: while a session is live, eligible USB devices on Farstation are attached to the
// workstation (common/farpoint_usb.h).
//
// Between attachments a device stays parked on usbip-host (exported, available), not given back to
// Farstation's own driver: a host reconnecting, or the user switching to another machine, takes it again
// without Farstation's desktop seeing a drive arrive and leave. When a session ends, the devices it had
// are listed in kParked and `farpoint-client --usb-handback` runs kHandbackS later: if no session has
// started by then, they go back to Farstation (so a stick for a firmware update works between sessions).
// A device Farstation is using (a partition of it mounted) is never forwarded.
//
// Which devices go: UsbForwarder::decide (generic: by interface class and what the input devices can do,
// plus vid:pid overrides in client.conf); farpoint-client --usb-list shows each device's verdict.
// Each goes fresh, as if just plugged in: unconfigured, reset, then configured by the workstation.
//
// usbip-host (Linux 6.12) keeps, per bus id, a pointer to the device it last bound; unplugging or a reset
// frees the device but not the pointer, and its "rebind" and its module unload both use it (two kernel
// oopses seen). The pointer is fresh while the device is bound to usbip-host (every bind sets it) and
// still valid just after unbinding while the device is present. So: never unload the module, never
// "del" (an entry deleted while bound turns "removed" and refuses the device for good); give a device
// back by unbind then, still present, rebind (the kernel drops the entry itself); a device found bound
// to usbip-host (a replug claimed by a leftover entry) is exported as it is, or given back if unwanted.
#pragma once

#include "../common/farpoint_usb.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/usbdevice_fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <thread>

namespace fp {

class UsbForwarder {
public:
    using Connect = std::function<std::unique_ptr<TlsConn>(std::string* why)>;
    using Log = std::function<void(const std::string& json)>;

    ~UsbForwarder() { stop(); }

    void start(Connect connect, Log log) {
        stop();
        connect_ = std::move(connect);
        log_ = std::move(log);
        stop_ = false;
        th_ = std::thread([this] { scan_loop(); });
    }

    // Detaches everything; the devices stay parked for the next session and go back to Farstation
    // kHandbackS later if none has started (blocks up to a few seconds).
    void stop() {
        bool was_running = !stop_;
        stop_ = true;
        if (th_.joinable()) th_.join();
        if (was_running) park_for_handover();
    }

    // `farpoint-client --usb-handback`: the devices a session left parked go back to Farstation, unless a
    // session is running again (it has taken them, or decides about them itself).
    static int handback() {
        if (std::system("systemctl list-units --state=active --plain --no-legend 'farpoint-client@*' 2>/dev/null | grep -q .") == 0) {
            std::printf("farpoint-usb: a session is running: parked devices stay with it\n");
            return 0;
        }
        std::set<std::string> parked = read_parked();
        for (const std::string& id : parked)
            if (release_device(id)) std::printf("farpoint-usb: %s given back to Farstation\n", id.c_str());
        unlink(kParked);
        return 0;
    }

private:
    struct Dev {
        std::thread th;
        std::atomic<bool> done{false};
        bool refused = false;          // the host said no: not again until it's replugged
        uint64_t retry_ns = 0;         // network trouble: try again after this
    };

    static constexpr const char* kDevices = "/sys/bus/usb/devices/";
    static constexpr const char* kStub = "/sys/bus/usb/drivers/usbip-host/";
    static constexpr const char* kParked = "/run/farpoint/usb-parked";   // bus ids a session left parked
    static constexpr int kHandbackS = 60;

    // Interface classes that keep a device on Farstation: hub, video (the webcam: its own stream),
    // audio/video, wireless (Bluetooth).
    static bool kept_class(int c) { return c == 0x09 || c == 0x0e || c == 0x10 || c == 0xe0; }

    struct InputKinds {
        bool keyboard = false, mouse = false, gamepad = false;
        bool unbound = false;   // a HID interface without its driver (yet): kinds unknown
    };

    // What a device's input devices are, from their capabilities: letter keys (KEY_A), mouse movement
    // (REL_X), gamepad or joystick buttons (BTN_SOUTH, BTN_TRIGGER) with an ABS_X axis.
    static InputKinds input_kinds(const std::string& base) {
        InputKinds k;
        // .../<busid>/<busid>:1.0/0003:VVVV:PPPP.NNNN/input/inputN/capabilities/{key,abs,rel}
        DIR* d = opendir(base.c_str());
        if (!d) return k;
        std::vector<std::string> ifaces;
        while (dirent* e = readdir(d)) if (std::strchr(e->d_name, ':')) ifaces.push_back(base + "/" + e->d_name);
        closedir(d);
        for (const std::string& itf : ifaces) {
            if (std::strtol(read_sysfs(itf + "/bInterfaceClass").c_str(), nullptr, 16) == 0x03 &&
                access((itf + "/driver").c_str(), F_OK) != 0)
                k.unbound = true;
            DIR* h = opendir(itf.c_str());
            if (!h) continue;
            std::vector<std::string> hids;
            while (dirent* e = readdir(h)) if (std::strlen(e->d_name) > 10 && e->d_name[4] == ':') hids.push_back(itf + "/" + e->d_name + "/input");
            closedir(h);
            for (const std::string& in : hids) {
                DIR* id = opendir(in.c_str());
                if (!id) continue;
                while (dirent* e = readdir(id)) {
                    if (std::strncmp(e->d_name, "input", 5) != 0) continue;
                    // capability bitmaps: hex words, most significant first, 64 bits each
                    auto bits = [&](const char* kind) {
                        std::istringstream is(read_sysfs(in + "/" + e->d_name + "/capabilities/" + kind));
                        std::vector<unsigned long long> words;
                        for (std::string w; is >> w;) words.push_back(std::strtoull(w.c_str(), nullptr, 16));
                        return words;
                    };
                    auto bit = [](const std::vector<unsigned long long>& words, unsigned b) {
                        size_t idx = b / 64;
                        return idx < words.size() && (words[words.size() - 1 - idx] >> (b % 64)) & 1;
                    };
                    std::vector<unsigned long long> key = bits("key"), abs = bits("abs"), rel = bits("rel");
                    if (bit(key, 30)) k.keyboard = true;                                        // KEY_A
                    if (bit(rel, 0x00)) k.mouse = true;                                         // REL_X
                    if ((bit(key, 0x130) || bit(key, 0x120)) && bit(abs, 0x00)) k.gamepad = true;   // BTN_SOUTH/TRIGGER + ABS_X
                }
                closedir(id);
            }
        }
        return k;
    }

    // Whether vid:pid is in the list in environment variable var (client.conf): "vid:pid" or "vid:*",
    // separated by spaces or commas.
    static bool listed(const char* var, const std::string& vid, const std::string& pid) {
        const char* v = std::getenv(var);
        if (!v) return false;
        std::string list = v;
        for (char& c : list) c = c == ',' ? ' ' : char(std::tolower(static_cast<unsigned char>(c)));
        std::istringstream is(list);
        for (std::string t; is >> t;)
            if (t == vid + ":" + pid || t == vid + ":*") return true;
        return false;
    }

public:
    struct Verdict {
        bool forward = false;
        bool settled = true;   // false: not decidable yet (unconfigured, or its HID driver not there yet)
        std::string why;
    };

    // Whether a device (bus id) goes to the workstation during a session, and why.
    //   FARPOINT_USB_KEEP / FARPOINT_USB_FORWARD (vid:pid lists) decide first.
    //   Hubs, cameras, Bluetooth stay. So do keyboards and mice (Farpoint's input path carries them) and
    //   audio devices (Farpoint's audio and microphone path), except game controllers: anything from Valve
    //   (a Steam Controller looks like a keyboard and mouse until Steam takes it), or a device with gamepad
    //   or joystick buttons and analogue axes but no letter keys and no mouse movement (gaming keyboards
    //   and mice declare joystick buttons too, for macros). HID-only devices built into their hub (its
    //   descriptor marks the port fixed: monitor, dock and KVM management interfaces) stay. Everything else
    //   goes: storage, smart-card readers, dongles, security keys, tablets, other HID devices.
    static Verdict decide(const std::string& id) {
        std::string base = kDevices + id;
        std::string vid = read_sysfs(base + "/idVendor"), pid = read_sysfs(base + "/idProduct");
        if (std::strtol(read_sysfs(base + "/bDeviceClass").c_str(), nullptr, 16) == 0x09) return {false, true, "hub"};
        bool any = false, hid = false, audio = false, other = false;
        int kept = -1;
        DIR* di = opendir(base.c_str());
        if (!di) return {false, false, "gone"};
        while (dirent* f = readdir(di)) {   // interfaces: <busid>:<config>.<n>
            std::string n = f->d_name;
            if (n.rfind(id + ":", 0) != 0) continue;
            any = true;
            int c = int(std::strtol(read_sysfs(base + "/" + n + "/bInterfaceClass").c_str(), nullptr, 16));
            if (c == 0x03) hid = true;
            else if (c == 0x01) audio = true;
            else if (kept_class(c)) kept = c;
            else other = true;
        }
        closedir(di);
        if (!any) return {false, false, "not configured"};
        if (listed("FARPOINT_USB_KEEP", vid, pid)) return {false, true, "FARPOINT_USB_KEEP"};
        if (std::string m = mounted_on_farstation(id); !m.empty()) return {false, true, "in use on Farstation (" + m + " mounted)"};
        if (listed("FARPOINT_USB_FORWARD", vid, pid)) return {true, true, "FARPOINT_USB_FORWARD"};
        if (kept == 0x0e || kept == 0x10) return {false, true, "camera (Farpoint's camera stream)"};
        if (kept == 0xe0) return {false, true, "wireless (Farstation's Bluetooth)"};
        if (kept >= 0) return {false, true, "hub"};
        InputKinds k = hid ? input_kinds(base) : InputKinds{};
        if (k.unbound) return {false, false, "HID driver not bound"};
        bool controller = vid == "28de" || (k.gamepad && !k.keyboard && !k.mouse);
        if (controller) return {true, true, "game controller"};
        if (audio) return {false, true, "audio (Farpoint's audio path)"};
        if (k.keyboard || k.mouse) return {false, true, "keyboard or mouse (Farpoint's input path)"};
        // Its hub declares it built in (a fixed port): a monitor's, dock's or KVM's management interface.
        if (hid && !other && read_sysfs(base + "/removable") == "fixed") return {false, true, "built into its hub (management)"};
        return {true, true, hid ? "HID device" : "USB device"};
    }

    // Every USB device on Farstation: bus id, vid:pid, name, verdict (farpoint-client --usb-list).
    static std::string list() {
        std::vector<std::string> ids;
        DIR* d = opendir(kDevices);
        if (!d) return "";
        while (dirent* e = readdir(d)) {
            std::string id = e->d_name;
            if (id.empty() || id[0] == '.' || id.find(':') != std::string::npos || id.rfind("usb", 0) == 0) continue;
            ids.push_back(id);
        }
        closedir(d);
        std::sort(ids.begin(), ids.end());
        std::string out;
        for (const std::string& id : ids) {
            std::string base = kDevices + id;
            Verdict v = bound_to_stub(id) ? Verdict{true, true, "forwarded now"} : decide(id);
            char line[256];
            std::snprintf(line, sizeof line, "%-12s %s:%s  %-8s %-34.34s %s\n", id.c_str(), read_sysfs(base + "/idVendor").c_str(),
                          read_sysfs(base + "/idProduct").c_str(), !v.settled ? "?" : v.forward ? "FORWARD" : "stay",
                          read_sysfs(base + "/product").c_str(), v.why.c_str());
            out += line;
        }
        return out;
    }

private:
    // Devices to forward: decided, and decided the same on the previous scan too (a just-plugged device's
    // drivers have had a second to show what it is).
    std::set<std::string> eligible_devices() {
        std::set<std::string> now;
        DIR* d = opendir(kDevices);
        if (!d) return now;
        while (dirent* e = readdir(d)) {
            std::string id = e->d_name;
            if (id.empty() || id[0] == '.' || id.find(':') != std::string::npos || id.rfind("usb", 0) == 0) continue;
            // Parked by the previous session (or by this one between attachments): still ours. (Bound to
            // usbip-host, its interfaces have no drivers, so decide() couldn't tell what it is.)
            bool parked;
            {
                std::lock_guard<std::mutex> l(parked_m_);
                parked = parked_.count(id) > 0;
            }
            if (parked && bound_to_stub(id)) { now.insert(id); continue; }
            Verdict v = decide(id);
            if (v.settled && v.forward) now.insert(id);
        }
        closedir(d);
        std::set<std::string> out;
        for (const std::string& id : now) if (last_eligible_.count(id)) out.insert(id);
        last_eligible_ = now;
        return out;
    }

    static bool present(const std::string& id) { return access((kDevices + id).c_str(), F_OK) == 0; }

    static std::string json_text(std::string s) {
        for (char& c : s) if (c == '"' || c == '\\' || c < 0x20) c = '_';
        return s;
    }

    void scan_loop() {
        std::system("/sbin/modprobe usbip-host >/dev/null 2>&1");
        {
            std::lock_guard<std::mutex> l(parked_m_);
            parked_ = read_parked();   // what the previous session left (still bound: re-exported as it is)
        }
        std::map<std::string, std::unique_ptr<Dev>> devs;
        while (!stop_) {
            uint64_t now = mono_ns();
            std::set<std::string> found = eligible_devices();
            for (auto it = devs.begin(); it != devs.end();) {   // finished workers; unplugged devices forgotten
                Dev& d = *it->second;
                if (d.done && d.th.joinable()) d.th.join();
                if (d.done && !present(it->first)) it = devs.erase(it);
                else ++it;
            }
            // Bound to usbip-host but not ours to export (a leftover entry claimed a replugged device): back.
            // (Parked devices are ours: eligible from the next scan.)
            std::set<std::string> parked;
            {
                std::lock_guard<std::mutex> l(parked_m_);
                parked = parked_;
            }
            for (const std::string& id : stub_bound())
                if (!found.count(id) && !devs.count(id) && !parked.count(id)) release(id);
            for (const std::string& id : found) {
                auto it = devs.find(id);
                if (it != devs.end() && (!it->second->done || it->second->refused || now < it->second->retry_ns)) continue;
                if (it != devs.end()) devs.erase(it);
                auto d = std::make_unique<Dev>();
                Dev* dp = d.get();
                d->th = std::thread([this, id, dp] { worker(id, *dp); });
                devs[id] = std::move(d);
            }
            for (int i = 0; i < 10 && !stop_; ++i) usleep(100000);   // a scan a second
        }
        for (auto& [id, d] : devs)
            if (d->th.joinable()) d->th.join();
    }

    void worker(const std::string& id, Dev& d) {
        std::string base = kDevices + id;
        std::string name = json_text(read_sysfs(base + "/product")), vid = read_sysfs(base + "/idVendor"),
                    pid = read_sysfs(base + "/idProduct");
        std::string what = attach(id, d);
        if (!what.empty())
            log_("{\"event\":\"usb\",\"busid\":\"" + id + "\",\"id\":\"" + vid + ":" + pid + "\",\"name\":\"" + name +
                 "\",\"attached\":false,\"what\":\"" + json_text(what) + "\"}");
        // Parked for the next attachment (a reconnect, the next session), unless the host refused it.
        if (!d.refused && present(id) && bound_to_stub(id)) {
            std::lock_guard<std::mutex> l(parked_m_);
            parked_.insert(id);
        } else {
            release(id);
        }
        d.done = true;
    }

    // Binds to usbip-host, connects, attaches, relays until the end. "" after a normal end, else why not.
    std::string attach(const std::string& id, Dev& d) {
        std::string base = kDevices + id;
        int busnum = std::atoi(read_sysfs(base + "/busnum").c_str()), devnum = std::atoi(read_sysfs(base + "/devnum").c_str());
        int speed = usb_speed_enum(read_sysfs(base + "/speed"));
        std::string vid = read_sysfs(base + "/idVendor"), pid = read_sysfs(base + "/idProduct");
        std::string name = read_sysfs(base + "/product");
        for (char& c : name) if (c == ' ' || c == '=' || c < 0x20) c = '_';
        // Take it from its driver (and from pcscd and the like) for usbip-host, unless usbip-host already has
        // it (a replugged device claimed by its leftover entry: exported as it is). Handed over fresh, as if
        // just plugged in: unconfigured, reset, and the workstation configures it. (Binding usbip-host in
        // place of the configured device would unconfigure and later reconfigure it, which some firmware
        // does not survive: a Steam Controller then sends no input until it is reset.)
        if (!bound_to_stub(id)) {
            write_sysfs(base + "/bConfigurationValue", "0");
            reset_device(busnum, devnum);
            write_sysfs(std::string(kStub) + "match_busid", "add " + id);
            if (access((base + "/driver").c_str(), F_OK) == 0) write_sysfs(base + "/driver/unbind", id);
            if (!write_sysfs(std::string(kStub) + "bind", id)) { d.retry_ns = mono_ns() + 10000000000ull; return "usbip-host would not take it"; }
        }
        for (int i = 0; i < 20 && access((base + "/usbip_sockfd").c_str(), F_OK) != 0; ++i) usleep(50000);
        busnum = std::atoi(read_sysfs(base + "/busnum").c_str());   // the same unless the reset re-enumerated it
        devnum = std::atoi(read_sysfs(base + "/devnum").c_str());
        int kfd, rfd;
        if (!loopback_pair(kfd, rfd)) { d.retry_ns = mono_ns() + 5000000000ull; return "loopback socket"; }
        bool given = write_sysfs(base + "/usbip_sockfd", std::to_string(kfd));
        close(kfd);   // the kernel holds its own reference
        if (!given) { close(rfd); d.retry_ns = mono_ns() + 10000000000ull; return "usbip-host refused the socket"; }
        std::string why;
        std::unique_ptr<TlsConn> conn = connect_(&why);
        if (!conn) { close(rfd); d.retry_ns = mono_ns() + 3000000000ull; return "connect: " + why; }
        char line[256];
        std::snprintf(line, sizeof line, "USB busid=%s devid=%u speed=%d id=%s:%s name=%s\n", id.c_str(),
                      unsigned(busnum) << 16 | unsigned(devnum), speed, vid.c_str(), pid.c_str(), name.c_str());
        conn->write_all(line);
        std::string reply;
        if (!conn->read_line(reply, 8000)) { close(rfd); d.retry_ns = mono_ns() + 3000000000ull; return "no answer from the host"; }
        Msg m = parse_msg(reply);
        if (m.type != "USB_OK") {
            close(rfd);
            d.refused = true;
            return "host: " + m.get("what", m.type);
        }
        log_("{\"event\":\"usb\",\"busid\":\"" + id + "\",\"id\":\"" + vid + ":" + pid + "\",\"name\":\"" + json_text(name) +
             "\",\"attached\":true,\"host_port\":" + std::to_string(m.num("port")) + "}");
        uint64_t up = 0, down = 0;
        relay(*conn, rfd, stop_, &up, &down);
        close(rfd);   // usbip-host sees the end and lets go
        conn->close();
        log_("{\"event\":\"usb\",\"busid\":\"" + id + "\",\"detached\":true,\"kb_to_host\":" + std::to_string(up / 1024) +
             ",\"kb_from_host\":" + std::to_string(down / 1024) + "}");
        d.retry_ns = mono_ns() + 3000000000ull;   // still plugged in and still live: attach again
        return "";
    }

    static bool bound_to_stub(const std::string& id) { return access((std::string(kStub) + id).c_str(), F_OK) == 0; }

    // Devices bound to usbip-host right now.
    static std::set<std::string> stub_bound() {
        std::set<std::string> out;
        DIR* d = opendir(kStub);
        if (!d) return out;
        while (dirent* e = readdir(d))
            if (std::isdigit(static_cast<unsigned char>(e->d_name[0])) && std::strchr(e->d_name, '-')) out.insert(e->d_name);
        closedir(d);
        return out;
    }

    static std::set<std::string> read_parked() {
        std::set<std::string> out;
        std::ifstream f(kParked);
        for (std::string id; f >> id;)
            if (!id.empty() && id.find_first_not_of("0123456789.-") == std::string::npos) out.insert(id);
        return out;
    }

    // Session end: the devices still parked on usbip-host are listed, and the handback scheduled. If it
    // can't be (no systemd), they go back now.
    void park_for_handover() {
        std::set<std::string> keep;
        {
            std::lock_guard<std::mutex> l(parked_m_);
            for (const std::string& id : parked_)
                if (bound_to_stub(id) && present(id)) keep.insert(id);
            parked_.clear();
        }
        if (keep.empty()) { unlink(kParked); return; }
        mkdir("/run/farpoint", 0755);
        {
            std::ofstream f(kParked, std::ios::trunc);
            for (const std::string& id : keep) f << id << "\n";
        }
        char exe[512] = {};
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        // One handback timer (a later session end replaces it), to the second (timers default to 1 min slack).
        std::system("systemctl stop farpoint-usb-handback.timer farpoint-usb-handback.service >/dev/null 2>&1");
        std::string cmd = "systemd-run --quiet --collect --unit=farpoint-usb-handback --timer-property=AccuracySec=1s --on-active=" +
                          std::to_string(kHandbackS) + " " + (n > 0 ? std::string(exe) : std::string("/usr/local/bin/farpoint-client")) +
                          " --usb-handback >/dev/null 2>&1";
        if (n > 0 && std::system(cmd.c_str()) == 0) {
            log_("{\"event\":\"usb\",\"parked\":" + std::to_string(keep.size()) + ",\"handback_s\":" + std::to_string(kHandbackS) + "}");
        } else {
            for (const std::string& id : keep) release(id);
            unlink(kParked);
            log_("{\"event\":\"usb\",\"given_back\":" + std::to_string(keep.size()) + ",\"why\":\"no handback timer\"}");
        }
    }

    // A partition (or the whole disk) of the device mounted on Farstation: its device name, or "".
    static std::string mounted_on_farstation(const std::string& id) {
        std::set<std::string> disks;   // sdX under this USB device
        DIR* d = opendir("/sys/block");
        if (!d) return "";
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n[0] == '.') continue;
            char real[1024] = {};
            ssize_t k = readlink(("/sys/block/" + n).c_str(), real, sizeof real - 1);
            if (k <= 0) continue;
            std::string path = real;
            if (path.find("/" + id + "/") != std::string::npos || path.find("/" + id + ":") != std::string::npos) disks.insert(n);
        }
        closedir(d);
        if (disks.empty()) return "";
        std::ifstream m("/proc/mounts");
        for (std::string dev, rest; m >> dev && std::getline(m, rest);)
            for (const std::string& disk : disks)
                if (dev.rfind("/dev/" + disk, 0) == 0) return dev;
        return "";
    }

    // A USB reset (USBDEVFS_RESET): the device starts over in the configuration it has.
    static bool reset_device(int busnum, int devnum) {
        char path[48];
        std::snprintf(path, sizeof path, "/dev/bus/usb/%03d/%03d", busnum, devnum);
        int fd = open(path, O_WRONLY | O_CLOEXEC);
        if (fd < 0) return false;
        bool ok = ioctl(fd, USBDEVFS_RESET, 0) == 0;
        close(fd);
        return ok;
    }

    // Back to Farstation's own driver: only a device usbip-host has (so its pointer is fresh): unbind, and
    // while it's still present, rebind (usbip-host attaches its own driver and drops the table entry), then
    // reset it, so it works for Farstation again after the workstation's configuring (see attach).
    static bool release_device(const std::string& id) {
        if (!bound_to_stub(id)) return false;
        write_sysfs(std::string(kStub) + "unbind", id);
        if (present(id)) {
            write_sysfs(std::string(kStub) + "rebind", id);
            std::string base = kDevices + id;
            reset_device(std::atoi(read_sysfs(base + "/busnum").c_str()), std::atoi(read_sysfs(base + "/devnum").c_str()));
        }
        return true;
    }
    void release(const std::string& id) {
        release_device(id);
        std::lock_guard<std::mutex> l(parked_m_);
        parked_.erase(id);
    }

    Connect connect_;
    Log log_;
    std::mutex parked_m_;
    std::set<std::string> parked_;     // devices parked on usbip-host for the next attachment (this or the next session)
    std::set<std::string> last_eligible_;   // eligible on the previous scan
    std::atomic<bool> stop_{true};
    std::thread th_;
};

}  // namespace fp
