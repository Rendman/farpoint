// farpoint-host for Windows: the Farpoint host service, first port (protocol: common/farpoint_proto.h).
//
// Speaks the same protocol as the Linux host, so Farstation pairs and connects to it unchanged:
// TLS control connection with pairing (common/farpoint_tls.h), discovery, one H.264 stream per monitor
// over UDP (AES-128-GCM if the client asks), Opus audio, keyboard and mouse.
//
// What differs from the Linux host:
//   * monitors: virtual monitors from farpoint-idd (driver/windows, an IddCx driver), one per client
//     monitor with its identity and mode; while a session runs only they are on the desktop. Between
//     sessions they stay (--keep-monitors auto: while no real monitor is connected), so a headless PC
//     always has a display. A session lost without a goodbye lingers --linger S seconds (default 60):
//     the same client reconnecting resumes on the same monitors and audio. Without the driver: Windows'
//     own displays through DXGI Desktop Duplication (client monitor i shows display i, Farstation scales).
//   * frame path: the driver's shared D3D11 textures, encoded on the GPU by NVENC / AMF without leaving it;
//     otherwise read back to memory, swscale, then an FFmpeg encoder (Quick Sync, Media Foundation, x264).
//   * input: SendInput (evdev key codes mapped to scan codes), following the input desktop (sign-in
//     screen, UAC prompts).
//   * audio: WASAPI loopback of the default output device, whatever plays on it: normally the Farstation
//     speakers (farpoint-audio or Virtual Audio Cable, host/win/audio_win.h); real speakers are muted during
//     a session. Microphone: Farstation's, into the Farstation microphone.
//   * runs as a service (FarpointHost, LocalSystem) that starts the host in the console session.
//   * remote USB: Farstation's devices through usbip-win2 (host/win/usb_win.h), which must be installed.
//   * webcam: a Windows 11 virtual camera (camera/windows, farpoint_cam.dll) fed by Farstation's camera.
//   * not yet: microphone.
//
//   farpoint-host.exe [--port N] [--listen ADDR] [--bitrate MBPS] [--encoder auto|NAME] [--x264-preset P]
//                     [--threads N] [--state DIR] [--log FILE] [--log-dir DIR] [--log-days N] [--dump DIR] [--keep-monitors auto|always|never]
//                     [--linger S]
//   farpoint-host.exe --pair-code | --new-pair-code | --clients | --unpair NAME|KEY   [--state DIR]
//   farpoint-host.exe --install-service [host options] | --uninstall-service
//   farpoint-host.exe --install-driver INF | --remove-driver | --driver-info
// --encoder NAME: an FFmpeg encoder (h264_nvenc, h264_amf, h264_qsv, h264_mf, libx264); auto tries the
// hardware ones first. --dump DIR (debugging): each stream's H.264 as sent and every 5th captured
// picture (PPM). State (identity, pairing code, paired clients, monitor layout): %ProgramData%\Farpoint.
#ifndef _WIN32
#error "farpoint_host_win.cpp is the Windows host; Linux builds host/farpoint_host.cpp"
#endif

#include "../../common/farpoint_platform.h"
#include "../../common/farpoint_log.h"
#include "../../common/farpoint_proto.h"
#include "../../common/farpoint_tls.h"
#include "idd_client.h"
#include "phase_lock.h"
#include "service.h"
#include "usb_win.h"
#include "cam_win.h"
#include "audio_win.h"

#include <audioclient.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <endpointvolume.h>
#include <dxgi1_2.h>
#include <iphlpapi.h>
#include <mmdeviceapi.h>
#include <avrt.h>
#include <timeapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <opus/opus.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

std::atomic<bool> g_stop{false};
const int64_t g_qpf = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
std::atomic<int64_t> g_input_qpc{0};
bool g_mouse_nocoalesce = false;       // --mouse-nocoalesce
std::unique_ptr<fp::MicOut> g_mic;     // the Farstation microphone (farpoint-audio or Virtual Audio Cable; host lifetime)   // an isolated input waiting for its first picture (QPC), 0: none

void logj(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
void logj(const char* fmt, ...) {
    char small[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (size_t(n) < sizeof small) { fp::host_log().line(std::string(small, size_t(n))); return; }
    std::string big(size_t(n) + 1, '\0');
    va_start(ap, fmt);
    std::vsnprintf(big.data(), big.size(), fmt, ap);
    va_end(ap);
    big.resize(size_t(n));
    fp::host_log().line(big);
}

double ms_between(uint64_t a, uint64_t b) { return (double(b) - double(a)) / 1e6; }

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))];
}

std::string hr_hex(HRESULT hr) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%08lx", static_cast<unsigned long>(hr));
    return b;
}

// ---------------------------------------------------------------- input (SendInput)

// evdev key code (linux/input-event-codes.h) -> PC scan code set 1; false if not mapped.
bool evdev_to_scan(int code, WORD& scan, bool& extended) {
    extended = false;
    if (code >= 1 && code <= 88) { scan = WORD(code); return code != 84; }   // the same numbers, ESC to F12
    struct M { int code; WORD scan; bool ext; };
    static const M map[] = {
        {96, 0x1C, true},  {97, 0x1D, true},  {98, 0x35, true},  {99, 0x37, true},     // KPENTER RCTRL KPSLASH SYSRQ
        {100, 0x38, true}, {102, 0x47, true}, {103, 0x48, true}, {104, 0x49, true},    // RALT HOME UP PGUP
        {105, 0x4B, true}, {106, 0x4D, true}, {107, 0x4F, true}, {108, 0x50, true},    // LEFT RIGHT END DOWN
        {109, 0x51, true}, {110, 0x52, true}, {111, 0x53, true}, {113, 0x20, true},    // PGDN INS DEL MUTE
        {114, 0x2E, true}, {115, 0x30, true}, {117, 0x59, false}, {121, 0x7E, false},  // VOLDN VOLUP KPEQUAL KPCOMMA
        {124, 0x7D, false}, {125, 0x5B, true}, {126, 0x5C, true}, {127, 0x5D, true},   // YEN LMETA RMETA COMPOSE
        {163, 0x19, true}, {164, 0x22, true}, {165, 0x10, true}, {166, 0x24, true},    // NEXT PLAY PREV STOP
        {89, 0x73, false}, {92, 0x79, false}, {94, 0x7B, false}, {93, 0x70, false},    // RO HENKAN MUHENKAN KATAKANA
        {183, 0x64, false}, {184, 0x65, false}, {185, 0x66, false}, {186, 0x67, false},   // F13..F16
        {187, 0x68, false}, {188, 0x69, false}, {189, 0x6A, false}, {190, 0x6B, false},   // F17..F20
        {191, 0x6C, false}, {192, 0x6D, false}, {193, 0x6E, false}, {194, 0x76, false},   // F21..F24
    };
    for (const M& m : map)
        if (m.code == code) { scan = m.scan; extended = m.ext; return true; }
    return false;
}

// Puts the calling thread on the desktop that has the input: the user's, or the secure desktop (sign-in
// screen, UAC prompts, Ctrl+Alt+Del), where only a SYSTEM process in the session can follow. Returns its
// name ("Default", "Winlogon"), or "" if it can't be opened.
std::string follow_input_desktop() {
    thread_local HDESK cur = nullptr;
    thread_local std::string cur_name;
    HDESK in = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!in) return "";
    char name[64] = "";
    GetUserObjectInformationA(in, UOI_NAME, name, sizeof name, nullptr);
    if (cur && cur_name == name) { CloseDesktop(in); return cur_name; }
    if (!SetThreadDesktop(in)) { CloseDesktop(in); return ""; }
    if (cur) CloseDesktop(cur);
    cur = in;
    cur_name = name;
    return cur_name;
}

// The screensaver runs: Windows calls that "busy" too, and the phase lock moved the grid for it as for a
// game, rescues and undos about once an hour while nobody watched (a test PC, 2026-12-22 and 23).
inline bool screensaver_running() {
    BOOL on = FALSE;
    if (SystemParametersInfoW(SPI_GETSCREENSAVERRUNNING, 0, &on, 0) && on) return true;
    HDESK in = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);   // (a locking screensaver has its own desktop)
    if (!in) return false;
    char name[64] = "";
    GetUserObjectInformationA(in, UOI_NAME, name, sizeof name, nullptr);
    CloseDesktop(in);
    return std::strcmp(name, "Screen-saver") == 0;
}

// A fullscreen game or presentation in front (the session's console user): no mode changes now.
inline bool fullscreen_busy() {
    if (screensaver_running()) return false;
    QUERY_USER_NOTIFICATION_STATE s{};
    if (FAILED(SHQueryUserNotificationState(&s))) return false;
    return s == QUNS_BUSY || s == QUNS_RUNNING_D3D_FULL_SCREEN || s == QUNS_PRESENTATION_MODE;
}

// Windows hides the pointer while no mouse is connected, and SendInput is no mouse: on a PC whose only
// mouse is at Farstation (kept there, not forwarded), the session has an invisible pointer that still
// moves and clicks (a test PC, 2026-12-07). Mouse Keys on makes Windows draw it without a mouse (as Parsec
// documents for headless PCs). So during a session without a real mouse the host turns Mouse Keys on for
// the console session only (not saved to anyone's settings; signing in reloads the user's, hence the
// repeated check) and back off at the session's end. The user's own Mouse Keys stays as it is.
// Side effect while on: with Num Lock off the number pad moves the pointer.
// Switched on mid-game (the host restarted under a running Fallout 76) Windows drew its pointer over the
// game for good, Alt+Tab or not; on before the game started, the game hid it (2026-12-12). Holding Mouse
// Keys off during a fullscreen game instead left no pointer at all on the session's other monitor, so it
// stays on. A host restart under a running game (an update) switched it off and on again and drew the
// pointer over the game too (2026-12-18): so a stopping host leaves its Mouse Keys on and notes that in
// <state>\mousekeys (with the setting to go back to), the next start takes it over without switching it,
// and if no session comes within kMouseKeysAdoptNs of that start it goes off as usual (left_on_pointer).
// Leaving a session (Ctrl+Alt+Shift+Esc, to Farstation's desktop and back a minute later) under a running
// game did the same (2026-12-19): so a session's end leaves it on that way too, and it goes off only once
// no session has come for kMouseKeysAdoptNs and no fullscreen game runs (then nothing can draw over one).
constexpr uint64_t kMouseKeysAdoptNs = 60000000000ull;
std::string mousekeys_path(const std::string& state_dir) { return state_dir + "\\mousekeys"; }

class PointerKeeper {
public:
    explicit PointerKeeper(std::string state_dir = "") : state_dir_(std::move(state_dir)) {}
    ~PointerKeeper() { if (g_stop) leave("host stopping"); else restore("shutdown"); }
    void check() {   // the session loop, about once a second
        bool mouse = real_mouse_present();
        MOUSEKEYS mk{};
        mk.cbSize = sizeof mk;
        if (!SystemParametersInfoW(SPI_GETMOUSEKEYS, sizeof mk, &mk, 0)) return;
        bool on = mk.dwFlags & MKF_MOUSEKEYSON;
        if (!ours_ && on && adopt(mk)) {}   // left on by the host's last run: ours now, unswitched
        if (mouse) { restore("mouse connected"); return; }
        if (on) return;   // the user's, or ours still on
        saved_ = mk;
        mk.dwFlags |= MKF_MOUSEKEYSON | MKF_AVAILABLE;
        if (!SystemParametersInfoW(SPI_SETMOUSEKEYS, sizeof mk, &mk, 0)) {
            if (!warned_) logj("{\"event\":\"warning\",\"what\":\"pointer: Mouse Keys refused (error %lu)\"}", GetLastError());
            warned_ = true;
            return;
        }
        if (!ours_) logj("{\"event\":\"pointer\",\"what\":\"no mouse connected: Mouse Keys on so Windows shows the pointer\"}");
        ours_ = true;
    }
    // The host stops (maybe to restart under a running game) or the session ends (maybe to come back to
    // one): Mouse Keys stays on, noted for the next session (see restore_left_on for when it goes off).
    void leave(const char* why) {
        if (!ours_) return;
        ours_ = false;
        if (state_dir_.empty() || !fp::write_file(mousekeys_path(state_dir_), std::to_string(saved_.dwFlags) + "\n", 0600)) {
            restore_now(why);
            return;
        }
        logj("{\"event\":\"pointer\",\"what\":\"Mouse Keys left on (%s; the next session takes it over)\"}", why);
    }
    void restore(const char* why) {
        if (!ours_) return;
        ours_ = false;
        restore_now(why);
    }

private:
    bool adopt(const MOUSEKEYS& mk) {
        if (state_dir_.empty()) return false;
        std::string text = fp::read_file(mousekeys_path(state_dir_));
        if (text.empty()) return false;
        DeleteFileA(mousekeys_path(state_dir_).c_str());
        saved_ = mk;
        saved_.dwFlags = DWORD(std::strtoul(text.c_str(), nullptr, 10));
        ours_ = true;
        logj("{\"event\":\"pointer\",\"what\":\"Mouse Keys taken over from the host's last run\"}");
        return true;
    }
    void restore_now(const char* why) {
        DeleteFileA(mousekeys_path(state_dir_).c_str());
        MOUSEKEYS mk{};
        mk.cbSize = sizeof mk;
        if (SystemParametersInfoW(SPI_GETMOUSEKEYS, sizeof mk, &mk, 0) && !(mk.dwFlags & MKF_MOUSEKEYSON)) return;
        MOUSEKEYS back = saved_;
        back.dwFlags &= ~DWORD(MKF_MOUSEKEYSON);
        SystemParametersInfoW(SPI_SETMOUSEKEYS, sizeof back, &back, 0);
        logj("{\"event\":\"pointer\",\"what\":\"Mouse Keys off again (%s)\"}", why);
    }

public:
    // Left on by a session or the host's last run, and no session came since: off, unless a fullscreen
    // game runs (switching it under one draws the pointer over the game; the next check tries again).
    static void restore_left_on(const std::string& state_dir) {
        std::string text = fp::read_file(mousekeys_path(state_dir));
        if (text.empty()) return;
        PointerKeeper k(state_dir);
        MOUSEKEYS mk{};
        mk.cbSize = sizeof mk;
        if (!SystemParametersInfoW(SPI_GETMOUSEKEYS, sizeof mk, &mk, 0)) return;
        k.saved_ = mk;
        k.saved_.dwFlags = DWORD(std::strtoul(text.c_str(), nullptr, 10));
        if (fullscreen_busy()) return;
        k.restore_now("no session for a minute");
    }

private:
    std::string state_dir_;
    // A mouse Windows counts: any raw-input mouse but Remote Desktop's stand-in, which is always there.
    static bool real_mouse_present() {
        UINT n = 0;
        if (GetRawInputDeviceList(nullptr, &n, sizeof(RAWINPUTDEVICELIST)) != 0 || n == 0) return false;
        std::vector<RAWINPUTDEVICELIST> list(n);
        UINT got = GetRawInputDeviceList(list.data(), &n, sizeof(RAWINPUTDEVICELIST));
        if (got == UINT(-1)) return true;   // can't tell: leave Windows alone
        for (UINT i = 0; i < got; ++i) {
            if (list[i].dwType != RIM_TYPEMOUSE) continue;
            wchar_t name[512];
            UINT len = 512;
            if (GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, name, &len) == UINT(-1)) return true;
            if (!std::wcsstr(_wcsupr(name), L"RDP_MOU")) return true;
        }
        return false;
    }
    MOUSEKEYS saved_{};
    bool ours_ = false;
    bool warned_ = false;
};

class Input {
public:
    ~Input() { release_all("shutdown"); }
    // Called often from the session loop: input goes to whichever desktop has it now.
    void follow_desktop() {
        std::string d = follow_input_desktop();
        if (!d.empty() && d != desktop_) {
            logj("{\"event\":\"desktop\",\"name\":\"%s\"}", d.c_str());
            desktop_ = d;
            warned_ = false;
        }
    }
    // Input timing for host_stream's input_to_frame: an input after 100 ms without any, until a picture follows.
    static void note_input() {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        static int64_t last = 0;
        if (q.QuadPart - last > g_qpf / 10) g_input_qpc.store(q.QuadPart);
        last = q.QuadPart;
    }
    void key(int code, int value) {
        note_input();
        if (code <= 0 || code >= 0x300 || value < 0 || value > 2) return;
        if (value == 1) held_.insert(code);
        else if (value == 0) held_.erase(code);
        INPUT in{};
        if (code >= 0x110 && code <= 0x116) {   // BTN_LEFT .. BTN_BACK
            if (value == 2) return;
            bool down = value == 1;
            in.type = INPUT_MOUSE;
            switch (code) {
            case 0x110: in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP; break;
            case 0x111: in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP; break;
            case 0x112: in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP; break;
            default:   // SIDE, BACK: X1; EXTRA, FORWARD: X2
                in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
                in.mi.mouseData = code == 0x114 || code == 0x115 ? XBUTTON2 : XBUTTON1;
            }
            send(in);
            return;
        }
        in.type = INPUT_KEYBOARD;
        DWORD up = value == 0 ? KEYEVENTF_KEYUP : 0;
        if (code == 119) {                       // KEY_PAUSE: no plain scan code (E1 1D 45)
            in.ki.wVk = VK_PAUSE;
            in.ki.dwFlags = up;
        } else if (code == 69) {                 // KEY_NUMLOCK: as a scan code Windows doesn't toggle it
            in.ki.wVk = VK_NUMLOCK;
            in.ki.wScan = 0x45;
            in.ki.dwFlags = up | KEYEVENTF_EXTENDEDKEY;
        } else {
            WORD scan;
            bool ext;
            if (!evdev_to_scan(code, scan, ext)) return;
            in.ki.wScan = scan;
            in.ki.dwFlags = KEYEVENTF_SCANCODE | up | (ext ? KEYEVENTF_EXTENDEDKEY : 0);
        }
        send(in);
    }
    void rel(int dx, int dy) {
        note_input();
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = dx;
        in.mi.dy = dy;
        // Windows merges moves an application hasn't read yet, as for a local mouse. Not merging them
        // (--mouse-nocoalesce) hands every client report (up to 1000/s) to the application separately: a
        // dragged window is then moved once per report and falls behind the hand (2026-11-28).
        in.mi.dwFlags = MOUSEEVENTF_MOVE | (g_mouse_nocoalesce ? MOUSEEVENTF_MOVE_NOCOALESCE : 0);
        send(in);
    }
    void wheel(int v, int h) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        if (v) { in.mi.dwFlags = MOUSEEVENTF_WHEEL; in.mi.mouseData = DWORD(v * WHEEL_DELTA); send(in); }
        if (h) { in.mi.dwFlags = MOUSEEVENTF_HWHEEL; in.mi.mouseData = DWORD(h * WHEEL_DELTA); send(in); }
    }
    void release_all(const char* reason) {
        if (held_.empty()) return;
        logj("{\"event\":\"input_release_all\",\"reason\":\"%s\",\"held\":%zu}", reason, held_.size());
        auto held = held_;
        for (int code : held) key(code, 0);
        held_.clear();
    }
    // A mouse button down (a drag in progress, which a mode change would cancel).
    bool buttons_held() const {
        for (int c : held_) if (c >= 0x110 && c <= 0x116) return true;
        return false;
    }
    // Lock-key LEDs as Windows has them: (evdev LED code, value) for each change since the last call.
    std::vector<std::pair<int, int>> leds() {
        std::vector<std::pair<int, int>> out;
        const int vk[3] = {VK_NUMLOCK, VK_CAPITAL, VK_SCROLL};   // LED_NUML, LED_CAPSL, LED_SCROLLL
        for (int i = 0; i < 3; ++i) {
            int on = GetKeyState(vk[i]) & 1;
            if (on != led_[i]) { led_[i] = on; out.emplace_back(i, on); }
        }
        return out;
    }

private:
    void send(INPUT& in) {
        if (SendInput(1, &in, sizeof in) == 1) return;
        follow_desktop();   // the desktop just changed (a UAC prompt, the sign-in screen): once more there
        if (SendInput(1, &in, sizeof in) != 1 && !warned_) {
            warned_ = true;   // secure desktop, or a higher-integrity window in front
            logj("{\"event\":\"warning\",\"what\":\"SendInput refused (error %lu)\"}", GetLastError());
        }
    }
    std::set<int> held_;
    int led_[3] = {-1, -1, -1};
    bool warned_ = false;
    std::string desktop_;
};

// ---------------------------------------------------------------- displays and capture

struct Display {
    std::string device;            // "\\.\DISPLAY1"
    RECT rect{};                   // desktop coordinates
    uint32_t mhz = 60000;
};

std::string narrow(const wchar_t* w) {
    char b[256];
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, b, sizeof b, nullptr, nullptr);
    return n > 0 ? std::string(b) : std::string();
}

// The desktop's displays, left to right (then top to bottom).
std::vector<Display> list_displays() {
    std::vector<Display> out;
    ComPtr<IDXGIFactory1> f;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(f.GetAddressOf())))) return out;
    ComPtr<IDXGIAdapter1> a;
    for (UINT ai = 0; f->EnumAdapters1(ai, a.ReleaseAndGetAddressOf()) == S_OK; ++ai) {
        ComPtr<IDXGIOutput> o;
        for (UINT oi = 0; a->EnumOutputs(oi, o.ReleaseAndGetAddressOf()) == S_OK; ++oi) {
            DXGI_OUTPUT_DESC d;
            if (FAILED(o->GetDesc(&d)) || !d.AttachedToDesktop) continue;
            Display disp;
            disp.device = narrow(d.DeviceName);
            disp.rect = d.DesktopCoordinates;
            DEVMODEW dm{};
            dm.dmSize = sizeof dm;
            if (EnumDisplaySettingsW(d.DeviceName, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
                disp.mhz = dm.dmDisplayFrequency * 1000;
            out.push_back(disp);
        }
    }
    std::sort(out.begin(), out.end(), [](const Display& x, const Display& y) {
        return x.rect.left != y.rect.left ? x.rect.left < y.rect.left : x.rect.top < y.rect.top;
    });
    return out;
}

// One display through Desktop Duplication: each new picture (or pointer change) copied to memory as
// BGRX with the pointer drawn in.
class Duplicator {
public:
    bool gpu = false;              // (no GPU frame path here: pictures always in memory)
    AVFrame* hw_frame = nullptr;
    std::vector<uint8_t> out;      // composed picture, w*4 per row
    uint32_t w = 0, h = 0;
    uint64_t ts_ns = 0;            // QPC time of the picture (or pointer move) in ns
    double readback_ms = 0;

    bool open(const std::string& device, std::string* why) {
        close();
        follow_input_desktop();   // duplication shows the desktop this thread is on
        ComPtr<IDXGIFactory1> f;
        if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(f.GetAddressOf())))) {
            *why = "DXGI factory";
            return false;
        }
        ComPtr<IDXGIAdapter1> a;
        for (UINT ai = 0; f->EnumAdapters1(ai, a.ReleaseAndGetAddressOf()) == S_OK; ++ai) {
            ComPtr<IDXGIOutput> o;
            for (UINT oi = 0; a->EnumOutputs(oi, o.ReleaseAndGetAddressOf()) == S_OK; ++oi) {
                DXGI_OUTPUT_DESC d;
                if (FAILED(o->GetDesc(&d)) || narrow(d.DeviceName) != device) continue;
                HRESULT hr = D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                               nullptr, 0, D3D11_SDK_VERSION, &dev_, nullptr, &ctx_);
                if (FAILED(hr)) { *why = "D3D11 device " + hr_hex(hr); return false; }
                ComPtr<IDXGIOutput1> o1;
                if (FAILED(o.As(&o1))) { *why = "IDXGIOutput1"; return false; }
                hr = o1->DuplicateOutput(dev_.Get(), &dup_);
                if (FAILED(hr)) {   // E_ACCESSDENIED: the secure desktop; NOT_CURRENTLY_AVAILABLE: too many
                    *why = "DuplicateOutput " + hr_hex(hr);
                    return false;
                }
                return true;
            }
        }
        *why = "display " + device + " not found";
        return false;
    }
    void close() {
        staging_.Reset();
        dup_.Reset();
        ctx_.Reset();
        dev_.Reset();
        have_desk_ = false;
    }
    bool ok() const { return dup_ != nullptr; }

    // 1: a new composed picture in `out`; 0: nothing new within timeout_ms; -1: lost (open again).
    int next(int timeout_ms) {
        DXGI_OUTDUPL_FRAME_INFO fi;
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup_->AcquireNextFrame(UINT(timeout_ms), &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
        if (FAILED(hr)) { lost_why = hr_hex(hr); return -1; }
        uint64_t t0 = fp::mono_ns();
        bool image = fi.LastPresentTime.QuadPart != 0;
        bool pointer = fi.LastMouseUpdateTime.QuadPart != 0;
        bool shape = fi.PointerShapeBufferSize != 0;
        D3D11_TEXTURE2D_DESC td{};
        if (image) {
            ComPtr<ID3D11Texture2D> tex;
            if (FAILED(res.As(&tex))) { dup_->ReleaseFrame(); lost_why = "frame texture"; return -1; }
            tex->GetDesc(&td);
            if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {   // e.g. HDR (FP16): not handled yet
                dup_->ReleaseFrame();
                lost_why = "unsupported desktop format " + std::to_string(int(td.Format));
                return -1;
            }
            D3D11_TEXTURE2D_DESC sd{};
            if (staging_) staging_->GetDesc(&sd);
            if (!staging_ || sd.Width != td.Width || sd.Height != td.Height) {
                D3D11_TEXTURE2D_DESC nd = td;
                nd.Usage = D3D11_USAGE_STAGING;
                nd.BindFlags = 0;
                nd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                nd.MiscFlags = 0;
                nd.MipLevels = nd.ArraySize = 1;
                nd.SampleDesc = {1, 0};
                staging_.Reset();
                if (FAILED(dev_->CreateTexture2D(&nd, nullptr, &staging_))) {
                    dup_->ReleaseFrame();
                    lost_why = "staging texture";
                    return -1;
                }
            }
            ctx_->CopyResource(staging_.Get(), tex.Get());
        }
        if (pointer) {
            cursor_visible_ = fi.PointerPosition.Visible;
            cursor_x_ = fi.PointerPosition.Position.x;
            cursor_y_ = fi.PointerPosition.Position.y;
        }
        if (shape) {
            shape_.resize(fi.PointerShapeBufferSize);
            UINT need = 0;
            if (FAILED(dup_->GetFramePointerShape(UINT(shape_.size()), shape_.data(), &need, &shape_info_))) shape_.clear();
        }
        // The frame goes back to Windows only once the copy is done (Map waits for it): released earlier,
        // the compositor may already draw the next picture into it while the GPU copies (torn frames).
        if (image) {
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) { dup_->ReleaseFrame(); lost_why = "map"; return -1; }
            w = td.Width;
            h = td.Height;
            desk_.resize(size_t(w) * h * 4);
            for (uint32_t y = 0; y < h; ++y)
                std::memcpy(desk_.data() + size_t(y) * w * 4, static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, size_t(w) * 4);
            ctx_->Unmap(staging_.Get(), 0);
            have_desk_ = true;
        }
        dup_->ReleaseFrame();
        if (!have_desk_ || !(image || pointer || shape)) return 0;
        out.resize(desk_.size());
        std::memcpy(out.data(), desk_.data(), desk_.size());
        draw_cursor();
        ts_ns = image ? fp::qpc_to_ns(uint64_t(fi.LastPresentTime.QuadPart))
              : pointer ? fp::qpc_to_ns(uint64_t(fi.LastMouseUpdateTime.QuadPart)) : fp::mono_ns();
        readback_ms = ms_between(t0, fp::mono_ns());
        return 1;
    }
    std::string lost_why;

private:
    void draw_cursor() {
        if (!cursor_visible_ || shape_.empty()) return;
        int cw = int(shape_info_.Width), ch = int(shape_info_.Height), pitch = int(shape_info_.Pitch);
        bool mono = shape_info_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
        if (mono) ch /= 2;   // AND mask above, XOR mask below
        for (int y = 0; y < ch; ++y) {
            int py = cursor_y_ + y;
            if (py < 0 || py >= int(h)) continue;
            for (int x = 0; x < cw; ++x) {
                int px = cursor_x_ + x;
                if (px < 0 || px >= int(w)) continue;
                uint8_t* d = out.data() + (size_t(py) * w + size_t(px)) * 4;
                if (mono) {
                    int bit = 7 - (x & 7);
                    bool a = (shape_[size_t(y) * pitch + size_t(x / 8)] >> bit) & 1;
                    bool xr = (shape_[size_t(y + ch) * pitch + size_t(x / 8)] >> bit) & 1;
                    for (int c = 0; c < 3; ++c) d[c] = uint8_t((a ? d[c] : 0) ^ (xr ? 0xFF : 0));
                    continue;
                }
                const uint8_t* s = shape_.data() + size_t(y) * pitch + size_t(x) * 4;
                if (shape_info_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
                    unsigned al = s[3];
                    for (int c = 0; c < 3; ++c) d[c] = uint8_t((s[c] * al + d[c] * (255 - al)) / 255);
                } else if (s[3] == 0) {   // masked colour: replace
                    for (int c = 0; c < 3; ++c) d[c] = s[c];
                } else {                  // masked colour: XOR with the screen
                    for (int c = 0; c < 3; ++c) d[c] ^= s[c];
                }
            }
        }
    }

    ComPtr<ID3D11Device> dev_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<IDXGIOutputDuplication> dup_;
    ComPtr<ID3D11Texture2D> staging_;
    std::vector<uint8_t> desk_;
    bool have_desk_ = false;
    bool cursor_visible_ = false;
    int cursor_x_ = 0, cursor_y_ = 0;
    std::vector<uint8_t> shape_;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape_info_{};
};


// ---------------------------------------------------------------- streams and session

// An FFmpeg frame owned by a StagedFrame (moves with it).
struct HwFrame {
    AVFrame* f = nullptr;
    HwFrame() = default;
    HwFrame(HwFrame&& o) noexcept : f(o.f) { o.f = nullptr; }
    HwFrame& operator=(HwFrame&& o) noexcept { std::swap(f, o.f); return *this; }
    ~HwFrame() { av_frame_free(&f); }
    void reset(AVFrame* n = nullptr) { av_frame_free(&f); f = n; }
};

struct StagedFrame {
    HwFrame hw;                    // GPU frame path: the picture as a D3D11 texture (then pixels unused)
    std::vector<uint8_t> pixels;   // BGRX, width*4 per row
    uint32_t width = 0, height = 0, seq = 0;
    uint64_t ts_ns = 0;
    double readback_ms = 0;
    bool fresh = false;
};

struct Stream {
    int id = 0;
    int monitor = 0;
    Display display;               // Desktop Duplication: the Windows display shown
    int idd_output = -1;           // farpoint-idd: the virtual monitor's output (frames from the driver)
    std::string label;             // for the log: "virtual 0", "DISPLAY1"
    unsigned width = 0;            // the monitor's mode width
    std::vector<uint8_t> edid;     // the EDID its virtual monitor was connected with
    double mode_hz = 0;            // the client monitor's refresh (its modeline's exact pixel clock / totals)
    std::mutex m;
    std::condition_variable cv;
    StagedFrame staged;            // written by the capture thread, read by the encoder
    std::atomic<bool> want_key{true};
    std::atomic<bool> gpu_ok{true};   // the GPU frame path works for this stream (else pictures in memory)
    std::atomic<uint64_t> frames_in{0}, replaced{0};
    std::vector<double> grid_ms;       // under m: each picture's arrival after its refresh grid point (ms)
    std::vector<double> input_ms;      // under m: an isolated input to the first picture after it (ms)
    std::thread cap_th, enc_th;
    uint32_t frame_no = 0;         // encoder thread
    fp::MediaCipher cipher;        // encoder thread
    std::atomic<uint64_t> crypt_ns{0};
};

struct HostConfig {
    int bitrate = 40, threads = 4;   // --bitrate: Mb/s at 1920x1080 (71 at 2560x1440)
    std::string preset = "ultrafast", encoder = "auto";
    std::string state_dir;
    // --keep-monitors auto|always|never: the virtual monitors stay connected between sessions (the last
    // session's layout, also from boot), so the desktop always has a display (a headless PC): auto while no
    // real monitor is connected, always even then.
    std::string keep_monitors = "auto";
    // --console hdmi|displayport|dvi|vga: the recovery console, the real monitor on that kind of port: off the
    // desktop while the virtual monitors are on it, back when the host stops or keeps failing (the service runs
    // --release-console), and never a reason to release the virtual monitors. See IddControl::detach_console.
    std::string console;
    int linger_s = 60;              // --linger S: a lost session's monitors and audio wait this long for a reconnect
    bool phase_lock = true;         // --no-phase-lock: leave the virtual monitors' refresh timing to Windows
    bool gpu_lock = true;           // --gpu-lock off (testing): no device lock between capture and encoder
    bool gpu_frames = true;         // --gpu-frames off: always the CPU frame path (memory copy, swscale)
    bool arrange = true;            // --no-arrange: leave the other displays on beside the virtual monitors
    bool fullscreen_drift = true;   // --no-fullscreen-drift: no grid move at all while a fullscreen game runs
    std::string dump;               // --dump DIR (debugging): each stream's H.264 and every 5th captured picture
};

// Phase lock (virtual monitors): see phase_lock.h.

// Phase lock measures the frames that reach the client, and Windows composes a virtual monitor only when
// something on it changes: a still desktop in the alignment window left the grid wherever it started (5 to
// 11 ms off target: up to two thirds of a refresh of latency, for the whole session). So during the window
// a 1-pixel, almost transparent window in each monitor's top-left corner changes every composition
// (DwmFlush paces it), which makes Windows compose every refresh: frames to measure.
class PhaseKick {
public:
    ~PhaseKick() { stop(); }
    void start(uint64_t for_ns) {
        stop();
        run_ = true;
        th_ = std::thread([this, for_ns] { loop(for_ns); });
    }
    void stop() {
        run_ = false;
        if (th_.joinable()) th_.join();
    }

private:
    void loop(uint64_t for_ns) {
        follow_input_desktop();
        WNDCLASSW wc = {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = L"FarpointPhaseKick";
        RegisterClassW(&wc);   // (already registered by an earlier session: fine)
        std::vector<RECT> mons;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT r, LPARAM p) -> BOOL {
            reinterpret_cast<std::vector<RECT>*>(p)->push_back(*r);
            return TRUE;
        }, reinterpret_cast<LPARAM>(&mons));
        std::vector<HWND> wins;
        for (const RECT& r : mons) {
            HWND h = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
                                     wc.lpszClassName, L"", WS_POPUP, r.left, r.top, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
            if (!h) continue;
            SetLayeredWindowAttributes(h, 0, 1, LWA_ALPHA);
            ShowWindow(h, SW_SHOWNOACTIVATE);
            wins.push_back(h);
        }
        logj("{\"event\":\"phase_kick\",\"windows\":%zu}", wins.size());
        uint64_t end = fp::mono_ns() + for_ns;
        BYTE a = 1;
        while (run_ && fp::mono_ns() < end && !wins.empty()) {
            a = a == 1 ? 2 : 1;
            for (HWND h : wins) SetLayeredWindowAttributes(h, 0, a, LWA_ALPHA);
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
            if (FAILED(DwmFlush())) Sleep(16);   // (until the next composition)
        }
        for (HWND h : wins) DestroyWindow(h);
    }
    std::thread th_;
    std::atomic<bool> run_{false};
};

struct Session {
    PhaseLock pl;
    PhaseEnv* penv = nullptr;      // the phase lock's view of this session (run_session's WinPhaseEnv)
    fp::TlsConn* ctrl = nullptr;
    fp::MediaKey media;
    int udp = -1;
    sockaddr_in dest{};
    std::vector<std::unique_ptr<Stream>> streams;
    const HostConfig* cfg = nullptr;
    std::atomic<bool> active{true};
    std::mutex send_m;
};

void send_ctrl(Session& s, const std::string& line) {
    std::lock_guard<std::mutex> l(s.send_m);
    s.ctrl->write_all(line + "\n");
}

int bitrate_for(const Session& s, uint32_t w, uint32_t h) {   // --bitrate is for 1920x1080
    return std::max(2, int(double(s.cfg->bitrate) * double(w) * double(h) / (1920.0 * 1080.0) + 0.5));
}

// Splits one access unit into datagrams and sends it. Returns datagrams sent; counts errors.
uint64_t send_au(Session& sess, Stream& st, const uint8_t* data, size_t size, bool key, uint64_t host_ts,
                 uint32_t seq, uint64_t& send_errors) {
    static thread_local std::vector<uint8_t> dgram(fp::MAX_DATAGRAM);
    uint16_t count = uint16_t((size + fp::MAX_PAYLOAD - 1) / fp::MAX_PAYLOAD);
    fp::VideoHeader h{};
    h.magic = fp::VIDEO_MAGIC;
    h.version = fp::PROTO_VERSION;
    h.stream = uint8_t(st.id);
    h.flags = uint16_t((key ? fp::VF_KEYFRAME : 0) | (st.cipher.on() ? fp::VF_ENCRYPTED : 0));
    h.frame = st.frame_no++;
    h.count = count;
    h.frame_bytes = uint32_t(size);
    h.host_ts_ns = host_ts;
    h.output_seq = seq;
    for (uint16_t i = 0; i < count; ++i) {
        size_t off = size_t(i) * fp::MAX_PAYLOAD;
        size_t len = std::min(fp::MAX_PAYLOAD, size - off);
        h.index = i;
        std::memcpy(dgram.data(), &h, sizeof h);
        std::memcpy(dgram.data() + sizeof h, data + off, len);
        size_t total = sizeof h + len;
        if (st.cipher.on()) {
            uint64_t c0 = fp::mono_ns();
            uint8_t tail[8];
            fp::video_nonce_tail(h.stream, h.frame, h.index, tail);
            if (!st.cipher.seal(tail, dgram.data(), sizeof h, dgram.data() + sizeof h, len)) { send_errors++; continue; }
            total += fp::MEDIA_TAG;
            st.crypt_ns += fp::mono_ns() - c0;
        }
        if (sendto(SOCKET(sess.udp), reinterpret_cast<const char*>(dgram.data()), int(total), 0,
                   reinterpret_cast<sockaddr*>(&sess.dest), sizeof sess.dest) < 0)
            send_errors++;
    }
    return count;
}

template <typename Source, typename Open>
void capture_loop(Session& sess, Stream& st, Open open_source) {
    Source dup;
    uint32_t seq = 0;
    std::string last_err;
    while (sess.active && !g_stop) {
        if (!dup.ok()) {
            std::string why;
            if (!open_source(dup, &why)) {
                if (why != last_err) logj("{\"event\":\"warning\",\"stream\":%d,\"what\":\"capture: %s\"}", st.id, why.c_str());
                last_err = why;
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                continue;
            }
            if (!last_err.empty()) logj("{\"event\":\"capture\",\"stream\":%d,\"state\":\"resumed\"}", st.id);
            last_err.clear();
            st.want_key = true;
        }
        dup.gpu = sess.cfg->gpu_frames && st.gpu_ok;
        if constexpr (std::is_same_v<Source, fp::IddSource>) dup.dev_lock = sess.cfg->gpu_lock;
        int r = dup.next(100);
        if (r < 0) {   // desktop switch (UAC, lock screen), mode change: open again
            logj("{\"event\":\"capture\",\"stream\":%d,\"state\":\"lost\",\"why\":\"%s\"}", st.id, dup.lost_why.c_str());
            last_err = "lost";
            dup.close();
            continue;
        }
        if (r == 0) continue;
        double grid = -1, input = -1;
        if constexpr (std::is_same_v<Source, fp::IddSource>) {
            if (dup.acquired_qpc && dup.refresh_num) {
                double P = double(dup.refresh_den) / double(dup.refresh_num) * double(g_qpf);
                grid = std::fmod(double(dup.acquired_qpc), P) / double(g_qpf) * 1e3;
                int64_t t_in = g_input_qpc.load();
                if (t_in && dup.acquired_qpc > t_in && g_input_qpc.compare_exchange_strong(t_in, 0))
                    input = double(dup.acquired_qpc - t_in) / double(g_qpf) * 1e3;
            }
        }
        {
            std::lock_guard<std::mutex> l(st.m);
            if (grid >= 0) st.grid_ms.push_back(grid);
            if (input >= 0) st.input_ms.push_back(input);
            if (st.staged.fresh) st.replaced++;
            if (dup.hw_frame) {
                st.staged.hw.reset(dup.hw_frame);
                dup.hw_frame = nullptr;
            } else {
                st.staged.hw.reset();
                std::swap(st.staged.pixels, dup.out);
            }
            st.staged.width = dup.w;
            st.staged.height = dup.h;
            st.staged.ts_ns = dup.ts_ns;
            st.staged.readback_ms = dup.readback_ms;
            st.staged.seq = seq++;
            st.staged.fresh = true;
            st.frames_in++;
        }
        st.cv.notify_one();
    }
}

void capture_thread(Session& sess, Stream& st) {
    if (st.idd_output >= 0)
        capture_loop<fp::IddSource>(sess, st, [&](fp::IddSource& s, std::string* why) { return s.open(unsigned(st.idd_output), why); });
    else
        capture_loop<Duplicator>(sess, st, [&](Duplicator& d, std::string* why) { return d.open(st.display.device, why); });
}

bool parse_edid_hex(const std::string& hex, uint8_t (&out)[128]) {
    if (hex.size() != 256) return false;
    for (size_t i = 0; i < 128; ++i) {
        unsigned b;
        if (std::sscanf(hex.c_str() + 2 * i, "%2x", &b) != 1) return false;
        out[i] = uint8_t(b);
    }
    return true;
}

// An access unit holds an SPS (Annex B NAL type 7).
bool has_sps(const uint8_t* p, size_t n) {
    for (size_t i = 0; i + 3 < n; ++i)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 && (p[i + 3] & 0x1F) == 7) return true;
    return false;
}

// hw_frames: encode D3D11 textures of this pool (BGRA; the encoder converts to YUV on the GPU), else frames in memory.
AVCodecContext* open_encoder(const std::string& name, const Session& sess, uint32_t w, uint32_t h, AVBufferRef* hw_frames,
                             std::string* why) {
    const AVCodec* codec = avcodec_find_encoder_by_name(name.c_str());
    if (!codec) { *why = "not built in"; return nullptr; }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    ctx->width = int(w);
    ctx->height = int(h);
    ctx->time_base = {1, 1000};
    ctx->framerate = {60, 1};
    ctx->pix_fmt = name == "libx264" ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;
    if (hw_frames) {
        ctx->pix_fmt = AV_PIX_FMT_D3D11;
        ctx->sw_pix_fmt = AV_PIX_FMT_BGRA;
        ctx->hw_frames_ctx = av_buffer_ref(hw_frames);
    }
    ctx->bit_rate = int64_t(bitrate_for(sess, w, h)) * 1000000;
    ctx->rc_max_rate = ctx->bit_rate;
    ctx->rc_buffer_size = int(ctx->bit_rate / 60 * 2);   // ~2 frames: low latency
    ctx->gop_size = 600;
    ctx->max_b_frames = 0;
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    void* p = ctx->priv_data;
    if (name == "libx264") {
        ctx->thread_count = sess.cfg->threads;
        av_opt_set(p, "preset", sess.cfg->preset.c_str(), 0);
        av_opt_set(p, "tune", "zerolatency", 0);
        av_opt_set(p, "forced-idr", "1", 0);
        av_opt_set(p, "x264-params", "scenecut=0:repeat-headers=1:aud=1", 0);
    } else if (name == "h264_amf") {
        av_opt_set(p, "usage", "ultralowlatency", 0);
        av_opt_set(p, "quality", "speed", 0);
        av_opt_set(p, "rc", "cbr", 0);
    } else if (name == "h264_nvenc") {
        av_opt_set(p, "preset", "p1", 0);
        av_opt_set(p, "tune", "ull", 0);
        av_opt_set(p, "rc", "cbr", 0);
        av_opt_set(p, "zerolatency", "1", 0);
        av_opt_set(p, "forced-idr", "1", 0);
    } else if (name == "h264_qsv") {
        av_opt_set(p, "preset", "veryfast", 0);
        av_opt_set(p, "forced_idr", "1", 0);
    } else if (name == "h264_mf") {
        av_opt_set(p, "rate_control", "cbr", 0);
        av_opt_set(p, "scenario", "display_remoting", 0);
    }
    int rc = avcodec_open2(ctx, codec, nullptr);
    if (rc < 0) {
        char e[128];
        av_strerror(rc, e, sizeof e);
        *why = e;
        avcodec_free_context(&ctx);
        return nullptr;
    }
    return ctx;
}

void encoder_thread(Session& sess, Stream& st) {
    AVCodecContext* ctx = nullptr;
    std::string enc_name;
    SwsContext* sws = nullptr;
    AVFrame* pic = av_frame_alloc();
    AVPacket* pkt = av_packet_alloc();
    std::vector<uint8_t> au;
    StagedFrame cur;
    uint32_t enc_w = 0, enc_h = 0;
    uint64_t tick = fp::mono_ns();
    uint64_t w_encoded = 0, w_bytes = 0, w_keyframes = 0, w_packets = 0, w_send_errors = 0;
    std::vector<double> w_encode_ms, w_readback_ms, w_latency_ms;
    FILE* dump = nullptr;
    uint32_t dump_n = 0;
    if (!sess.cfg->dump.empty()) dump = std::fopen((sess.cfg->dump + "\\stream" + std::to_string(st.id) + ".h264").c_str(), "wb");

    const void* enc_pool = nullptr;   // the D3D11 texture pool the encoder takes frames from (GPU frame path)
    // 1: encoder ready; 0: no encoder at all; -1: no GPU encoder for D3D11 frames (the stream falls back
    // to the CPU frame path; this picture is skipped).
    // The D3D11 device lock of a frame pool (GPU frame path), or null. NVENC's session open and close on the
    // capture's device race the capture thread's keyed-mutex and copy calls in the NVIDIA driver just like
    // encoding does (a stream's encoder wedged in its first open at session start): all under the lock.
    auto pool_dev = [&](AVBufferRef* pool) -> AVD3D11VADeviceContext* {
        if (!pool || !sess.cfg->gpu_lock) return nullptr;
        auto* fc = reinterpret_cast<AVHWFramesContext*>(pool->data);
        return fc->device_ctx->type == AV_HWDEVICE_TYPE_D3D11VA ? static_cast<AVD3D11VADeviceContext*>(fc->device_ctx->hwctx) : nullptr;
    };
    AVBufferRef* enc_pool_ref = nullptr;   // (a reference: the device stays alive until the encoder is freed)
    auto free_encoder = [&] {
        AVD3D11VADeviceContext* d = pool_dev(enc_pool_ref);
        if (d) d->lock(d->lock_ctx);
        if (ctx) avcodec_free_context(&ctx);
        if (d) d->unlock(d->lock_ctx);
        av_buffer_unref(&enc_pool_ref);
    };
    auto reinit = [&](uint32_t w, uint32_t h, AVBufferRef* pool) -> int {
        free_encoder();
        sws_freeContext(sws);
        sws = nullptr;
        enc_w = enc_h = 0;
        enc_pool = nullptr;
        std::vector<std::string> names;
        const std::string& want = sess.cfg->encoder;
        if (pool) {   // encoders that take D3D11 textures
            if (want == "auto") names = {"h264_nvenc", "h264_amf"};
            else if (want == "h264_nvenc" || want == "h264_amf") names = {want};
        } else if (want == "auto") {
            names = {"h264_amf", "h264_nvenc", "h264_qsv", "libx264"};
        } else {
            names = {want};
        }
        std::string tried;
        {
            AVD3D11VADeviceContext* d = pool_dev(pool);
            if (d) d->lock(d->lock_ctx);
            for (auto& n : names) {
                std::string why;
                if ((ctx = open_encoder(n, sess, w, h, pool, &why))) { enc_name = n; break; }
                tried += (tried.empty() ? "" : "; ") + n + ": " + why;
            }
            if (d) d->unlock(d->lock_ctx);
        }
        if (ctx && pool) enc_pool_ref = av_buffer_ref(pool);
        if (!ctx && pool) {
            logj("{\"event\":\"warning\",\"stream\":%d,\"what\":\"no GPU encoder for D3D11 frames (%s): CPU frame path\"}",
                 st.id, tried.empty() ? "encoder not one of h264_nvenc, h264_amf" : tried.c_str());
            st.gpu_ok = false;
            return -1;
        }
        if (!ctx) {
            logj("{\"event\":\"error\",\"stream\":%d,\"what\":\"no H.264 encoder opened (%s)\"}", st.id, tried.c_str());
            return 0;
        }
        if (!pool) {
            sws = sws_getContext(int(w), int(h), AV_PIX_FMT_BGR0, int(w), int(h), ctx->pix_fmt, SWS_POINT, nullptr, nullptr, nullptr);
            av_frame_unref(pic);
            pic->format = ctx->pix_fmt;
            pic->width = int(w);
            pic->height = int(h);
            av_frame_get_buffer(pic, 32);
        }
        enc_w = w;
        enc_h = h;
        enc_pool = pool ? pool->data : nullptr;
        logj("{\"event\":\"encoder\",\"stream\":%d,\"codec\":\"%s\",\"size\":\"%ux%u\",\"bitrate_mbps\":%d,"
             "\"frames\":\"%s\",\"cpu_encode\":%s,\"skipped\":\"%s\"}", st.id, enc_name.c_str(), w, h,
             bitrate_for(sess, w, h), pool ? "gpu" : "cpu", enc_name == "libx264" ? "true" : "false", tried.c_str());
        return 1;
    };

    // Windows hands over a picture only when something changed, and the client drops frames that arrive
    // late: if the last picture of a change is dropped, the screen keeps a half-drawn state (a window
    // dragged away, the pointer at the edge it left). So once the screen is still after a change, the latest
    // picture goes out again, with a fresh timestamp (as do keyframe repeats of a still screen): twice, 50 ms
    // apart. The client drops a late frame only while frames arrive about every refresh (7 of its last 8
    // gaps under 1.25 periods): after a 50 ms gap a repeat is shown even if late, so the final picture is on
    // screen ~50 ms after the change (the second repeat covers a lost packet).
    constexpr uint64_t kRefreshNs[2] = {50000000ull, 50000000ull};
    uint64_t last_enc_ns = 0;
    int refreshes = 2;   // done since the last change
    while (sess.active && !g_stop) {
        bool have_new = false;
        {
            std::unique_lock<std::mutex> l(st.m);
            st.cv.wait_for(l, std::chrono::milliseconds(refreshes < 2 ? 25 : 50), [&] { return st.staged.fresh || !sess.active || g_stop; });
            if (st.staged.fresh) {
                std::swap(cur, st.staged);
                st.staged.fresh = false;
                have_new = true;
            }
        }
        bool key = st.want_key.exchange(false);
        bool have_pic = cur.hw.f || !cur.pixels.empty();
        bool refresh = !have_new && !key && refreshes < 2 && have_pic && enc_w &&
                       fp::mono_ns() - last_enc_ns > kRefreshNs[refreshes];
        if (!have_new && !(key && have_pic) && !refresh) {
            if (key) st.want_key = true;       // nothing to encode yet; keep the request
        } else {
            if (!have_new) cur.ts_ns = fp::mono_ns();   // a repeat of the last picture: not "late"
            refreshes = have_new ? 0 : refresh ? refreshes + 1 : refreshes;
            last_enc_ns = fp::mono_ns();
            AVBufferRef* pool = cur.hw.f ? cur.hw.f->hw_frames_ctx : nullptr;
            if (cur.width != enc_w || cur.height != enc_h || (pool ? pool->data : nullptr) != enc_pool) {
                int r = reinit(cur.width, cur.height, pool);
                if (r == 0) break;
                if (r < 0) { cur.hw.reset(); st.want_key = true; continue; }   // next picture comes in memory
                key = true;
            }
            uint64_t e0 = fp::mono_ns();
            if (dump && !cur.hw.f && dump_n++ % 5 == 0) {   // the captured picture as it goes into the encoder (PPM)
                std::string path = sess.cfg->dump + "\\s" + std::to_string(st.id) + "-" + std::to_string(dump_n) + ".ppm";
                if (FILE* f = std::fopen(path.c_str(), "wb")) {
                    std::fprintf(f, "P6 %u %u 255\n", cur.width, cur.height);
                    std::vector<uint8_t> row(size_t(cur.width) * 3);
                    for (uint32_t y = 0; y < cur.height; ++y) {
                        const uint8_t* s = cur.pixels.data() + size_t(y) * cur.width * 4;
                        for (uint32_t x = 0; x < cur.width; ++x) { row[x * 3] = s[x * 4 + 2]; row[x * 3 + 1] = s[x * 4 + 1]; row[x * 3 + 2] = s[x * 4]; }
                        std::fwrite(row.data(), 1, row.size(), f);
                    }
                    std::fclose(f);
                }
            }
            AVFrame* in = pic;
            if (cur.hw.f) {
                in = cur.hw.f;   // the D3D11 texture itself: the encoder converts and encodes on the GPU
            } else {
                const uint8_t* src[1] = {cur.pixels.data()};
                int src_stride[1] = {int(cur.width * 4)};
                av_frame_make_writable(pic);
                sws_scale(sws, src, src_stride, 0, int(cur.height), pic->data, pic->linesize);
            }
            in->pts = int64_t(cur.ts_ns / 1000000);
            in->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
            if (key) in->flags |= AV_FRAME_FLAG_KEY;
            else in->flags &= ~AV_FRAME_FLAG_KEY;
            // GPU frames: NVENC works on the capture's D3D11 device; FFmpeg doesn't lock it around the encoder,
            // so this does (the capture thread holds the same lock for its keyed-mutex and copy calls).
            AVD3D11VADeviceContext* dev = nullptr;
            if (cur.hw.f && cur.hw.f->hw_frames_ctx) {
                auto* fc = reinterpret_cast<AVHWFramesContext*>(cur.hw.f->hw_frames_ctx->data);
                dev = static_cast<AVD3D11VADeviceContext*>(fc->device_ctx->hwctx);
            }
            if (!sess.cfg->gpu_lock) dev = nullptr;
            if (dev) dev->lock(dev->lock_ctx);
            std::vector<AVPacket*> out;
            if (avcodec_send_frame(ctx, in) == 0) {
                while (avcodec_receive_packet(ctx, pkt) == 0) {
                    out.push_back(av_packet_clone(pkt));
                    av_packet_unref(pkt);
                }
            }
            if (dev) dev->unlock(dev->lock_ctx);
            for (AVPacket* op : out) {
                av_packet_move_ref(pkt, op);
                av_packet_free(&op);
                {
                    double enc_ms = ms_between(e0, fp::mono_ns());
                    bool is_key = pkt->flags & AV_PKT_FLAG_KEY;
                    const uint8_t* data = pkt->data;
                    size_t size = size_t(pkt->size);
                    // Encoders with out-of-band headers: SPS/PPS in front of each keyframe, so the client
                    // can start decoding at any IDR.
                    if (is_key && ctx->extradata_size > 0 && !has_sps(data, size)) {
                        au.assign(ctx->extradata, ctx->extradata + ctx->extradata_size);
                        au.insert(au.end(), data, data + size);
                        data = au.data();
                        size = au.size();
                    }
                    if (dump) std::fwrite(data, 1, size, dump);
                    w_packets += send_au(sess, st, data, size, is_key, cur.ts_ns, cur.seq, w_send_errors);
                    w_encoded++;
                    w_bytes += size;
                    w_keyframes += is_key;
                    w_encode_ms.push_back(enc_ms);
                    w_readback_ms.push_back(cur.readback_ms);
                    w_latency_ms.push_back(ms_between(cur.ts_ns, fp::mono_ns()));
                    av_packet_unref(pkt);
                }
            }
        }
        uint64_t now = fp::mono_ns();
        if (now - tick >= 1000000000ull) {
            double span = double(now - tick) / 1e9;
            tick = now;
            std::vector<double> grid, input;
            {
                std::lock_guard<std::mutex> l(st.m);
                grid.swap(st.grid_ms);
                input.swap(st.input_ms);
            }
            logj("{\"kind\":\"host_stream\",\"stream\":%d,\"source\":\"%s\",\"frames_in\":%llu,\"replaced\":%llu,"
                 "\"encoded\":%llu,\"fps\":%.2f,\"kbps\":%.0f,\"keyframes\":%llu,\"packets\":%llu,\"send_errors\":%llu,"
                 "\"codec\":\"%s\",\"readback_ms_p95\":%.2f,\"encode_ms_p50\":%.2f,\"encode_ms_p95\":%.2f,"
                 "\"commit_to_sent_ms_p50\":%.2f,\"commit_to_sent_ms_p95\":%.2f,\"encrypted\":%s,\"crypt_ms\":%.3f,"
                 "\"grid_ms_p10\":%.2f,\"grid_ms_p50\":%.2f,\"grid_ms_p90\":%.2f,\"input_to_frame_ms\":%.2f,\"input_samples\":%zu}",
                 st.id, st.label.c_str(), (unsigned long long)st.frames_in.exchange(0),
                 (unsigned long long)st.replaced.exchange(0), (unsigned long long)w_encoded, double(w_encoded) / span,
                 double(w_bytes) * 8 / 1000 / span, (unsigned long long)w_keyframes, (unsigned long long)w_packets,
                 (unsigned long long)w_send_errors, enc_name.c_str(), pct(w_readback_ms, 0.95), pct(w_encode_ms, 0.5),
                 pct(w_encode_ms, 0.95), pct(w_latency_ms, 0.5), pct(w_latency_ms, 0.95),
                 st.cipher.on() ? "true" : "false", double(st.crypt_ns.exchange(0)) / 1e6 / span, pct(grid, 0.1),
                 pct(grid, 0.5), pct(grid, 0.9), pct(input, 0.5), input.size());
            w_encoded = w_bytes = w_keyframes = w_packets = w_send_errors = 0;
            w_encode_ms.clear(); w_readback_ms.clear(); w_latency_ms.clear();
        }
    }
    if (dump) {   // and the last picture the stream had
        std::fclose(dump);
        std::string path = sess.cfg->dump + "\\s" + std::to_string(st.id) + "-last.ppm";
        if (FILE* f = cur.pixels.empty() ? nullptr : std::fopen(path.c_str(), "wb")) {
            std::fprintf(f, "P6 %u %u 255\n", cur.width, cur.height);
            std::vector<uint8_t> row(size_t(cur.width) * 3);
            for (uint32_t y = 0; y < cur.height; ++y) {
                const uint8_t* q = cur.pixels.data() + size_t(y) * cur.width * 4;
                for (uint32_t x = 0; x < cur.width; ++x) { row[x * 3] = q[x * 4 + 2]; row[x * 3 + 1] = q[x * 4 + 1]; row[x * 3 + 2] = q[x * 4]; }
                std::fwrite(row.data(), 1, row.size(), f);
            }
            std::fclose(f);
        }
    }
    sws_freeContext(sws);
    free_encoder();
    av_frame_free(&pic);
    av_packet_free(&pkt);
}

// ---------------------------------------------------------------- audio (WASAPI loopback)

// Change notifications of the output device's volume and mute, telling the host's own changes (kOwnChange)
// from the user's: the local speakers are muted for the session, and the user's mute applies to the stream.
const GUID kOwnChange = {0x46617270, 0x6f69, 0x6e74, {0x6d, 0x75, 0x74, 0x65, 0x6c, 0x6f, 0x63, 0x6c}};
class VolumeEvents final : public IAudioEndpointVolumeCallback {
public:
    std::atomic<bool> user_mute{false};   // the stream's mute, as the user set it during the session
    std::atomic<bool> remute{false};      // someone unmuted the local speakers: mute them again
    explicit VolumeEvents(float level) : level_(level) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** p) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IAudioEndpointVolumeCallback)) { *p = this; AddRef(); return S_OK; }
        *p = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --ref_; if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA d) override {
        bool level_changed = std::fabs(d->fMasterVolume - level_) > 0.0001f;
        level_ = d->fMasterVolume;
        if (d->guidEventContext == kOwnChange || d->bMuted) return S_OK;
        // Unmuted by someone else. With the level unchanged that's the mute button: the user toggles the
        // stream's mute. (A volume key also unmutes, changing the level: not a mute toggle.)
        if (!level_changed) user_mute = !user_mute;
        remute = true;
        return S_OK;
    }

private:
    std::atomic<ULONG> ref_{1};
    float level_;
};

// Whatever plays on the default output device, in 5 ms stereo float chunks at 48 kHz, each with the QPC
// time (ns) its first sample was played: the clock of the video timestamps. The device's own speakers are
// muted meanwhile (the capture is taken before the device's mute, so it goes on): sound only on the client.
class LoopbackCapture {
public:
    using Chunk = std::function<void(const float* pcm, uint64_t ts, bool disc)>;
    std::atomic<uint64_t> discontinuities{0};
    std::atomic<uint64_t> disc_flagged{0}, disc_gaps{0}, disc_back{0};   // why: WASAPI's flag, a gap, a step back
    std::atomic<int64_t> disc_max_us{0};                                // the largest timestamp step
    std::atomic<float> volume{1};    // the master volume (gain) applied, for the log
    ~LoopbackCapture() { stop(); }
    void start(Chunk cb) {
        cb_ = std::move(cb);
        run_ = true;
        th_ = std::thread([this] { loop(); });
    }
    void stop() {
        run_ = false;
        if (th_.joinable()) th_.join();
    }

private:
    void loop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // 1 ms timer resolution (the 2 ms polls would otherwise last a 15.6 ms timer tick) and Pro Audio
        // scheduling, so neither the encoders nor anything else delays the capture into a gap.
        timeBeginPeriod(1);
        DWORD task = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        std::string last_err;
        while (run_) {
            std::string why;
            capture(&why);   // returns on error or stop
            if (!run_) break;
            if (why != last_err) logj("{\"event\":\"warning\",\"what\":\"audio capture: %s\"}", why.c_str());
            last_err = why;
            std::this_thread::sleep_for(std::chrono::seconds(1));   // e.g. no output device yet, or it changed
        }
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        timeEndPeriod(1);
        CoUninitialize();
    }
    void capture(std::string* why) {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> ac;
        ComPtr<IAudioCaptureClient> cc;
        ComPtr<IAudioEndpointVolume> vol;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(en.GetAddressOf()));
        if (FAILED(hr)) { *why = "device enumerator " + hr_hex(hr); return; }
        if (FAILED(hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) { *why = "no output device " + hr_hex(hr); return; }
        if (FAILED(hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac.GetAddressOf())))) {
            *why = "audio client " + hr_hex(hr);
            return;
        }
        // Loopback taps the mix before the device's master volume and mute: applied here, as the user set them.
        if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(vol.GetAddressOf()))))
            logj("{\"event\":\"warning\",\"what\":\"no endpoint volume: the Windows volume control won't apply\"}");
        // The Farstation speakers (farpoint-audio or a Virtual Audio Cable, the normal case): virtual, nothing to silence; its own mute
        // is the user's. Otherwise a real device: its speakers muted for the session (restored afterwards).
        bool virt = false;
        {
            LPWSTR id = nullptr;
            if (SUCCEEDED(dev->GetId(&id))) {
                virt = fp::FarstationAudio::endpoint(eRender) == id;
                CoTaskMemFree(id);
            }
        }
        logj("{\"event\":\"audio_device\",\"device\":\"%s\"}", virt ? "the Farstation speakers" : "the default output (real speakers muted)");
        BOOL was_muted = FALSE;
        float level = 1;
        VolumeEvents* events = nullptr;
        if (vol) {
            vol->GetMute(&was_muted);
            vol->GetMasterVolumeLevelScalar(&level);
            events = new VolumeEvents(level);
            vol->RegisterControlChangeNotify(events);
            if (!virt) vol->SetMute(TRUE, &kOwnChange);
        }
        struct Restore {
            IAudioEndpointVolume* v; VolumeEvents* e; BOOL m; bool virt;
            ~Restore() { if (v) { v->UnregisterControlChangeNotify(e); if (!virt) v->SetMute(m, &kOwnChange); e->Release(); } }
        } restore{vol.Get(), events, was_muted, virt};
        WAVEFORMATEX* fmt = nullptr;
        if (FAILED(hr = ac->GetMixFormat(&fmt))) { *why = "mix format " + hr_hex(hr); return; }
        struct Free { WAVEFORMATEX* f; ~Free() { CoTaskMemFree(f); } } free_fmt{fmt};
        bool is_float = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                        (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                         reinterpret_cast<WAVEFORMATEXTENSIBLE*>(fmt)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        bool is_s16 = !is_float && fmt->wBitsPerSample == 16;
        if (fmt->nSamplesPerSec != unsigned(fp::AUDIO_RATE) || !(is_float || is_s16) || fmt->nChannels < 1) {
            *why = "output device format " + std::to_string(fmt->nSamplesPerSec) + " Hz, " + std::to_string(fmt->wBitsPerSample) +
                   " bit: needs 48000 Hz (set it in Sound settings)";
            return;
        }
        // 100 ms of buffer: room, not delay (read as soon as data is there).
        if (FAILED(hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0, fmt, nullptr))) {
            *why = "loopback " + hr_hex(hr);
            return;
        }
        if (FAILED(hr = ac->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(cc.GetAddressOf())))) {
            *why = "capture client " + hr_hex(hr);
            return;
        }
        ac->Start();
        logj("{\"event\":\"audio_capture\",\"rate\":%lu,\"channels\":%u,\"format\":\"%s\"}", fmt->nSamplesPerSec,
             fmt->nChannels, is_float ? "float" : "s16");
        unsigned ch = fmt->nChannels;
        std::vector<float> acc;          // stereo frames waiting for a full chunk
        uint64_t acc_ts = 0, next_ts = 0;
        // The timeline: host time of the next captured sample, run on from the sample count and steered
        // gently (2 % of the difference per packet) toward WASAPI's timestamps, which follows a device clock
        // that drifts from QPC without passing on their jitter: Virtual Audio Cable's timer-driven packets
        // stamped up to a few ms off, and each step over 1 ms became a gap of silence at the client (a pop
        // every few seconds) when chunk times were re-anchored to every packet.
        double run_ts = 0;
        bool disc = true;
        float gain = 1;                  // master volume applied to the previous packet (ramped from there)
        while (run_) {
            UINT32 avail = 0;
            if (FAILED(hr = cc->GetNextPacketSize(&avail))) { *why = "capture " + hr_hex(hr); break; }
            if (!avail) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); continue; }
            BYTE* data;
            UINT32 frames;
            DWORD flags;
            UINT64 qpc100 = 0;
            if (FAILED(hr = cc->GetBuffer(&data, &frames, &flags, nullptr, &qpc100))) { *why = "capture " + hr_hex(hr); break; }
            uint64_t ts = qpc100 * 100;   // QPC position in 100 ns units
            float target = 1;
            if (vol) {
                bool muted = events->user_mute;
                if (virt) {
                    BOOL m = FALSE;
                    vol->GetMute(&m);
                    muted = m;
                    events->remute = false;
                } else if (events->remute.exchange(false)) {
                    vol->SetMute(TRUE, &kOwnChange);
                }
                float db = 0, scalar = 1;
                vol->GetMasterVolumeLevel(&db);
                vol->GetMasterVolumeLevelScalar(&scalar);
                target = muted || scalar <= 0 ? 0.f : std::pow(10.f, db / 20.f);
            }
            // A gap (nothing played for a while: loopback delivers nothing) or a step back: new timeline.
            // WASAPI's discontinuity flag alone is not one: it is also set when a playing application hiccups,
            // with the data running on in time (no timestamp step), and breaking the timeline there is what
            // made the client click. Small timestamp jitter isn't either: chunk times run on from the samples.
            bool flagged = flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY;
            bool gap = next_ts && ts > next_ts + 40000000ull, back = next_ts && ts + 40000000ull < next_ts;
            disc_flagged += flagged;   // (counted, for the log)
            if (gap || back || !next_ts) {
                if (next_ts) {
                    discontinuities++;
                    disc_gaps += gap;
                    disc_back += back;
                    int64_t step = (int64_t(ts) - int64_t(next_ts)) / 1000;
                    if (std::llabs(step) > std::llabs(disc_max_us.load())) disc_max_us = step;
                }
                acc.clear();
                disc = true;
                run_ts = double(ts);
            } else {
                run_ts += (double(ts) - run_ts) * 0.02;
            }
            if (acc.empty()) acc_ts = uint64_t(run_ts);
            for (UINT32 i = 0; i < frames; ++i) {
                float l = 0, r = 0;
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    if (is_float) {
                        const float* s = reinterpret_cast<const float*>(data) + size_t(i) * ch;
                        l = s[0]; r = ch > 1 ? s[1] : s[0];
                    } else {
                        const int16_t* s = reinterpret_cast<const int16_t*>(data) + size_t(i) * ch;
                        l = s[0] / 32768.f; r = (ch > 1 ? s[1] : s[0]) / 32768.f;
                    }
                }
                float g = gain + (target - gain) * float(i + 1) / float(frames);   // no clicks on a change
                acc.push_back(l * g);
                acc.push_back(r * g);
            }
            gain = target;
            volume = gain;
            cc->ReleaseBuffer(frames);
            next_ts = ts + uint64_t(frames) * 1000000000ull / fp::AUDIO_RATE;
            run_ts += double(frames) * 1e9 / fp::AUDIO_RATE;
            size_t per = size_t(fp::AUDIO_FRAME) * 2, off = 0;
            while (acc.size() - off >= per) {
                cb_(acc.data() + off, acc_ts, disc);
                disc = false;
                off += per;
                acc_ts += uint64_t(fp::AUDIO_FRAME) * 1000000000ull / fp::AUDIO_RATE;
            }
            acc.erase(acc.begin(), acc.begin() + long(off));
        }
        ac->Stop();
    }

    Chunk cb_;
    std::atomic<bool> run_{false};
    std::thread th_;
};

// Session audio: loopback chunks, Opus-encoded, one datagram each to the client's UDP port.
// Outlives its session while a lost session lingers (paused: capture and the local mute go on, nothing is
// sent), so a resumed session continues where it was.
struct AudioSender {
    LoopbackCapture capture;
    OpusEncoder* enc = nullptr;
    int udp = -1;                  // its own socket: the session's goes away with the session
    std::mutex dest_m;
    sockaddr_in dest{};            // under dest_m
    bool paused = true;            // under dest_m: until send_to()
    bool reset = false;            // under dest_m: fresh encoder state + discontinuity on the next chunk
    fp::MediaKey key;              // under dest_m: the current session's media key (applied on reset)
    fp::MediaCipher cipher;        // capture thread only
    uint32_t seq = 0;
    uint64_t tick = 0, bytes = 0, packets = 0, send_errors = 0;
    AudioSender() { udp = int(socket(AF_INET, SOCK_DGRAM, 0)); }
    ~AudioSender() {
        capture.stop();
        if (enc) opus_encoder_destroy(enc);
        if (udp >= 0) fp::close_socket(udp);
    }
    void send_to(const sockaddr_in& d, const fp::MediaKey& k) {   // (re)start sending to a client
        std::lock_guard<std::mutex> l(dest_m);
        dest = d;
        key = k;
        paused = false;
        reset = true;
    }
    void pause() {
        std::lock_guard<std::mutex> l(dest_m);
        paused = true;
    }
    // Runs on the capture thread, once per 5 ms chunk.
    void chunk(const float* pcm, uint64_t ts, bool disc) {
        sockaddr_in to;
        {
            std::lock_guard<std::mutex> l(dest_m);
            if (paused) return;
            if (reset) {
                reset = false;
                opus_encoder_ctl(enc, OPUS_RESET_STATE);
                cipher.set_key(key, true);
                seq = 0;
                disc = true;
            }
            to = dest;
        }
        uint8_t pkt[fp::MAX_DATAGRAM];
        auto* h = reinterpret_cast<fp::AudioHeader*>(pkt);
        int n = opus_encode_float(enc, pcm, fp::AUDIO_FRAME, pkt + sizeof *h, int(sizeof pkt - sizeof *h - fp::MEDIA_TAG));
        if (n < 0) return;
        h->magic = fp::AUDIO_MAGIC;
        h->version = uint8_t(fp::PROTO_VERSION);
        h->channels = uint8_t(fp::AUDIO_CHANNELS);
        h->samples = uint16_t(fp::AUDIO_FRAME);
        h->seq = seq++;
        h->flags = (disc ? uint32_t(fp::AF_DISCONTINUITY) : 0u) | (cipher.on() ? uint32_t(fp::AF_ENCRYPTED) : 0u);
        h->host_ts_ns = ts;
        if (cipher.on()) {
            uint8_t tail[8];
            fp::audio_nonce_tail(h->seq, tail);
            if (!cipher.seal(tail, pkt, sizeof *h, pkt + sizeof *h, size_t(n))) return;
            n += int(fp::MEDIA_TAG);
        }
        if (sendto(SOCKET(udp), reinterpret_cast<const char*>(pkt), int(sizeof *h + size_t(n)), 0,
                   reinterpret_cast<const sockaddr*>(&to), sizeof to) < 0)
            send_errors++;
        packets++;
        bytes += sizeof *h + size_t(n);
        uint64_t now = fp::mono_ns();
        if (!tick) tick = now;
        if (now - tick >= 1000000000ull) {
            double span = double(now - tick) / 1e9;
            logj("{\"kind\":\"host_audio\",\"packets\":%llu,\"kbps\":%.0f,\"send_errors\":%llu,\"discontinuities\":%llu,"
                 "\"disc_flagged\":%llu,\"disc_gaps\":%llu,\"disc_back\":%llu,\"disc_max_ms\":%.1f,\"volume_db\":%.1f}",
                 (unsigned long long)packets, double(bytes) * 8 / 1000 / span, (unsigned long long)send_errors,
                 (unsigned long long)capture.discontinuities.exchange(0), (unsigned long long)capture.disc_flagged.exchange(0),
                 (unsigned long long)capture.disc_gaps.exchange(0), (unsigned long long)capture.disc_back.exchange(0),
                 double(capture.disc_max_us.exchange(0)) / 1000.0,
                 capture.volume.load() > 0 ? 20 * std::log10(double(capture.volume.load())) : -999.0);
            tick = now;
            bytes = packets = send_errors = 0;
        }
    }
};

// ---------------------------------------------------------------- pairing state

std::string pairing_code(const std::string& dir, bool renew = false) {
    return fp::load_or_create_pairing_code(dir + "\\pairing-code", renew);
}

struct PairedClient { std::string fpr, name; };
std::vector<PairedClient> load_clients(const std::string& dir) {
    std::vector<PairedClient> v;
    std::istringstream is(fp::read_file(dir + "\\clients"));
    for (std::string line; std::getline(is, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t sp = line.find(' ');
        if (line.empty() || line[0] == '#' || sp == std::string::npos) continue;
        v.push_back({line.substr(0, sp), line.substr(sp + 1)});
    }
    return v;
}
bool save_clients(const std::string& dir, const std::vector<PairedClient>& v) {
    std::string text = "# Farpoint clients paired with this host: <certificate SHA-256> <name>\n";
    for (auto& c : v) text += c.fpr + " " + c.name + "\n";
    return fp::write_file(dir + "\\clients", text, 0600);
}
const PairedClient* find_client(const std::vector<PairedClient>& v, const std::string& fpr) {
    for (auto& c : v) if (c.fpr == fpr) return &c;
    return nullptr;
}

std::string host_name() {
    char hn[256] = "farpoint-host";
    DWORD n = sizeof hn;
    if (!GetComputerNameExA(ComputerNamePhysicalDnsHostname, hn, &n)) gethostname(hn, sizeof hn);
    return hn;
}

// The MAC address of the interface this host uses to reach `to` (the client's Wake-on-LAN), or "-".
std::string mac_toward(in_addr to) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in d{};
    d.sin_family = AF_INET;
    d.sin_port = htons(9);
    d.sin_addr = to;
    sockaddr_in local{};
    int ll = sizeof local;
    bool ok = s != INVALID_SOCKET && connect(s, reinterpret_cast<sockaddr*>(&d), sizeof d) == 0 &&
              getsockname(s, reinterpret_cast<sockaddr*>(&local), &ll) == 0;
    if (s != INVALID_SOCKET) closesocket(s);
    if (!ok) return "-";
    ULONG size = 16384;
    std::vector<uint8_t> buf(size);
    auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr,
                             aa, &size) != NO_ERROR)
        return "-";
    for (auto* a = aa; a; a = a->Next)
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            auto* sa = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            if (sa->sin_family != AF_INET || sa->sin_addr.s_addr != local.sin_addr.s_addr || a->PhysicalAddressLength != 6) continue;
            char mac[18];
            std::snprintf(mac, sizeof mac, "%02x:%02x:%02x:%02x:%02x:%02x", a->PhysicalAddress[0], a->PhysicalAddress[1],
                          a->PhysicalAddress[2], a->PhysicalAddress[3], a->PhysicalAddress[4], a->PhysicalAddress[5]);
            return mac;
        }
    return "-";
}

std::atomic<const char*> g_host_state{"idle"};
int g_disc = -1;
const fp::Identity* g_id = nullptr;
int g_port = 0;
SSL_CTX* g_tls = nullptr;

void answer_discovery() {
    char buf[512];
    for (;;) {
        sockaddr_in from{};
        int fl = sizeof from;
        u_long avail = 0;
        if (ioctlsocket(SOCKET(g_disc), FIONREAD, &avail) != 0 || avail == 0) return;
        int n = recvfrom(SOCKET(g_disc), buf, sizeof buf - 1, 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) return;
        fp::Msg m = fp::parse_msg(std::string(buf, size_t(n)));
        if (m.type != "FARPOINT_DISCOVER") continue;
        std::string reply = "FARPOINT_HOST v=" + std::to_string(fp::PROTO_VERSION) + " name=" + host_name() +
                            " key=" + g_id->fingerprint + " mac=" + mac_toward(from.sin_addr) + " port=" +
                            std::to_string(g_port) + " state=" + g_host_state.load() + " os=windows";
        sendto(SOCKET(g_disc), reply.data(), int(reply.size()), 0, reinterpret_cast<sockaddr*>(&from), fl);
    }
}

void handle_pair(fp::TlsConn& conn, const fp::Msg& m, const std::string& peer_s, in_addr peer, const HostConfig& cfg) {
    std::string code = pairing_code(cfg.state_dir);
    std::string name = m.get("name", "unnamed");
    for (char& c : name) if (c == '\n' || c == '\r') c = ' ';
    std::string want = fp::pairing_proof(code, "client", g_id->fingerprint, conn.peer_fingerprint);
    if (code.empty() || !fp::proof_equal(want, m.get("proof"))) {
        logj("{\"event\":\"pairing_failed\",\"peer\":\"%s\",\"name\":\"%s\"}", peer_s.c_str(), name.c_str());
        Sleep(2000);   // no fast guessing
        conn.write_all("BYE reason=pairing_failed\n");
        return;
    }
    std::vector<PairedClient> clients = load_clients(cfg.state_dir);
    if (!find_client(clients, conn.peer_fingerprint)) clients.push_back({conn.peer_fingerprint, name});
    if (!save_clients(cfg.state_dir, clients)) {
        conn.write_all("BYE reason=host_error\n");
        logj("{\"event\":\"error\",\"what\":\"cannot write the paired clients\"}");
        return;
    }
    conn.write_all("PAIRED name=" + host_name() + " mac=" + mac_toward(peer) + " proof=" +
                   fp::pairing_proof(code, "host", g_id->fingerprint, conn.peer_fingerprint) + "\n");
    logj("{\"event\":\"paired\",\"peer\":\"%s\",\"name\":\"%s\",\"client_key\":\"%s\"}", peer_s.c_str(), name.c_str(),
         fp::short_fingerprint(conn.peer_fingerprint).c_str());
}

// COMMAND action=shutdown|restart [force=1] from the machine chooser.
void handle_command(fp::TlsConn& conn, const fp::Msg& m, const std::string& peer_s) {
    std::string action = m.get("action");
    const char* sw = action == "shutdown" ? "/s" : action == "restart" ? "/r" : nullptr;
    if (!sw) {
        conn.write_all("DONE ok=0 what=unknown%20command\n");
        return;
    }
    bool force = m.num("force", 0) != 0;
    logj("{\"event\":\"command\",\"peer\":\"%s\",\"action\":\"%s\",\"force\":%s}", peer_s.c_str(), action.c_str(),
         force ? "true" : "false");
    conn.write_all("DONE ok=1\n");
    conn.close();
    std::string cmd = std::string("shutdown ") + sw + " /t 0" + (force ? " /f" : "");
    if (std::system(cmd.c_str()) != 0) logj("{\"event\":\"error\",\"what\":\"%s failed\"}", cmd.c_str());
}

// ---------------------------------------------------------------- sockets

int poll_sockets(std::vector<WSAPOLLFD>& p, int ms) { return WSAPoll(p.data(), ULONG(p.size()), ms); }
WSAPOLLFD pfd(int s) {
    WSAPOLLFD p{};
    p.fd = SOCKET(s);
    p.events = POLLRDNORM;
    return p;
}

// A connection after its TLS handshake from a paired client, with its first line read.
struct Incoming {
    std::unique_ptr<fp::TlsConn> conn;
    sockaddr_in peer{};
    std::string first;
};

// Virtual monitors connected while no session runs (kept, see HostConfig::keep_monitors): the EDID on
// each output. A session whose monitors are the same takes them as they are: nothing re-plugged, so
// Windows keeps the arrangement and window placement.
struct Kept {
    bool active = false;
    std::vector<std::vector<uint8_t>> edids;   // index: output
};
Kept g_kept;

// Lingering: a session lost without a goodbye (network drop, client crash, 3 s of silence) keeps its
// virtual monitors (kept, whatever --keep-monitors says) for cfg.linger_s, and its audio (paused: the
// capture and the local mute go on). The same client reconnecting with the same monitors resumes: nothing
// re-plugged, audio continues. Afterwards the monitors stay or go as --keep-monitors says.
struct Linger {
    bool active = false;
    in_addr peer{};
    std::string key;               // the client's monitors (modes, identities): resume only on a match
    std::unique_ptr<AudioSender> audio;
    uint64_t since_ns = 0, deadline_ns = 0;
};
Linger g_linger;

std::string monitors_key(const std::vector<fp::Msg>& monitors) {
    std::string k;
    for (auto& m : monitors)
        k += m.get("index") + " " + m.get("w") + "x" + m.get("h") + " " + m.get("modeline") + " " + m.get("edid") + ";";
    return k;
}

// <state>\monitors: the last session's virtual monitors, one EDID (hex) per line, by output.
void save_layout(const HostConfig& cfg, const std::vector<std::vector<uint8_t>>& edids) {
    static const char* hx = "0123456789abcdef";
    std::string text;
    for (auto& e : edids) {
        for (uint8_t b : e) { text += hx[b >> 4]; text += hx[b & 15]; }
        text += "\n";
    }
    fp::write_file(cfg.state_dir + "\\monitors", text, 0600);
}
// <state>\drift: each client's clock drift against this PC's (ppm, the client monitor's true period over its
// nominal one), one "<key fingerprint> <ppm>" per line.
double load_drift(const HostConfig& cfg, const std::string& fpr, bool* found) {
    *found = false;
    std::istringstream is(fp::read_file(cfg.state_dir + "\\drift"));
    for (std::string k; is >> k;) {
        double ppm = 0;
        if (!(is >> ppm)) break;
        if (k == fpr && std::isfinite(ppm) && std::fabs(ppm) <= kDriftKeepMaxPpm) { *found = true; return ppm; }
    }
    return 0;
}
void save_drift(const HostConfig& cfg, const std::string& fpr, double ppm) {
    if (fpr.empty() || !std::isfinite(ppm) || std::fabs(ppm) > kDriftKeepMaxPpm) return;
    std::istringstream is(fp::read_file(cfg.state_dir + "\\drift"));
    std::string text;
    for (std::string k; is >> k;) {
        double v = 0;
        if (!(is >> v)) break;
        if (k != fpr) text += k + " " + std::to_string(v) + "\n";
    }
    char line[64];
    std::snprintf(line, sizeof line, " %.2f\n", ppm);
    fp::write_file(cfg.state_dir + "\\drift", text + fpr + line, 0600);
}
std::vector<std::vector<uint8_t>> load_layout(const HostConfig& cfg) {
    std::vector<std::vector<uint8_t>> v;
    std::istringstream is(fp::read_file(cfg.state_dir + "\\monitors"));
    for (std::string line; std::getline(is, line) && v.size() < FP_IDD_MAX_OUTPUTS;) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.size() != 256) break;
        std::vector<uint8_t> e(128);
        for (size_t i = 0; i < 128; ++i) e[i] = uint8_t(std::stoi(line.substr(2 * i, 2), nullptr, 16));
        v.push_back(e);
    }
    return v;
}
unsigned edid_width(const std::vector<uint8_t>& e) { return e.size() >= 59 ? unsigned(e[56] | (e[58] >> 4) << 8) : 1920; }

// Connects the saved layout (host start: a headless PC gets its displays at boot, sign-in screen included),
// or takes over monitors still connected from the host's last run.
void keep_at_start(const HostConfig& cfg) {
    if (cfg.keep_monitors == "never") return;
    fp::IddControl idd;
    std::string why;
    fp_idd_info info{};
    if (!idd.open(&why) || !idd.info(info) || !info.adapter_ready || info.version != FP_IDD_VERSION) return;
    auto layout = load_layout(cfg);
    if (layout.empty()) return;
    bool connected = true;
    for (size_t i = 0; i < layout.size(); ++i) connected = connected && (info.connected_mask >> i & 1);
    std::string real = fp::IddControl::physical_monitor();
    if (connected) {
        g_kept = {true, layout};
        logj("{\"event\":\"monitors_kept\",\"why\":\"still connected (host restarted)\",\"outputs\":%zu}", layout.size());
        return;
    }
    if (cfg.keep_monitors == "auto" && !real.empty()) {
        logj("{\"event\":\"monitors_not_kept\",\"why\":\"real monitor: %s\"}", real.c_str());
        return;
    }
    std::vector<unsigned> outs, widths;
    for (size_t i = 0; i < layout.size(); ++i) {
        if (!idd.connect(unsigned(i), layout[i])) {
            logj("{\"event\":\"error\",\"what\":\"keeping virtual monitor %zu: %s\"}", i, idd.last_error().c_str());
            return;
        }
        outs.push_back(unsigned(i));
        widths.push_back(edid_width(layout[i]));
    }
    g_kept = {true, layout};
    follow_input_desktop();
    logj("{\"event\":\"monitors_kept\",\"why\":\"host start\",\"outputs\":%zu,\"what\":\"%s\"}", layout.size(),
         idd.arrange(outs, widths, layout, 8000).c_str());
}

// Kept monitors while a real one is connected (auto): they go, and Windows returns to its own layout.
void check_kept(const HostConfig& cfg) {
    if (g_linger.active) {
        if (fp::mono_ns() < g_linger.deadline_ns) return;   // (the monitors stay while it lingers)
        g_linger.audio.reset();   // capture stops, the local speakers return
        g_linger.active = false;
        logj("{\"event\":\"linger_end\",\"why\":\"no reconnect within %d s\"}", cfg.linger_s);
        if (g_kept.active && cfg.keep_monitors == "never") {
            fp::IddControl idd;
            std::string why;
            if (idd.open(&why))
                for (size_t i = 0; i < g_kept.edids.size(); ++i) idd.disconnect(unsigned(i));
            g_kept.active = false;
            logj("{\"event\":\"monitors_released\",\"why\":\"--keep-monitors never\"}");
            return;
        }
    }
    if (!g_kept.active || cfg.keep_monitors != "auto") return;
    std::string real = fp::IddControl::physical_monitor();
    if (real.empty()) return;
    fp::IddControl idd;
    std::string why;
    if (idd.open(&why))
        for (size_t i = 0; i < g_kept.edids.size(); ++i) idd.disconnect(unsigned(i));
    g_kept.active = false;
    logj("{\"event\":\"monitors_released\",\"why\":\"real monitor: %s\"}", real.c_str());
}

void handle_msg(Session& sess, Input& in, const fp::Msg& m) {
    if (m.type == "KEY") in.key(int(m.num("code")), int(m.num("value")));
    else if (m.type == "REL") in.rel(int(m.num("dx")), int(m.num("dy")));
    else if (m.type == "WHEEL") in.wheel(int(m.num("v")), int(m.num("h")));
    else if (m.type == "PING") send_ctrl(sess, "PONG t=" + m.get("t") + " h=" + std::to_string(fp::mono_ns()));
    else if (m.type == "KEYFRAME") {
        for (auto& s : sess.streams)
            if (s->id == int(m.num("stream", -1))) { s->want_key = true; s->cv.notify_one(); }
        logj("{\"event\":\"keyframe_request\",\"stream\":%lld,\"reason\":\"%s\"}", m.num("stream", -1), m.get("reason").c_str());
    } else if (m.type == "RELEASE_ALL") in.release_all(m.get("reason", "client").c_str());
    else if (m.type == "PHASE") {
        if (sess.penv) phase_on_report(sess.pl, *sess.penv, int(m.num("stream", -1)), double(m.num("adjust_us")));
    } else if (m.type == "STATS") {
        PhaseStats ps;
        ps.has_presented = !m.get("presented").empty();
        ps.presented = double(m.num("presented"));
        ps.has_late = !m.get("flips_missed").empty();
        ps.late = uint64_t(m.num("flips_missed") + m.num("late_drops"));
        ps.has_phase = !m.get("phase_ms_p50").empty();
        ps.phase_ms_p50 = ps.has_phase ? std::atof(m.get("phase_ms_p50").c_str()) : 0;
        if (sess.penv) phase_on_stats(sess.pl, *sess.penv, int(m.num("stream", -1)), ps);
        std::string line = "{\"kind\":\"client_stream\"";
        for (auto& [k, v] : m.kv) line += ",\"" + k + "\":" + (v.find_first_not_of("-.0123456789") == std::string::npos && !v.empty() ? v : "\"" + v + "\"");
        logj("%s}", line.c_str());
    } else if (m.type == "BYE") {
        logj("{\"event\":\"bye\",\"reason\":\"%s\"}", m.get("reason").c_str());
        sess.active = false;
    }
}

// The phase lock's view of a Windows session (see phase_lock.h).
struct WinPhaseEnv : PhaseEnv {
    Session& s;
    fp::IddControl& idd;
    fp::IddStateView* view = nullptr;   // once the control loop has one
    WinPhaseEnv(Session& s_, fp::IddControl& idd_) : s(s_), idd(idd_) {}
    uint64_t now_ns() override { return fp::mono_ns(); }
    int64_t qpc() override { LARGE_INTEGER q; QueryPerformanceCounter(&q); return q.QuadPart; }
    bool fullscreen() override { return fullscreen_busy(); }
    bool fullscreen_drift() override { return s.cfg && s.cfg->fullscreen_drift; }
    bool committed_rate(uint32_t& num, uint32_t& den) override {
        return view && !s.streams.empty() && s.streams[0]->idd_output >= 0 &&
               view->refresh(unsigned(s.streams[0]->idd_output), num, den);
    }
    bool set_rate(uint32_t num, uint32_t den) override {
        bool ok = true;
        for (auto& st : s.streams)
            if (st->idd_output >= 0) ok = idd.set_vsync(unsigned(st->idd_output), num, den) && ok;
        return ok;
    }
    void save_drift(double ppm) override { if (s.cfg && s.ctrl) ::save_drift(*s.cfg, s.ctrl->peer_fingerprint, ppm); }
    int game_stream() override {
        HWND w = GetForegroundWindow();
        HMONITOR m = w ? MonitorFromWindow(w, MONITOR_DEFAULTTONULL) : nullptr;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof mi;
        if (!m || !GetMonitorInfoW(m, &mi)) return -1;
        for (size_t k = 0; k < idd.gdi_names.size() && k < s.streams.size(); ++k)
            if (idd.gdi_names[k] == mi.szDevice) return s.streams[k]->id;
        return -1;
    }
    void log(const std::string& json) override { logj("%s", json.c_str()); }
};

// The Farstation speakers and microphone (farpoint-audio, else Virtual Audio Cable): makes them the defaults
// and opens the microphone's output (g_mic). At the host's start, and again at a session's start while there
// is no microphone: after installing Virtual Audio Cable and restarting, the service started before the
// cable's endpoints were there, and every session went without a microphone until the service was restarted
// (a test PC, 2026-12-11). Main thread (COM initialized).
void open_farstation_audio() {
    std::string setup, why;
    fp::AudioEndpoints eps = fp::FarstationAudio::find(&setup);
    if (eps.backend == "farpoint-audio") {
        auto d = std::make_unique<fp::DriverMic>();
        if (d->open(&why)) g_mic = std::move(d);
    } else if (eps.backend == "vac" && !eps.mic.empty()) {
        auto v = std::make_unique<fp::VacMic>();
        if (v->open(eps.mic_feed, eps.mic, &why)) g_mic = std::move(v);
    } else {
        why = eps.backend.empty() ? "no Farstation audio devices (farpoint-audio or Virtual Audio Cable)"
                                  : "Virtual Audio Cable: no cable 2 (the microphone needs two cables)";
    }
    logj("{\"event\":\"audio_devices\",\"backend\":\"%s\",\"setup\":\"%s\",\"defaults\":\"%s\",\"microphone\":\"%s\"}",
         eps.backend.empty() ? "none" : eps.backend.c_str(), setup.c_str(), fp::FarstationAudio::make_default().c_str(),
         g_mic ? (g_mic->device() + ": " + g_mic->format()).c_str() : why.c_str());
}

// Serves one client until it leaves, the connection is lost, or it connects again (then in `next`).
void run_session(fp::TlsConn& ctrl, const sockaddr_in& peer, const HostConfig& cfg, int ls, Incoming& next,
                 const std::string& pre) {
    Session sess;
    sess.ctrl = &ctrl;
    sess.cfg = &cfg;
    char peer_s[64];
    inet_ntop(AF_INET, &peer.sin_addr, peer_s, sizeof peer_s);
    uint64_t session_id = fp::mono_ns() & 0xFFFFFFFFFFull;
    logj("{\"event\":\"connect\",\"peer\":\"%s\",\"session\":\"%llx\"}", peer_s, (unsigned long long)session_id);

    // --- handshake ---
    fp::LineReader rd;
    rd.feed(pre.data(), pre.size());
    std::vector<fp::Msg> monitors;
    fp::Msg hello;
    bool ready = false;
    char buf[4096];
    auto take = [&](const std::string& line) {
        fp::Msg m = fp::parse_msg(line);
        if (m.type == "HELLO") hello = m;
        else if (m.type == "MONITOR") monitors.push_back(m);
        else if (m.type == "READY") ready = true;
        return m;
    };
    for (std::string line; !ready && rd.next(line);) take(line);
    while (!ready && !g_stop) {
        long long n = ctrl.read(buf, sizeof buf);
        if (n == -2) {
            if (fp::wait_socket(ctrl.fd, false, 10000) <= 0) { logj("{\"event\":\"error\",\"what\":\"handshake timeout\"}"); return; }
            continue;
        }
        if (n <= 0) return;
        rd.feed(buf, size_t(n));
        for (std::string line; rd.next(line);)
            if (take(line).type == "PAIR") { handle_pair(ctrl, fp::parse_msg(line), peer_s, peer.sin_addr, cfg); return; }
    }
    if (hello.num("version") != fp::PROTO_VERSION) {
        ctrl.write_all("BYE reason=version\n");
        logj("{\"event\":\"error\",\"what\":\"protocol version %lld\"}", hello.num("version"));
        return;
    }
    // Virtual monitors (farpoint-idd) when the driver is there: each client monitor gets its own, with that
    // monitor's identity and mode. Otherwise Windows' own displays, through Desktop Duplication.
    fp::IddControl idd;
    WinPhaseEnv penv(sess, idd);
    sess.penv = &penv;
    std::string idd_why;
    fp_idd_info idd_info{};
    bool virt = idd.open(&idd_why) && idd.info(idd_info) && idd_info.adapter_ready && idd_info.version == FP_IDD_VERSION;
    if (!virt && idd.ok())
        idd_why = idd_info.version != FP_IDD_VERSION && idd_info.adapter_ready
                      ? "driver version " + std::to_string(idd_info.version) + ", host needs " + std::to_string(FP_IDD_VERSION) + ": reinstall the driver"
                      : "adapter not ready: " + std::string(idd_info.last_error);
    std::vector<Display> displays;
    if (!virt) {
        displays = list_displays();
        logj("{\"event\":\"warning\",\"what\":\"no virtual monitors (%s): streaming Windows' displays\"}", idd_why.c_str());
        if (displays.empty()) {
            ctrl.write_all("BYE reason=no-driver\n");   // (the client retries)
            logj("{\"event\":\"error\",\"what\":\"no displays on the desktop\"}");
            return;
        }
    }

    sess.udp = int(socket(AF_INET, SOCK_DGRAM, 0));
    int sndbuf = 4 << 20;
    setsockopt(SOCKET(sess.udp), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof sndbuf);
    // A known port: the client's microphone packets come back to it, along the video's path (a stateful
    // firewall sees replies).
    sockaddr_in any_addr{};
    any_addr.sin_family = AF_INET;
    bind(SOCKET(sess.udp), reinterpret_cast<sockaddr*>(&any_addr), sizeof any_addr);
    sockaddr_in bound{};
    int bound_len = sizeof bound;
    getsockname(SOCKET(sess.udp), reinterpret_cast<sockaddr*>(&bound), &bound_len);
    int udp_port = ntohs(bound.sin_port);
    sess.dest.sin_family = AF_INET;
    sess.dest.sin_port = htons(uint16_t(hello.num("udp_port")));
    std::string udp_addr = hello.get("udp_addr", peer_s);   // the client names its own address (NAT)
    inet_pton(AF_INET, udp_addr.c_str(), &sess.dest.sin_addr);

    Input input;
    PointerKeeper pointer(cfg.state_dir);
    uint64_t last_pointer_check = 0;
    if (hello.get("media") == "aes128gcm" && !fp::derive_media_key(ctrl, sess.media))
        logj("{\"event\":\"warning\",\"what\":\"media key export failed; media unencrypted\"}");
    ctrl.write_all("WELCOME version=" + std::to_string(fp::PROTO_VERSION) + " session=" + std::to_string(session_id) +
                   " media=" + (sess.media.on ? "aes128gcm" : "plain") + "\n");
    logj("{\"event\":\"media\",\"encrypted\":%s}", sess.media.on ? "true" : "false");
    // A lingering session of this client with the same monitors resumes (its audio continues); any other
    // session ends the linger (kept monitors are reused only where they match).
    std::string key = monitors_key(monitors);
    bool resume = g_linger.active && g_linger.peer.s_addr == peer.sin_addr.s_addr && g_linger.key == key;
    std::unique_ptr<AudioSender> audio;
    if (g_linger.active) {
        if (resume) audio = std::move(g_linger.audio);
        logj("{\"event\":\"%s\",\"after_s\":%.1f,\"audio\":%s}", resume ? "resume" : "linger_replaced",
             double(fp::mono_ns() - g_linger.since_ns) / 1e9, audio ? "true" : "false");
        g_linger.audio.reset();
        g_linger.active = false;
    }
    // Client monitor i: virtual monitor i, or Windows display i (both left to right).
    size_t n = virt ? std::min<size_t>(monitors.size(), FP_IDD_MAX_OUTPUTS) : std::min(monitors.size(), displays.size());
    for (size_t i = 0; i < n; ++i) {
        auto st = std::make_unique<Stream>();
        st->id = int(i);
        st->monitor = int(monitors[i].num("index", long(i)));
        st->cipher.set_key(sess.media, true);
        unsigned w, h, mhz;
        std::string source;
        if (virt) {
            fp::Modeline ml;
            if (!ml.parse(monitors[i].get("modeline"))) ml = fp::modeline_1080p60();
            uint8_t ident[128];
            bool has_ident = parse_edid_hex(monitors[i].get("edid"), ident);
            st->edid = fp::build_edid(unsigned(i), ml, has_ident ? ident : nullptr);
            st->mode_hz = double(ml.clock_khz) * 1000.0 / (double(ml.ht) * double(ml.vt));
            // An exact rate with a small numerator (the modeline's own overflows Windows' grid arithmetic
            // after about an hour of uptime), on a grid shared by the session's monitors (same T).
            uint32_t vnum = 0, vden = 0;
            if (cfg.phase_lock) {
                if (!sess.pl.qpf) {
                    LARGE_INTEGER f, q;
                    QueryPerformanceFrequency(&f);
                    QueryPerformanceCounter(&q);
                    sess.pl.qpf = f.QuadPart;
                    sess.pl.aligned_qpc = q.QuadPart;
                }
                bool kept = false;
                double kept_ppm = load_drift(cfg, ctrl.peer_fingerprint, &kept);
                double P0 = double(sess.pl.qpf) / st->mode_hz * (1 + kept_ppm * 1e-6);
                fp::rate_through(sess.pl.qpf, P0, sess.pl.aligned_qpc, vnum, vden,
                                 fp::safe_max_num(sess.pl.aligned_qpc, sess.pl.qpf));
                if (i == 0) {
                    sess.pl.on = true;
                    sess.pl.P_nom = double(sess.pl.qpf) / st->mode_hz;
                    sess.pl.P = P0;
                    sess.pl.P_set = double(vden) / double(vnum) * double(sess.pl.qpf);
                    if (kept) logj("{\"event\":\"phase_drift_kept\",\"drift_ppm\":%.2f,\"hz\":%.6f}", kept_ppm, double(vnum) / vden);
                }
            }
            bool same = g_kept.active && i < g_kept.edids.size() && g_kept.edids[i] == st->edid && (idd_info.connected_mask >> i & 1);
            if (same) {
                logj("{\"event\":\"monitor_reused\",\"output\":%zu}", i);   // kept, as it is: nothing re-plugged
            } else if (!idd.connect(unsigned(i), st->edid, vnum, vden)) {
                logj("{\"event\":\"error\",\"what\":\"virtual monitor %zu: %s\"}", i, idd.last_error().c_str());
                break;
            }
            st->idd_output = int(i);
            w = ml.hd; h = ml.vd; mhz = ml.edid_mhz();
            source = "virtual " + std::to_string(i);
        } else {
            st->display = displays[i];
            const RECT& r = st->display.rect;
            w = unsigned(r.right - r.left); h = unsigned(r.bottom - r.top); mhz = st->display.mhz;
            source = st->display.device.substr(4);
        }
        ctrl.write_all("STREAM id=" + std::to_string(st->id) + " output=" + std::to_string(i) + " monitor=" +
                       std::to_string(st->monitor) + " w=" + std::to_string(w) + " h=" + std::to_string(h) +
                       " mhz=" + std::to_string(mhz) + " codec=h264\n");
        logj("{\"event\":\"stream\",\"stream\":%d,\"source\":\"%s\",\"mode\":\"%ux%u@%.3f\",\"monitor\":%d,"
             "\"monitor_model\":\"%s\",\"client_mode\":\"%sx%s@%s\",\"dest\":\"%s:%lld\"}", st->id, source.c_str(), w, h,
             mhz / 1000.0, st->monitor, monitors[i].get("model").c_str(), monitors[i].get("w").c_str(),
             monitors[i].get("h").c_str(), monitors[i].get("mhz").c_str(), udp_addr.c_str(), hello.num("udp_port"));
        st->label = source;
        st->width = w;
        sess.streams.push_back(std::move(st));
    }
    for (auto& st : sess.streams) sess.pl.order.push_back(st->id);
    input.follow_desktop();
    if (virt) {   // kept monitors this session doesn't use go; the session's are the layout from now on
        for (size_t i = sess.streams.size(); g_kept.active && i < g_kept.edids.size(); ++i) idd.disconnect(unsigned(i));
        std::vector<std::vector<uint8_t>> edids;
        for (auto& st : sess.streams) edids.push_back(st->edid);
        if (!edids.empty()) save_layout(cfg, edids);
        g_kept.active = false;
    }
    if (virt && cfg.arrange) {   // only the virtual monitors on the desktop while the session runs
        std::vector<unsigned> outs, widths;
        std::vector<std::vector<uint8_t>> edids;
        for (auto& st : sess.streams) { outs.push_back(unsigned(st->idd_output)); widths.push_back(st->width); edids.push_back(st->edid); }
        if (!outs.empty()) logj("{\"event\":\"monitors\",\"what\":\"%s\"}", idd.arrange(outs, widths, edids, 5000).c_str());
    }
    {   // the Farstation devices still the defaults (something may have changed them since)
        std::string d = fp::FarstationAudio::make_default();
        if (d != "already the defaults") logj("{\"event\":\"audio_devices\",\"defaults\":\"%s\"}", d.c_str());
    }
    if (hello.get("audio") != "opus") audio.reset();
    if (hello.get("audio") == "opus" && !audio) {
        audio = std::make_unique<AudioSender>();
        int oerr = 0;
        audio->enc = opus_encoder_create(fp::AUDIO_RATE, fp::AUDIO_CHANNELS, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &oerr);
        if (!audio->enc) {
            logj("{\"event\":\"warning\",\"what\":\"no session audio: Opus encoder\"}");
            audio.reset();
        } else {
            opus_encoder_ctl(audio->enc, OPUS_SET_BITRATE(128000));
            AudioSender* a = audio.get();
            audio->capture.start([a](const float* pcm, uint64_t ts, bool disc) { a->chunk(pcm, ts, disc); });
        }
    }
    if (audio) {
        audio->send_to(sess.dest, sess.media);
        // sink_latency_us: what the client allows for the host side (the shared engine's period).
        ctrl.write_all("AUDIO codec=opus rate=" + std::to_string(fp::AUDIO_RATE) + " channels=" +
                       std::to_string(fp::AUDIO_CHANNELS) + " frame=" + std::to_string(fp::AUDIO_FRAME) +
                       " sink_latency_us=10000\n");
        logj("{\"event\":\"audio\",\"source\":\"wasapi_loopback\",\"codec\":\"opus\",\"frame_ms\":5,\"kbps\":128,"
             "\"resumed\":%s}", resume ? "true" : "false");
    }
    // Webcam: a virtual camera fed by Farstation's camera, if it has one (Windows 11). Farstation runs its
    // camera only while an application here takes pictures from the virtual one.
    std::unique_ptr<fp::CamSinkWin> cam;
    if (hello.get("cam") == "mjpeg") {
        cam = std::make_unique<fp::CamSinkWin>();
        Session* sp = &sess;
        std::string why;
        if (!cam->create([sp](bool on) {
                send_ctrl(*sp, on ? "CAM on=1 w=" + std::to_string(FP_CAM_W) + " h=" + std::to_string(FP_CAM_H) +
                                        " fps=" + std::to_string(FP_CAM_FPS)
                                  : std::string("CAM on=0"));
                logj("{\"event\":\"camera\",\"in_use\":%s}", on ? "true" : "false");
            }, [](const std::string& j) { logj("%s", j.c_str()); }, &why)) {
            logj("{\"event\":\"warning\",\"what\":\"no virtual camera: %s\"}", why.c_str());
            cam.reset();
        }
    }
    // Microphone: the Farstation microphone (farpoint-audio or Virtual Audio Cable) fed by Farstation's microphone, if it offers one.
    // Farstation captures only while an application here records (MIC on=1).
    fp::MediaKey mic_key;
    if (hello.get("mic") == "opus" && !g_mic) open_farstation_audio();   // not there at the host's start
    bool mic = hello.get("mic") == "opus" && g_mic && fp::derive_mic_key(ctrl, mic_key);
    if (mic) {
        ctrl.write_all("MIC port=" + std::to_string(udp_port) + " codec=opus rate=" + std::to_string(fp::AUDIO_RATE) +
                       " channels=" + std::to_string(fp::MIC_CHANNELS) + " frame=" + std::to_string(fp::MIC_FRAME) + "\n");
        logj("{\"event\":\"mic\",\"device\":\"%s\",\"port\":%d,\"format\":\"%s\"}", g_mic->device().c_str(), udp_port,
             g_mic->format().c_str());
    } else if (hello.get("mic") == "opus") {
        logj("{\"event\":\"warning\",\"what\":\"no microphone: %s\"}", g_mic ? "mic key" : "no Farstation microphone device");
    }
    ctrl.write_all("GO\n");
    g_host_state = "busy";
    // Microphone packets: from the client's address only, decrypted (the mic key), decoded into the ring;
    // MIC on/off follows applications recording from the microphone.
    std::thread mic_th;
    if (mic) {
        mic_th = std::thread([&sess, mic_key] {
            fp::MediaCipher cipher;
            cipher.set_key(mic_key, false);
            int oerr = 0;
            OpusDecoder* dec = opus_decoder_create(fp::AUDIO_RATE, fp::MIC_CHANNELS, &oerr);
            uint8_t pkt[fp::MAX_DATAGRAM];
            float pcm[fp::MIC_FRAME * 6];
            uint32_t next_seq = 0;
            bool have_seq = false;
            int on = -1;
            uint64_t tick = fp::mono_ns(), bad = 0, packets = 0;
            int64_t silence0 = g_mic->silence_frames();
            while (sess.active && !g_stop && dec) {
                int rec = g_mic->recording() ? 1 : 0;
                if (rec != on) {
                    on = rec;
                    g_mic->reset();
                    send_ctrl(sess, std::string("MIC on=") + (on ? "1" : "0"));
                    logj("{\"event\":\"mic\",\"in_use\":%s}", on ? "true" : "false");
                }
                WSAPOLLFD p{SOCKET(sess.udp), POLLRDNORM, 0};
                if (WSAPoll(&p, 1, 100) > 0) {
                    sockaddr_in from{};
                    int fl = sizeof from;
                    int n = recvfrom(SOCKET(sess.udp), reinterpret_cast<char*>(pkt), sizeof pkt, 0, reinterpret_cast<sockaddr*>(&from), &fl);
                    fp::AudioHeader h;
                    if (n >= int(sizeof h + fp::MEDIA_TAG) && from.sin_addr.s_addr == sess.dest.sin_addr.s_addr) {
                        std::memcpy(&h, pkt, sizeof h);
                        uint8_t tail[8];
                        fp::mic_nonce_tail(h.seq, tail);
                        size_t len = size_t(n) - sizeof h - fp::MEDIA_TAG;
                        if (h.magic != fp::MIC_MAGIC || !(h.flags & fp::AF_ENCRYPTED) || !cipher.open(tail, pkt, sizeof h, pkt + sizeof h, len)) {
                            bad++;
                        } else {
                            packets++;
                            int32_t delta = have_seq ? int32_t(h.seq - next_seq) : 0;
                            if (have_seq && delta < -8) {   // a new capture on Farstation (numbered from 0 again)
                                opus_decoder_ctl(dec, OPUS_RESET_STATE);
                                have_seq = false;
                                delta = 0;
                            }
                            if (delta >= 0) {
                                for (int32_t i = 0; i < delta && i < 3; ++i) {   // lost: Opus concealment
                                    int got = opus_decode_float(dec, nullptr, 0, pcm, fp::MIC_FRAME, 0);
                                    if (got > 0) g_mic->write(pcm, size_t(got));
                                }
                                int got = opus_decode_float(dec, pkt + sizeof h, int(len), pcm, fp::MIC_FRAME * 6, 0);
                                if (got > 0) g_mic->write(pcm, size_t(got));
                                next_seq = h.seq + 1;
                                have_seq = true;
                            }
                        }
                    }
                }
                uint64_t now = fp::mono_ns();
                if (now - tick >= 1000000000ull) {
                    tick = now;
                    int64_t sil = g_mic->silence_frames();
                    if (packets || bad)
                        logj("{\"kind\":\"host_mic\",\"packets\":%llu,\"rejected\":%llu,\"silence_ms\":%.1f,%s}", (unsigned long long)packets,
                             (unsigned long long)bad, double(sil - silence0) / (fp::AUDIO_RATE / 1000.0), g_mic->stats().c_str());
                    silence0 = sil;
                    packets = bad = 0;
                }
            }
            if (dec) opus_decoder_destroy(dec);
        });
    }
    for (auto& st : sess.streams) {
        st->cap_th = std::thread(capture_thread, std::ref(sess), std::ref(*st));
        st->enc_th = std::thread(encoder_thread, std::ref(sess), std::ref(*st));
    }

    // --- control loop ---
    for (std::string line; rd.next(line);) handle_msg(sess, input, fp::parse_msg(line));
    for (auto [code, value] : input.leds()) send_ctrl(sess, "LED code=" + std::to_string(code) + " value=" + std::to_string(value));
    uint64_t last_rx = fp::mono_ns(), last_desktop_check = 0, last_power_check = 0, last_twin_check = 0;
    bool lost = false, twin_returned = false;
    std::string lost_why;
    // Each virtual monitor's power (Windows switches it off when idle): sent to the client, which puts the
    // real monitor in standby rather than leaving the last (dimmed) frame on it. -1: not sent yet. Off only
    // after 2 s: Windows also takes the swap chain away for a moment on mode and desktop changes.
    fp::IddStateView idd_state;
    penv.view = &idd_state;
    std::vector<int> power(sess.streams.size(), -1);
    // Farstation's USB devices (remote USB, through usbip-win2), each on a connection of its own, for this session.
    fp::UsbHostWin usb([](const std::string& j) { logj("%s", j.c_str()); });
    std::vector<uint64_t> off_since(sess.streams.size(), 0);
    // The PC stays awake while a session runs (the remote user may sit idle; on Modern Standby PCs the
    // display turning off would otherwise mean standby, off the network). The display may still turn off.
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    // Someone is at Farstation: the displays wake (once, as input would; they may sleep again when idle).
    // Asleep, Windows composes nothing, and the session would start on monitors in standby.
    SetThreadExecutionState(ES_DISPLAY_REQUIRED);
    sess.pl.start_ns = fp::mono_ns();
    PhaseKick kick;
    if (sess.pl.on) kick.start(kAlignNs);
    while (sess.active && !g_stop) {
        uint64_t now_ns = fp::mono_ns();
        if (now_ns - last_rx > 3000000000ull) { lost = true; lost_why = "client silent for 3 s"; break; }
        if (virt && now_ns - last_power_check >= 250000000ull) {
            last_power_check = now_ns;
            for (size_t i = 0; i < sess.streams.size(); ++i) {
                Stream& st = *sess.streams[i];
                bool active = st.idd_output >= 0 && idd_state.active(unsigned(st.idd_output));
                if (active) off_since[i] = 0;
                else if (!off_since[i]) off_since[i] = now_ns;
                int on = active ? 1 : now_ns - off_since[i] >= 2000000000ull ? 0 : power[i];
                if (on < 0 || on == power[i]) continue;
                power[i] = on;
                send_ctrl(sess, "POWER stream=" + std::to_string(st.id) + " on=" + std::to_string(on));
                logj("{\"event\":\"output_power\",\"stream\":%d,\"output\":%d,\"on\":%s}", st.id, st.idd_output,
                     on ? "true" : "false");
                if (on) { st.want_key = true; st.cv.notify_one(); }   // a fresh picture as it wakes
            }
        }
        if (virt) phase_step(sess.pl, penv, input.buttons_held());
        // Safety net: a virtual monitor's physical twin plugged into this PC (the client normally ends the
        // session first, when its monitors disappear). Both at once would make Windows mix up their saved
        // layouts: the virtual one goes at once and the session ends.
        if (virt && now_ns - last_twin_check >= 1000000000ull) {
            last_twin_check = now_ns;
            for (auto& st : sess.streams) {
                std::string twin = st->idd_output >= 0 ? fp::IddControl::physical_twin(st->edid) : "";
                if (twin.empty()) continue;
                idd.disconnect(unsigned(st->idd_output));
                logj("{\"event\":\"physical_monitor_returned\",\"output\":%d,\"monitor\":\"%s\",\"action\":\"end session\"}",
                     st->idd_output, twin.c_str());
                twin_returned = true;
                break;
            }
            if (twin_returned) { ctrl.write_all("BYE reason=physical_monitor_returned\n"); break; }
            if (std::string c = fp::IddControl::detach_console(); !c.empty())   // the console plugged in mid-session
                logj("{\"event\":\"console\",\"what\":\"%s\"}", c.c_str());
        }
        if (fp::mono_ns() - last_desktop_check > 250000000ull) {   // sign-in screen, UAC prompt, back to the desktop
            last_desktop_check = fp::mono_ns();
            input.follow_desktop();
        }
        if (fp::mono_ns() - last_pointer_check > 1000000000ull) {   // no real mouse: keep the pointer shown
            last_pointer_check = fp::mono_ns();
            pointer.check();
        }
        std::vector<WSAPOLLFD> p = {pfd(ctrl.fd), pfd(ls), pfd(g_disc)};
        int r = poll_sockets(p, 50);
        for (auto [code, value] : input.leds())   // the desktop changed a lock key: light Farstation's keyboards
            send_ctrl(sess, "LED code=" + std::to_string(code) + " value=" + std::to_string(value));
        if (r < 0) break;
        if (p[2].revents & POLLRDNORM) answer_discovery();
        if (p[1].revents & POLLRDNORM) {   // a new connection while this session runs
            sockaddr_in np{};
            int pl = sizeof np;
            int c = int(accept(SOCKET(ls), reinterpret_cast<sockaddr*>(&np), &pl));
            if (c >= 0) {
                char np_s[64];
                inet_ntop(AF_INET, &np.sin_addr, np_s, sizeof np_s);
                if (np.sin_addr.s_addr != peer.sin_addr.s_addr) {
                    logj("{\"event\":\"busy\",\"peer\":\"%s\"}", np_s);
                    fp::close_socket(c);
                } else {
                    int one = 1;
                    setsockopt(SOCKET(c), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
                    auto conn = std::make_unique<fp::TlsConn>();
                    std::string why, first;
                    if (conn->handshake(g_tls, c, true, 2000, &why) && conn->peer_fingerprint == ctrl.peer_fingerprint &&
                        conn->read_line(first, 3000)) {
                        fp::Msg fm = fp::parse_msg(first);
                        if (fm.type == "USB") usb.add(std::move(conn), fm);
                        else if (fm.type == "CAM") { if (cam) cam->add_stream(std::move(conn)); }
                        else if (fm.type == "COMMAND") handle_command(*conn, fm, np_s);
                        else {
                            next.conn = std::move(conn);
                            next.peer = np;
                            next.first = first;
                            lost = true;
                            lost_why = "client reconnected";
                            break;
                        }
                    }
                }
            }
        }
        long long n;
        while ((n = ctrl.read(buf, sizeof buf)) > 0) {
            last_rx = fp::mono_ns();
            rd.feed(buf, size_t(n));
            for (std::string line; rd.next(line);) handle_msg(sess, input, fp::parse_msg(line));
        }
        if ((n == 0 || n == -1) && sess.active) {
            lost = true;
            lost_why = n == 0 ? "connection closed" : "connection error";
            break;
        }
    }
    usb.stop_all();   // Farstation's devices detached (it attaches them again after a reconnect)
    cam.reset();      // the virtual camera removed
    if (mic_th.joinable()) mic_th.join();
    g_host_state = "idle";
    SetThreadExecutionState(ES_CONTINUOUS);
    if (g_stop) ctrl.write_all("BYE reason=host_stopping\n");
    bool linger = lost && !g_stop && cfg.linger_s > 0 && !sess.streams.empty();
    if (lost) logj("{\"event\":\"connection_lost\",\"why\":\"%s\",\"linger_s\":%d}", lost_why.c_str(),
                   linger ? cfg.linger_s : 0);
    sess.active = false;
    input.release_all("session_end");
    pointer.leave(g_stop ? "host stopping" : "session end");
    // A stream thread stuck in a driver would hang the host here, and a hung host takes no new connection:
    // after 5 s it exits instead (the service starts it again).
    std::atomic<bool> joined{false};
    std::thread watchdog([&joined] {
        for (int i = 0; i < 50 && !joined; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (joined) return;
        logj("{\"event\":\"error\",\"what\":\"session threads stuck for 5 s: exiting (the service restarts the host)\"}");
        TerminateProcess(GetCurrentProcess(), 3);
    });
    for (auto& st : sess.streams) {
        st->cv.notify_all();
        if (st->cap_th.joinable()) st->cap_th.join();
        if (st->enc_th.joinable()) st->enc_th.join();
    }
    joined = true;
    watchdog.join();
    if (linger) {
        if (audio) audio->pause();
        g_linger.audio = std::move(audio);
        g_linger.active = true;
        g_linger.peer = peer.sin_addr;
        g_linger.key = key;
        g_linger.since_ns = fp::mono_ns();
        g_linger.deadline_ns = g_linger.since_ns + uint64_t(cfg.linger_s) * 1000000000ull;
    }
    audio.reset();
    // The virtual monitors stay (kept: the desktop keeps a display, the next session takes them as they are),
    // unless a real monitor is connected (auto), keeping is off or a monitor's twin came back; then they
    // leave. A lingering session keeps them in any case (until the linger ends).
    if (virt && !sess.streams.empty()) {
        std::string real = twin_returned ? "" : cfg.keep_monitors == "auto" ? fp::IddControl::physical_monitor() : "";
        bool keep = linger || (!twin_returned && (cfg.keep_monitors == "always" || (cfg.keep_monitors == "auto" && real.empty())));
        if (keep) {
            g_kept.active = true;
            g_kept.edids.clear();
            for (auto& st : sess.streams) g_kept.edids.push_back(st->edid);
            logj("{\"event\":\"monitors_kept\",\"why\":\"%s\",\"outputs\":%zu}", linger ? "lingering" : "session end",
                 g_kept.edids.size());
        } else {
            for (auto& st : sess.streams)
                if (st->idd_output >= 0) idd.disconnect(unsigned(st->idd_output));
            logj("{\"event\":\"monitors_released\",\"why\":\"%s\"}", twin_returned ? "physical twin returned"
                 : real.empty() ? "--keep-monitors never" : ("real monitor: " + real).c_str());
        }
    }
    fp::close_socket(sess.udp);
    logj("{\"event\":\"session_end\",\"session\":\"%llx\",\"lingering\":%s}", (unsigned long long)session_id,
         linger ? "true" : "false");
}

// %ProgramData%\Farpoint, created readable by SYSTEM and Administrators only (it holds the host key).
std::string default_state_dir() {
    char base[MAX_PATH] = "C:\\ProgramData";
    SHGetFolderPathA(nullptr, CSIDL_COMMON_APPDATA, nullptr, 0, base);
    return std::string(base) + "\\Farpoint";
}
bool make_state_dir(const std::string& dir) {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorA("D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)", SDDL_REVISION_1, &sd,
                                                              nullptr))
        return false;
    sa.lpSecurityDescriptor = sd;
    bool ok = CreateDirectoryA(dir.c_str(), &sa) || GetLastError() == ERROR_ALREADY_EXISTS;
    LocalFree(sd);
    return ok;
}

}  // namespace

// The arguments after argv[from], quoted for a command line.
std::wstring join_args(int argc, char** argv, int from) {
    std::wstring s;
    for (int i = from; i < argc; ++i) {
        std::wstring a = svc::widen(argv[i]);
        s += (s.empty() ? L"" : L" ") + (a.find(L' ') != std::wstring::npos ? L"\"" + a + L"\"" : a);
    }
    return s;
}

int main(int argc, char** argv) {
    // Service modes (service.h): the rest of the command line is what the host itself runs with.
    if (argc > 1 && (!std::strcmp(argv[1], "--service") || !std::strcmp(argv[1], "--install-service") ||
                     !std::strcmp(argv[1], "--uninstall-service"))) {
        std::string state = default_state_dir();
        int port = fp::CONTROL_PORT;
        for (int i = 2; i + 1 < argc; ++i) {
            if (!std::strcmp(argv[i], "--state")) state = argv[i + 1];
            if (!std::strcmp(argv[i], "--port")) port = std::atoi(argv[i + 1]);
        }
        if (!std::strcmp(argv[1], "--uninstall-service")) return svc::uninstall();
        if (!make_state_dir(state)) { std::fprintf(stderr, "farpoint-host: cannot create %s\n", state.c_str()); return 1; }
        if (!std::strcmp(argv[1], "--install-service")) return svc::install(join_args(argc, argv, 2), port);
        return svc::run(svc::widen(state), join_args(argc, argv, 2));
    }
    int port = fp::CONTROL_PORT;
    HostConfig cfg;
    cfg.state_dir = default_state_dir();
    std::string listen_addr = "0.0.0.0", action, action_arg, action_arg2, action_arg3, log_path, stop_event, log_dir;
    int log_days = fp::HostLog::kDefaultDays;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) port = std::atoi(argv[++i]);
        else if (a == "--listen" && i + 1 < argc) listen_addr = argv[++i];
        else if (a == "--bitrate" && i + 1 < argc) cfg.bitrate = std::atoi(argv[++i]);
        else if (a == "--encoder" && i + 1 < argc) cfg.encoder = argv[++i];
        else if (a == "--x264-preset" && i + 1 < argc) cfg.preset = argv[++i];
        else if (a == "--threads" && i + 1 < argc) cfg.threads = std::atoi(argv[++i]);
        else if (a == "--state" && i + 1 < argc) cfg.state_dir = argv[++i];
        else if (a == "--log" && i + 1 < argc) log_path = argv[++i];
        else if (a == "--log-dir" && i + 1 < argc) log_dir = argv[++i];
        else if (a == "--log-days" && i + 1 < argc) log_days = std::atoi(argv[++i]);
        else if (a == "--stop-event" && i + 1 < argc) stop_event = argv[++i];
        else if (a == "--no-arrange") cfg.arrange = false;
        else if (a == "--keep-monitors" && i + 1 < argc) cfg.keep_monitors = argv[++i];
        else if (a == "--console" && i + 1 < argc) cfg.console = argv[++i];
        else if (a == "--release-console") action = a;
        else if (a == "--linger" && i + 1 < argc) cfg.linger_s = std::atoi(argv[++i]);
        else if (a == "--no-phase-lock") cfg.phase_lock = false;
        else if (a == "--no-fullscreen-drift") cfg.fullscreen_drift = false;
        else if (a == "--mouse-nocoalesce") g_mouse_nocoalesce = true;
        else if (a == "--gpu-lock" && i + 1 < argc) cfg.gpu_lock = std::string(argv[++i]) != "off";
        else if (a == "--gpu-frames" && i + 1 < argc) cfg.gpu_frames = std::string(argv[++i]) != "off";
        else if (a == "--dump" && i + 1 < argc) cfg.dump = argv[++i];
        else if (a == "--install-driver" && i + 1 < argc) { action = a; action_arg = argv[++i]; }
        else if (a == "--remove-driver" || a == "--driver-info" || a == "--remove-audio-driver" || a == "--setup-vac") action = a;
        else if (a == "--install-audio-driver" && i + 1 < argc) { action = a; action_arg = argv[++i]; }
        else if (a == "--vsync-probe" && i + 1 < argc) { action = a; action_arg = argv[++i]; }
        else if (a == "--cam-test" && i + 1 < argc) { action = a; action_arg = argv[++i]; }
        else if ((a == "--vsync-set" || a == "--vsync-shift") && i + 2 < argc) {   // (research)
            action = a; action_arg = argv[i + 1]; action_arg2 = argv[i + 2]; i += 2;
            if (a == "--vsync-set" && i + 1 < argc) action_arg3 = argv[++i];
        }
        else if (a == "--pair-code" || a == "--new-pair-code" || a == "--clients") action = a;
        else if (a == "--unpair" && i + 1 < argc) { action = a; action_arg = argv[++i]; }
        else {
            std::fprintf(stderr, "usage: %s [--port N] [--listen ADDR] [--bitrate MBPS] [--encoder auto|NAME] "
                                 "[--x264-preset P] [--threads N] [--state DIR] [--log FILE] [--dump DIR] [--no-arrange] [--gpu-frames auto|off] [--keep-monitors auto|always|never] [--console hdmi|displayport|dvi|vga] [--linger S] [--no-phase-lock] [--no-fullscreen-drift]\n"
                                 "       %s --install-driver farpoint_idd.inf | --remove-driver | --driver-info | --setup-vac\n"
                                 "       %s --install-service [HOST ARGS] | --uninstall-service\n"
                                 "       %s --pair-code | --new-pair-code | --clients | --unpair NAME|KEY   [--state DIR]\n"
                                 "       %s --release-console   every connected display back on the desktop (the service, on stop)\n",
                         argv[0], argv[0], argv[0], argv[0], argv[0]);
            return 2;
        }
    }
    if (!log_path.empty()) {
        if (!std::freopen(log_path.c_str(), "a", stdout)) { std::fprintf(stderr, "cannot open %s\n", log_path.c_str()); return 1; }
        _dup2(_fileno(stdout), _fileno(stderr));
        ShowWindow(GetConsoleWindow(), SW_HIDE);   // in the background: no empty console window on the desktop
        fp::host_log().stamp_stdout(true);         // host.log has no other clock
    }
    if (!cfg.console.empty() && !fp::IddControl::set_console(cfg.console)) {
        std::fprintf(stderr, "farpoint-host: --console %s: hdmi, displayport, dvi or vga\n", cfg.console.c_str());
        return 2;
    }
    if (action == "--release-console") return fp::IddControl::release_console() ? 0 : 1;
    if (action == "--install-driver") {   // farpoint-idd: install or update from its INF, create its device
        std::string why;
        if (!fp::IddControl::install(action_arg, &why)) { std::fprintf(stderr, "farpoint-host: %s\n", why.c_str()); return 1; }
        std::printf("farpoint-idd installed\n");
        return 0;
    }
    if (action == "--remove-driver") { std::printf("removed %d farpoint-idd device(s)\n", fp::IddControl::remove()); return 0; }
    if (action == "--setup-vac") {   // (the installer) Virtual Audio Cable with the two cables audio_win.h wants
        std::string what;
        int r = fp::setup_vac(&what);
        std::printf("%s\n", what.c_str());
        return r;
    }
    if (action == "--install-audio-driver") {   // farpoint-audio: "Speakers / Microphone (Farstation)"
        std::string why;
        if (!fp::IddControl::install(action_arg, &why, L"Root\\FarpointAudio")) { std::fprintf(stderr, "farpoint-host: %s\n", why.c_str()); return 1; }
        std::printf("farpoint-audio installed\n");
        return 0;
    }
    if (action == "--remove-audio-driver") {
        std::printf("removed %d farpoint-audio device(s)\n", fp::IddControl::remove(L"Root\\FarpointAudio"));
        return 0;
    }
    if (action == "--vsync-set" || action == "--vsync-shift") {   // (research) move a monitor's refresh grid
        unsigned o = unsigned(std::atoi(action_arg.c_str()));
        uint32_t num = 0, den = 0;
        if (action == "--vsync-set") {
            num = uint32_t(std::strtoul(action_arg2.c_str(), nullptr, 10));
            den = uint32_t(std::strtoul(action_arg3.c_str(), nullptr, 10));
        } else {
            HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, FP_IDD_STATE_NAME);
            auto* st = m ? static_cast<const fp_idd_state*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(fp_idd_state))) : nullptr;
            if (!st || o >= FP_IDD_MAX_OUTPUTS || !st->out[o].refresh_num) { std::printf("no refresh rate for output %u\n", o); return 1; }
            LARGE_INTEGER f, now;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&now);
            double P = double(st->out[o].refresh_den) / double(st->out[o].refresh_num) * double(f.QuadPart);
            // The refresh after next on the current grid, moved by the given ms: the new grid passes there.
            int64_t T = int64_t((std::floor(double(now.QuadPart) / P) + 2) * P + std::atof(action_arg2.c_str()) * 1e-3 * double(f.QuadPart));
            const char* md = std::getenv("FP_MAXDEN");
            fp::rate_through(f.QuadPart, P, T, num, den, fp::safe_max_num(now.QuadPart, f.QuadPart),
                             md ? std::strtoull(md, nullptr, 10) : 0xFFFFFFFFull);
            std::printf("now %lld  target refresh at %lld  rate %u/%u = %.9f Hz (was %u/%u = %.9f Hz)\n", (long long)now.QuadPart,
                        (long long)T, num, den, double(num) / den, st->out[o].refresh_num, st->out[o].refresh_den,
                        double(st->out[o].refresh_num) / st->out[o].refresh_den);
        }
        fp::IddControl idd;
        std::string why;
        if (!idd.open(&why) || !idd.set_vsync(o, num, den)) { std::printf("set_vsync failed: %s\n", idd.last_error().c_str()); return 1; }
        std::printf("output %u: refresh %u/%u Hz requested\n", o, num, den);
        return 0;
    }
    if (action == "--cam-test") {   // (testing) read the virtual camera like an application: frames, mean brightness
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        MFStartup(MF_VERSION, MFSTARTUP_LITE);
        IMFAttributes* q = nullptr;
        MFCreateAttributes(&q, 1);
        q->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        IMFActivate** devs = nullptr;
        UINT32 n = 0;
        HRESULT hr = MFEnumDeviceSources(q, &devs, &n);
        IMFActivate* pick = nullptr;
        for (UINT32 i = 0; SUCCEEDED(hr) && i < n; ++i) {
            wchar_t* name = nullptr;
            UINT32 len = 0;
            devs[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &name, &len);
            std::printf("camera %u: %ls\n", i, name ? name : L"?");
            if (name && wcsstr(name, L"Farpoint")) pick = devs[i];
            CoTaskMemFree(name);
        }
        if (!pick) { std::printf("no Farpoint camera (enumerate: 0x%08lx)\n", static_cast<unsigned long>(hr)); return 1; }
        IMFMediaSource* src = nullptr;
        IMFSourceReader* rd = nullptr;
        hr = pick->ActivateObject(IID_PPV_ARGS(&src));
        if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromMediaSource(src, nullptr, &rd);
        if (FAILED(hr)) { std::printf("open: 0x%08lx\n", static_cast<unsigned long>(hr)); return 1; }
        uint64_t t0 = fp::mono_ns(), frames = 0;
        double luma = 0;
        while (fp::mono_ns() - t0 < uint64_t(std::atof(action_arg.c_str()) * 1e9)) {
            DWORD stream = 0, flags = 0;
            LONGLONG ts = 0;
            IMFSample* smp = nullptr;
            hr = rd->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream, &flags, &ts, &smp);
            if (FAILED(hr)) { std::printf("read: 0x%08lx\n", static_cast<unsigned long>(hr)); break; }
            if (!smp) continue;
            IMFMediaBuffer* b = nullptr;
            BYTE* p = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(smp->ConvertToContiguousBuffer(&b)) && SUCCEEDED(b->Lock(&p, nullptr, &len))) {
                uint64_t sum = 0;
                DWORD ylen = std::min<DWORD>(len, FP_CAM_W * FP_CAM_H);
                for (DWORD i = 0; i < ylen; i += 97) sum += p[i];
                luma = double(sum) / double(ylen / 97 + 1);
                b->Unlock();
            }
            if (b) b->Release();
            smp->Release();
            frames++;
        }
        double secs = double(fp::mono_ns() - t0) / 1e9;
        std::printf("read %llu frames in %.1f s (%.1f fps), mean brightness of the last %.0f\n", (unsigned long long)frames, secs,
                    double(frames) / secs, luma);
        rd->Release();
        src->Shutdown();
        src->Release();
        return 0;
    }
    if (action == "--vsync-probe") {   // (research) each output's present timestamps: the grid Windows composes on
        HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, FP_IDD_STATE_NAME);
        auto* st = m ? static_cast<const fp_idd_state*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(fp_idd_state))) : nullptr;
        if (!st) { std::printf("no farpoint-idd state\n"); return 1; }
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        double secs = std::atof(action_arg.c_str());
        std::vector<std::vector<int64_t>> ts(FP_IDD_MAX_OUTPUTS);
        int64_t last_seq[FP_IDD_MAX_OUTPUTS] = {};
        uint64_t end = fp::mono_ns() + uint64_t(secs * 1e9);
        while (fp::mono_ns() < end) {
            for (unsigned o = 0; o < FP_IDD_MAX_OUTPUTS; ++o) {
                const fp_idd_output_state& x = st->out[o];
                int64_t s1 = x.seq;
                if (s1 & 1 || s1 == last_seq[o]) continue;
                int64_t q = x.acquire_qpc;   // measured (present_qpc is computed and leaves the QPC timeline on mode changes)
                if (x.seq != s1) continue;
                last_seq[o] = s1;
                ts[o].push_back(q);
            }
            Sleep(1);
        }
        if (const char* dump = std::getenv("FP_PROBE_DUMP")) {   // raw times, "output qpc" per line (analysis elsewhere)
            if (FILE* f2 = std::fopen(dump, "w")) {
                std::fprintf(f2, "# qpf %lld\n", (long long)f.QuadPart);
                for (unsigned o = 0; o < FP_IDD_MAX_OUTPUTS; ++o)
                    for (int64_t q : ts[o]) std::fprintf(f2, "%u %lld %u %u\n", o, (long long)q, st->out[o].refresh_num, st->out[o].refresh_den);
                std::fclose(f2);
            }
        }
        for (unsigned o = 0; o < FP_IDD_MAX_OUTPUTS; ++o) {
            const fp_idd_output_state& x = st->out[o];
            if (ts[o].size() < 20 || !x.refresh_num) continue;
            double P = double(x.refresh_den) / double(x.refresh_num) * double(f.QuadPart);   // nominal period, QPC ticks
            // Fit present = t0 + k * period over the frames' refresh indexes (k from the nominal period).
            std::vector<double> k, t;
            for (int64_t q : ts[o]) { k.push_back(std::round(double(q - ts[o][0]) / P)); t.push_back(double(q - ts[o][0])); }
            size_t n = k.size();
            double mk = 0, mt = 0;
            for (size_t i = 0; i < n; ++i) { mk += k[i]; mt += t[i]; }
            mk /= double(n); mt /= double(n);
            double sxy = 0, sxx = 0;
            for (size_t i = 0; i < n; ++i) { sxy += (k[i] - mk) * (t[i] - mt); sxx += (k[i] - mk) * (k[i] - mk); }
            double per = sxx > 0 ? sxy / sxx : P, t0 = mt - per * mk, rmax = 0, rsum = 0;
            for (size_t i = 0; i < n; ++i) { double r = std::fabs(t[i] - (t0 + per * k[i])); rmax = std::max(rmax, r); rsum += r; }
            double tick_ms = 1000.0 / double(f.QuadPart);
            // Phase: where the grid sits within the period, against QPC zero (compare runs).
            double phase = std::fmod(double(ts[o][0]) + t0, per);
            // (acquire times jitter: the grid estimate is the fit; off-grid is that jitter)
            std::printf("output %u: %zu frames over %.0f refreshes  nominal %.6f ms  measured %.6f ms (%+.1f ppm)  "
                        "off-grid mean %.3f ms max %.3f ms  phase %.3f ms  rate %u/%u  first %lld last %lld\n", o, n, k.back(),
                        P * tick_ms, per * tick_ms, (per / P - 1) * 1e6, rsum / double(n) * tick_ms, rmax * tick_ms,
                        phase * tick_ms, x.refresh_num, x.refresh_den, (long long)ts[o].front(), (long long)ts[o].back());
        }
        return 0;
    }
    if (action == "--driver-info") {
        fp::IddControl c;
        std::string why;
        fp_idd_info i{};
        if (!c.open(&why) || !c.info(i)) { std::printf("farpoint-idd: %s\n", why.empty() ? "no answer" : why.c_str()); return 1; }
        std::printf("farpoint-idd version %u, adapter %s, outputs %u, connected 0x%x%s%s\n", i.version,
                    i.adapter_ready ? "ready" : "not ready", i.num_outputs, i.connected_mask, i.last_error[0] ? ", last error: " : "",
                    i.last_error);
        std::printf("  render adapter: %s\n", i.render_adapter[0] ? i.render_adapter : "(Windows' choice)");
        if (HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, FP_IDD_STATE_NAME)) {
            if (auto* st = static_cast<const fp_idd_state*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(fp_idd_state)))) {
                for (unsigned o = 0; o < st->num_outputs && o < FP_IDD_MAX_OUTPUTS; ++o) {
                    const fp_idd_output_state& x = st->out[o];
                    std::printf("  output %u: connected %u active %u  %ux%u fmt %u  refresh %u/%u  published %lld  presented %llu"
                                "  replaced %llu  polled %llu  gen %u slot %u\n", o, x.connected, x.active, x.width, x.height,
                                x.format, x.refresh_num, x.refresh_den, (long long)(x.seq / 2), (unsigned long long)x.presented,
                                (unsigned long long)x.replaced, (unsigned long long)x.polled, x.gen, x.slot);
                }
                UnmapViewOfFile(st);
            }
            CloseHandle(m);
        } else {
            std::printf("  shared state: not found (error %lu)\n", GetLastError());
        }
        return 0;
    }
    if (!fp::net_init()) { std::fprintf(stderr, "farpoint-host: Winsock\n"); return 1; }
    // Desktop Duplication needs per-monitor DPI awareness (and real pixel sizes everywhere).
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (!make_state_dir(cfg.state_dir)) {
        std::fprintf(stderr, "farpoint-host: cannot create %s (run as administrator)\n", cfg.state_dir.c_str());
        return 1;
    }
    fp::Identity id;
    std::string why;
    if (!fp::load_or_create_identity(cfg.state_dir, "host", host_name(), 0600, id, &why)) {
        std::fprintf(stderr, "farpoint-host: identity in %s: %s\n", cfg.state_dir.c_str(), why.c_str());
        return 1;
    }
    if (action == "--pair-code" || action == "--new-pair-code") {
        std::string code = pairing_code(cfg.state_dir, action == "--new-pair-code");
        if (code.empty()) { std::fprintf(stderr, "cannot write the pairing code in %s\n", cfg.state_dir.c_str()); return 1; }
        std::printf("Pairing code for %s:  %s\n(host key %s)\n", host_name().c_str(), fp::format_code(code).c_str(),
                    fp::short_fingerprint(id.fingerprint).c_str());
        if (action == "--new-pair-code") std::printf("Clients already paired stay paired.\n");
        return 0;
    }
    if (action == "--clients" || action == "--unpair") {
        std::vector<PairedClient> clients = load_clients(cfg.state_dir), keep;
        for (auto& c : clients) {
            bool drop = action == "--unpair" && (c.name == action_arg || c.fpr.rfind(action_arg, 0) == 0 ||
                                                  fp::short_fingerprint(c.fpr) == action_arg);
            if (action == "--clients") std::printf("%-24s %s\n", c.name.c_str(), fp::short_fingerprint(c.fpr).c_str());
            else if (drop) std::printf("unpaired %s (%s)\n", c.name.c_str(), fp::short_fingerprint(c.fpr).c_str());
            if (!drop) keep.push_back(c);
        }
        if (action == "--clients" && clients.empty()) std::printf("no paired clients\n");
        if (action == "--unpair") {
            if (keep.size() == clients.size()) { std::fprintf(stderr, "no client %s\n", action_arg.c_str()); return 1; }
            if (!save_clients(cfg.state_dir, keep)) return 1;
        }
        return 0;
    }
    if (!log_dir.empty()) {
        std::string log_why;
        if (fp::host_log().open(log_dir, log_days, &log_why)) std::atexit([] { fp::host_log().close(); });
        else std::fprintf(stderr, "farpoint-host: log files: %s (logging to host.log only)\n", log_why.c_str());
    }
    if (pairing_code(cfg.state_dir).empty()) std::fprintf(stderr, "farpoint-host: cannot create the pairing code\n");
    SSL_CTX* tls = fp::make_tls_ctx(true, id, &why);
    if (!tls) { std::fprintf(stderr, "farpoint-host: TLS: %s\n", why.c_str()); return 1; }
    SetConsoleCtrlHandler([](DWORD) -> BOOL { g_stop = true; return TRUE; }, TRUE);
    if (!stop_event.empty()) {   // run by the service: it sets this event to stop us
        HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, svc::widen(stop_event).c_str());
        if (ev) std::thread([ev] { WaitForSingleObject(ev, INFINITE); g_stop = true; }).detach();
        else logj("{\"event\":\"warning\",\"what\":\"stop event %s: error %lu\"}", stop_event.c_str(), GetLastError());
    }

    int ls = int(socket(AF_INET, SOCK_STREAM, 0));
    BOOL excl = TRUE;   // no other process may bind the port over us
    setsockopt(SOCKET(ls), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(uint16_t(port));
    inet_pton(AF_INET, listen_addr.c_str(), &a.sin_addr);
    if (bind(SOCKET(ls), reinterpret_cast<sockaddr*>(&a), sizeof a) || listen(SOCKET(ls), 4)) {
        std::fprintf(stderr, "farpoint-host: cannot listen on %s:%d (error %d)\n", listen_addr.c_str(), port, WSAGetLastError());
        return 1;
    }
    g_disc = int(socket(AF_INET, SOCK_DGRAM, 0));
    if (bind(SOCKET(g_disc), reinterpret_cast<sockaddr*>(&a), sizeof a)) {
        logj("{\"event\":\"warning\",\"what\":\"discovery socket: error %d\"}", WSAGetLastError());
        fp::close_socket(g_disc);
        g_disc = -1;
    }
    g_id = &id;
    g_port = port;
    g_tls = tls;
    std::vector<Display> displays = list_displays();
    std::string dl;
    for (auto& d : displays)
        dl += (dl.empty() ? "" : ",") + ("\"" + d.device.substr(4) + " " + std::to_string(d.rect.right - d.rect.left) + "x" +
                                         std::to_string(d.rect.bottom - d.rect.top) + "\"");
    logj("{\"event\":\"listening\",\"addr\":\"%s:%d\",\"version\":%d,\"host_key\":\"%s\",\"paired_clients\":%zu,\"os\":\"windows\","
         "\"displays\":[%s]}", listen_addr.c_str(), port, fp::PROTO_VERSION, fp::short_fingerprint(id.fingerprint).c_str(),
         load_clients(cfg.state_dir).size(), dl.c_str());
    keep_at_start(cfg);
    // The Farstation speakers and microphone (farpoint-audio, else Virtual Audio Cable): the defaults, and the
    // microphone's output for the host's lifetime (or from the first session that finds it: see open_farstation_audio).
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    open_farstation_audio();
    Incoming next;
    uint64_t last_kept_check = 0;
    uint64_t idle_since = fp::mono_ns();   // the host's start or the last session's end
    while (!g_stop) {
        if (fp::mono_ns() - last_kept_check > 2000000000ull) {   // a real monitor plugged in: kept ones go
            last_kept_check = fp::mono_ns();
            check_kept(cfg);
            if (std::string c = fp::IddControl::detach_console(); !c.empty())
                logj("{\"event\":\"console\",\"what\":\"%s\"}", c.c_str());
            if (fp::mono_ns() - idle_since > kMouseKeysAdoptNs) PointerKeeper::restore_left_on(cfg.state_dir);   // see PointerKeeper
        }
        if (next.conn) {   // the same client again, received during its session
            Incoming in = std::move(next);
            next = Incoming{};
            char peer_s[64];
            inet_ntop(AF_INET, &in.peer.sin_addr, peer_s, sizeof peer_s);
            fp::Msg fm = fp::parse_msg(in.first);
            if (fm.type == "PAIR") { handle_pair(*in.conn, fm, peer_s, in.peer.sin_addr, cfg); continue; }
            run_session(*in.conn, in.peer, cfg, ls, next, in.first + "\n" + in.conn->take_buffered());
            idle_since = fp::mono_ns();
            continue;
        }
        WSAPOLLFD p[2] = {pfd(ls), pfd(g_disc)};
        ULONG np = g_disc >= 0 ? 2 : 1;
        if (WSAPoll(p, np, 500) <= 0) continue;
        if (np > 1 && (p[1].revents & POLLRDNORM)) answer_discovery();
        if (!(p[0].revents & POLLRDNORM)) continue;
        sockaddr_in peer{};
        int pl = sizeof peer;
        int c = int(accept(SOCKET(ls), reinterpret_cast<sockaddr*>(&peer), &pl));
        if (c < 0) continue;
        int one = 1;
        setsockopt(SOCKET(c), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        char peer_s[64];
        inet_ntop(AF_INET, &peer.sin_addr, peer_s, sizeof peer_s);
        fp::TlsConn conn;
        if (!conn.handshake(tls, c, true, 5000, &why)) {
            logj("{\"event\":\"refused\",\"peer\":\"%s\",\"why\":\"%s\"}", peer_s, why.c_str());
            continue;
        }
        if (!find_client(load_clients(cfg.state_dir), conn.peer_fingerprint)) {   // anyone else may only pair
            std::string line;
            if (!conn.read_line(line, 5000)) continue;
            fp::Msg m = fp::parse_msg(line);
            if (m.type == "PAIR") { handle_pair(conn, m, peer_s, peer.sin_addr, cfg); continue; }
            conn.write_all("BYE reason=not_paired\n");
            logj("{\"event\":\"refused\",\"peer\":\"%s\",\"why\":\"not paired\",\"client_key\":\"%s\"}", peer_s,
                 fp::short_fingerprint(conn.peer_fingerprint).c_str());
            continue;
        }
        std::string first;
        if (!conn.read_line(first, 10000)) continue;
        fp::Msg fm = fp::parse_msg(first);
        if (fm.type == "COMMAND") { handle_command(conn, fm, peer_s); continue; }
        if (fm.type == "PAIR") { handle_pair(conn, fm, peer_s, peer.sin_addr, cfg); continue; }
        if (fm.type == "USB") { conn.write_all("USB_FAIL what=no_session\n"); continue; }
        run_session(conn, peer, cfg, ls, next, first + "\n" + conn.take_buffered());
        idle_since = fp::mono_ns();
    }
    fp::close_socket(ls);
    return 0;
}
