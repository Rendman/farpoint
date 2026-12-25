// The Windows host's side of farpoint-idd (driver/windows): virtual monitors and their frames.
//   build_edid()   the EDID a virtual monitor presents: the client monitor's identity and mode
//   IddControl     the driver's control interface (connect / disconnect monitors), and installing the driver
//   IddSource      one output's frames, from the shared textures, copied to memory (BGRX)
//   IddStateView   the driver's published monitor state (is a monitor on or in standby)
#pragma once

#include "../../common/farpoint_platform.h"
#include "../../common/farpoint_proto.h"
#include "phase_lock.h"
#include "../../driver/windows/farpoint_idd_uapi.h"

#include <cfgmgr32.h>
#include <d3d11_1.h>
#include <dxgi1_4.h>
#include <newdev.h>
#include <setupapi.h>
#include <wrl/client.h>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

namespace fp {

// ---------------------------------------------------------------- EDID

// A mode as the client sends it: "modeline=clock_khz,hd,hss,hse,ht,vd,vss,vse,vt,flags" (KMS; flags
// DRM_MODE_FLAG_PHSYNC 1, NHSYNC 2, PVSYNC 4, NVSYNC 8).
struct Modeline {
    unsigned clock_khz = 0, hd = 0, hss = 0, hse = 0, ht = 0, vd = 0, vss = 0, vse = 0, vt = 0, flags = 0;
    bool parse(const std::string& s) {
        return std::sscanf(s.c_str(), "%u,%u,%u,%u,%u,%u,%u,%u,%u,%u", &clock_khz, &hd, &hss, &hse, &ht, &vd, &vss, &vse,
                           &vt, &flags) == 10 && clock_khz && hd && vd && ht > hd && vt > vd;
    }
    // Refresh in millihertz after the EDID's 10 kHz pixel-clock rounding.
    unsigned edid_mhz() const {
        return unsigned((uint64_t((clock_khz + 5) / 10) * 10000000ull + uint64_t(ht) * vt / 2) / (uint64_t(ht) * vt));
    }
};

inline Modeline modeline_1080p60() { Modeline m; m.parse("148500,1920,2008,2052,2200,1080,1084,1089,1125,5"); return m; }

namespace edid_detail {
inline void dtd(uint8_t* d, const Modeline& m, unsigned wmm, unsigned hmm) {
    unsigned pclk = (m.clock_khz + 5) / 10, hb = m.ht - m.hd, vb = m.vt - m.vd;
    unsigned hfp = m.hss - m.hd, hsw = m.hse - m.hss, vfp = m.vss - m.vd, vsw = m.vse - m.vss;
    d[0] = uint8_t(pclk); d[1] = uint8_t(pclk >> 8);
    d[2] = uint8_t(m.hd); d[3] = uint8_t(hb); d[4] = uint8_t(((m.hd >> 8) << 4) | (hb >> 8));
    d[5] = uint8_t(m.vd); d[6] = uint8_t(vb); d[7] = uint8_t(((m.vd >> 8) << 4) | (vb >> 8));
    d[8] = uint8_t(hfp); d[9] = uint8_t(hsw); d[10] = uint8_t(((vfp & 0xf) << 4) | (vsw & 0xf));
    d[11] = uint8_t(((hfp >> 8) << 6) | ((hsw >> 8) << 4) | ((vfp >> 4) << 2) | (vsw >> 4));
    d[12] = uint8_t(wmm); d[13] = uint8_t(hmm); d[14] = uint8_t(((wmm >> 8) << 4) | (hmm >> 8));
    d[17] = uint8_t(0x18 | (m.flags & 4 ? 0x04 : 0) | (m.flags & 1 ? 0x02 : 0));   // digital separate sync
}
inline void text(uint8_t* d, uint8_t tag, const std::string& s) {
    d[3] = tag;
    for (size_t i = 0; i < 13; ++i) d[5 + i] = uint8_t(i < s.size() ? s[i] : i == s.size() ? '\n' : ' ');
}
// A display descriptor's text (0xFC name, 0xFF serial) in an EDID, trailing newline/spaces removed.
inline std::string find_text(const uint8_t* e, uint8_t tag) {
    for (int d = 54; d <= 108; d += 18) {
        if (e[d] || e[d + 1] || e[d + 3] != tag) continue;
        std::string s;
        for (int k = 5; k < 18 && e[d + k] != '\n' && e[d + k] >= 0x20 && e[d + k] <= 0x7e; ++k) s += char(e[d + k]);
        while (!s.empty() && s.back() == ' ') s.pop_back();
        return s;
    }
    return "";
}
}  // namespace edid_detail

// EDID 1.4 base block for a virtual monitor, as the Linux driver builds it (driver/linux/farpoint_drm.c):
// the client monitor's identity when given (make, product, serial, dates, size, colour data, name, serial
// text), else "FPT" FARPOINT-<n>; first timing the client's mode, then 1920x1080@60 if that isn't 1080p.
inline std::vector<uint8_t> build_edid(unsigned index, const Modeline& pref, const uint8_t* ident /* 128 or null */) {
    using namespace edid_detail;
    std::vector<uint8_t> e(128, 0);
    static const uint8_t header[8] = {0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0};
    std::memcpy(e.data(), header, 8);
    uint16_t mfg = uint16_t((('F' - 64) << 10) | (('P' - 64) << 5) | ('T' - 64));
    e[8] = uint8_t(mfg >> 8); e[9] = uint8_t(mfg);
    e[10] = uint8_t(0x01 + index); e[11] = 0x0f;
    uint32_t serial = 0x46500000u | index;
    std::memcpy(&e[12], &serial, 4);
    e[16] = 47; e[17] = 2026 - 1990;
    e[18] = 1; e[19] = 4;
    e[20] = 0xa5;                   // digital, 8 bpc, DisplayPort
    e[21] = 60; e[22] = 34;          // 60 x 34 cm
    e[23] = 120;                    // gamma 2.2
    e[24] = 0x06;                   // RGB, preferred mode native
    static const uint8_t chroma[10] = {0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54};
    std::memcpy(&e[25], chroma, 10);
    unsigned wmm = 600, hmm = 340;
    std::string name = "FARPOINT-" + std::to_string(index + 1), serial_text;
    bool have_id = ident && std::memcmp(ident, header, 8) == 0;
    if (have_id) {
        std::memcpy(&e[8], ident + 8, 10);
        e[21] = ident[21]; e[22] = ident[22]; e[23] = ident[23];
        std::memcpy(&e[25], ident + 25, 10);
        if (ident[54] || ident[55]) {
            wmm = ident[66] | (ident[68] >> 4) << 8;
            hmm = ident[67] | (ident[68] & 0xf) << 8;
        }
        if (std::string n = find_text(ident, 0xfc); !n.empty()) name = n.substr(0, 13);
        serial_text = find_text(ident, 0xff);
    }
    e[35] = 0x21; e[36] = 0x08; e[37] = 0x00;
    for (int i = 38; i < 54; i += 2) { e[i] = 0x01; e[i + 1] = 0x01; }
    dtd(&e[54], pref, wmm, hmm);
    if (pref.hd == 1920 && pref.vd == 1080) {   // a second size to choose from
        Modeline m;
        m.parse("241500,2560,2608,2640,2720,1440,1443,1448,1481,9");
        dtd(&e[72], m, wmm, hmm);
    } else {
        dtd(&e[72], modeline_1080p60(), wmm, hmm);
    }
    text(&e[90], 0xfc, name);
    if (!serial_text.empty()) {
        text(&e[108], 0xff, serial_text);
    } else {   // range limits: 24-240 Hz, 15-255 kHz, 650 MHz
        uint8_t* d = &e[108];
        d[3] = 0xfd; d[5] = 24; d[6] = 240; d[7] = 15; d[8] = 255; d[9] = 65; d[10] = 0x01; d[11] = 0x0a;
        for (int i = 12; i < 18; ++i) d[i] = 0x20;
    }
    unsigned sum = 0;
    for (int i = 0; i < 127; ++i) sum += e[i];
    e[127] = uint8_t((256 - (sum & 0xff)) & 0xff);
    return e;
}

// ---------------------------------------------------------------- control interface

class IddControl {
public:
    // Each output's Windows display (\\.\DISPLAYn) as the last arrange() found them, in its order.
    std::vector<std::wstring> gdi_names;
    ~IddControl() { close(); }
    bool open(std::string* why) {
        close();
        GUID g = FP_IDD_INTERFACE_GUID_INIT;
        HDEVINFO set = SetupDiGetClassDevsW(&g, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (set == INVALID_HANDLE_VALUE) { *why = "no device list"; return false; }
        SP_DEVICE_INTERFACE_DATA ifd{};
        ifd.cbSize = sizeof ifd;
        std::wstring path;
        if (SetupDiEnumDeviceInterfaces(set, nullptr, &g, 0, &ifd)) {
            DWORD need = 0;
            SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
            std::vector<uint8_t> buf(need);
            auto* det = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
            det->cbSize = sizeof *det;
            if (SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, need, nullptr, nullptr)) path = det->DevicePath;
        }
        SetupDiDestroyDeviceInfoList(set);
        if (path.empty()) { *why = "farpoint-idd not installed (or not started)"; return false; }
        h_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) { *why = "cannot open farpoint-idd: error " + std::to_string(GetLastError()); return false; }
        return true;
    }
    void close() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    bool ok() const { return h_ != INVALID_HANDLE_VALUE; }
    bool info(fp_idd_info& i) { return ioctl(IOCTL_FP_IDD_INFO, nullptr, 0, &i, sizeof i); }
    bool connect(unsigned output, const std::vector<uint8_t>& edid, uint32_t vsync_num = 0, uint32_t vsync_den = 0) {
        fp_idd_connect c{};
        c.output = output;
        c.vsync_num = vsync_num;
        c.vsync_den = vsync_den;
        c.edid_len = uint32_t(edid.size());
        std::memcpy(c.edid, edid.data(), std::min(edid.size(), sizeof c.edid));
        return ioctl(IOCTL_FP_IDD_CONNECT, &c, sizeof c, nullptr, 0);
    }
    // The monitor's exact refresh rate (num / den Hz): Windows switches its mode.
    bool set_vsync(unsigned output, uint32_t num, uint32_t den) {
        fp_idd_vsync v{output, num, den};
        return ioctl(IOCTL_FP_IDD_SET_VSYNC, &v, sizeof v, nullptr, 0);
    }
    bool disconnect(unsigned output) {
        fp_idd_disconnect d{output};
        return ioctl(IOCTL_FP_IDD_DISCONNECT, &d, sizeof d, nullptr, 0);
    }
    std::string last_error() {
        fp_idd_info i{};
        return info(i) ? std::string(i.last_error) : "driver unreachable";
    }

    // Makes the virtual monitors on `outputs` the desktop: the first primary at (0,0), the others to its right
    // in order, every other display detached (a real monitor behind a KVM, a VM's own screen). Windows saves
    // the layout per set of monitors, so it restores the usual one when the virtual monitors leave. Waits up
    // to timeout_ms for Windows to bring the monitors up. Returns a line for the log.
    // widths: each monitor's width in its mode (Windows may still be switching modes as this runs). edids:
    // the EDIDs connected, by which the monitors are recognized (EDID manufacturer and product, and the
    // output's connector number): on a hybrid laptop Windows attributes them to the integrated GPU's adapter.
    // Monitors Windows put in duplicate mode (a laptop's default) are switched to extend first.
    std::string arrange(const std::vector<unsigned>& outputs, const std::vector<unsigned>& widths,
                        const std::vector<std::vector<uint8_t>>& edids, int timeout_ms) {
        std::wstring ours = instance_path();
        bool extended = false;
        std::vector<std::wstring> gdi(outputs.size());
        std::vector<std::wstring> others;
        uint64_t deadline = mono_ns() + uint64_t(timeout_ms) * 1000000ull;
        std::string seen;   // what the last look found, for the log if the monitors never show up
        for (;;) {
            others.clear();
            seen.clear();
            std::fill(gdi.begin(), gdi.end(), std::wstring());
            UINT32 np = 0, nm = 0;
            if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) == ERROR_SUCCESS) {
                std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
                std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
                if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) == ERROR_SUCCESS) {
                    for (UINT32 i = 0; i < np; ++i) {
                        const DISPLAYCONFIG_PATH_INFO& p = paths[i];
                        DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
                        src.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof src, p.sourceInfo.adapterId, p.sourceInfo.id};
                        DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
                        tgt.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof tgt, p.targetInfo.adapterId, p.targetInfo.id};
                        DISPLAYCONFIG_ADAPTER_NAME ad{};
                        ad.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof ad, p.targetInfo.adapterId, 0};
                        if (DisplayConfigGetDeviceInfo(&src.header) || DisplayConfigGetDeviceInfo(&tgt.header) ||
                            DisplayConfigGetDeviceInfo(&ad.header))
                            continue;
                        size_t k = 0;
                        while (k < outputs.size() && !(outputs[k] == tgt.connectorInstance && k < edids.size() &&
                                                       edid_matches(edids[k], tgt.edidManufactureId, tgt.edidProductCodeId)))
                            ++k;
                        bool mine = k < outputs.size() || (!ours.empty() && same_device(ad.adapterDevicePath, ours));
                        seen += " [" + narrow(src.viewGdiDeviceName) + " conn=" + std::to_string(tgt.connectorInstance) +
                                (mine ? " ours" : " other") + "]";
                        if (k < outputs.size()) {
                            if (!gdi[k].empty() && gdi[k] != src.viewGdiDeviceName) continue;
                            gdi[k] = src.viewGdiDeviceName;
                        } else if (!mine) {
                            others.push_back(src.viewGdiDeviceName);
                        }
                    }
                }
            }
            bool all = std::all_of(gdi.begin(), gdi.end(), [](const std::wstring& g) { return !g.empty(); });
            // Duplicate mode: one of ours shares its source with another monitor (or with another of ours).
            bool cloned = false;
            for (size_t k = 0; k < gdi.size(); ++k) {
                if (gdi[k].empty()) continue;
                if (std::find(others.begin(), others.end(), gdi[k]) != others.end()) cloned = true;
                for (size_t j = 0; j < k; ++j) cloned |= gdi[j] == gdi[k];
            }
            if (all && cloned && !extended) {
                SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
                extended = true;
                Sleep(500);
                continue;
            }
            if (all && !cloned) { gdi_names = gdi; break; }
            if (mono_ns() > deadline)
                return "virtual monitors not active after " + std::to_string(timeout_ms) + " ms; ours=" + narrow(ours) + " paths:" + seen;
            Sleep(100);
        }
        // Positions: left to right in the given order, from (0,0); everything else detached.
        LONG x = 0;
        std::string report = extended ? "desktop (was duplicated, now extended):" : "desktop:";
        for (size_t k = 0; k < gdi.size(); ++k) {
            DEVMODEW dm{};
            dm.dmSize = sizeof dm;
            LONG w = LONG(k < widths.size() ? widths[k] : 1920);
            dm.dmFields = DM_POSITION;
            dm.dmPosition = {x, 0};
            ChangeDisplaySettingsExW(gdi[k].c_str(), &dm, nullptr,
                                     CDS_UPDATEREGISTRY | CDS_NORESET | (k == 0 ? CDS_SET_PRIMARY : 0), nullptr);
            report += " " + narrow(gdi[k]) + "=virtual" + std::to_string(outputs[k]) + "@" + std::to_string(x);
            x += w;
        }
        for (auto& g : others) {
            DEVMODEW dm{};
            dm.dmSize = sizeof dm;
            dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;   // all zero: detach
            ChangeDisplaySettingsExW(g.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
            report += " " + narrow(g) + "=off";
        }
        LONG r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
        if (r != DISP_CHANGE_SUCCESSFUL) report += " (apply: " + std::to_string(r) + ")";
        // The positions set one display at a time don't always hold: with two monitors of the same model,
        // every reconnect swapped left and right (a test PC, 2026-12-07). Read back what Windows did; if the
        // order is wrong, set all positions again in one SetDisplayConfig (atomic, primary = the one at 0,0).
        std::vector<LONG> want;
        x = 0;
        for (size_t k = 0; k < gdi.size(); ++k) { want.push_back(x); x += LONG(k < widths.size() ? widths[k] : 1920); }
        std::string got = positions(gdi, want, false);
        if (got.empty() && gdi.size() > 1) {   // Windows may still apply its saved arrangement a moment later
            Sleep(500);
            got = positions(gdi, want, false);
        }
        if (!got.empty()) {
            report += " (Windows placed them" + got + "; set again:";
            std::string again = positions(gdi, want, true);
            report += (again.empty() ? std::string(" ok") : again) + ")";
        }
        return report;
    }

    // Checks the desktop positions of the displays `gdi` (x in `want`, y 0). Returns "" if all are there,
    // otherwise where they are (" DISPLAY5@2560 ..."). fix: set them first, in one call, then check.
    static std::string positions(const std::vector<std::wstring>& gdi, const std::vector<LONG>& want, bool fix) {
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return " (query failed)";
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS)
            return " (query failed)";
        paths.resize(np);
        modes.resize(nm);
        std::string where;
        bool wrong = false;
        for (auto& p : paths) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
            src.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof src, p.sourceInfo.adapterId, p.sourceInfo.id};
            if (DisplayConfigGetDeviceInfo(&src.header)) continue;
            auto it = std::find(gdi.begin(), gdi.end(), std::wstring(src.viewGdiDeviceName));
            UINT32 mi = p.sourceInfo.modeInfoIdx;
            if (it == gdi.end() || mi == DISPLAYCONFIG_PATH_MODE_IDX_INVALID || mi >= nm ||
                modes[mi].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                continue;
            POINTL& pos = modes[mi].sourceMode.position;
            LONG wx = want[size_t(it - gdi.begin())];
            if (fix) pos = {wx, 0};
            else if (pos.x != wx || pos.y != 0) wrong = true;
            where += " " + narrow(*it) + "@" + std::to_string(pos.x) + (pos.y ? "," + std::to_string(pos.y) : "");
        }
        if (!fix) return wrong ? where : "";
        LONG r = SetDisplayConfig(np, paths.data(), nm, modes.data(),
                                  SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG | SDC_SAVE_TO_DATABASE | SDC_ALLOW_CHANGES);
        if (r != ERROR_SUCCESS) return " SetDisplayConfig error " + std::to_string(r);
        std::string after = positions(gdi, want, false);
        return after.empty() ? "" : " still" + after;
    }

    // The recovery console (--console hdmi|displayport|dvi|vga): the real monitor on that kind of port, kept
    // off the desktop while the virtual monitors are on it (detach_console), and left out of the real-monitor
    // checks. -1: none.
    static int& console_tech() { static int t = -1; return t; }
    static bool set_console(const std::string& kind) {
        if (kind == "hdmi") console_tech() = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HDMI;
        else if (kind == "displayport") console_tech() = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL;
        else if (kind == "dvi") console_tech() = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DVI;
        else if (kind == "vga") console_tech() = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_HD15;
        else return false;
        return true;
    }
    static bool is_console(const DISPLAYCONFIG_TARGET_DEVICE_NAME& tgt) {
        return console_tech() >= 0 && int(tgt.outputTechnology) == console_tech();
    }

    // The console on the desktop while one of ours is too: it comes off (detached like arrange() detaches
    // other displays; Windows saves the layout per set of monitors). Never when it shares its picture with
    // one of ours (duplicate mode): that switches to extend first, the next call detaches. Returns what it
    // did for the log, or "".
    static std::string detach_console() {
        if (console_tech() < 0) return "";
        std::wstring ours = instance_id();
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm) != ERROR_SUCCESS) return "";
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
        if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return "";
        std::vector<std::wstring> mine, console;
        for (UINT32 i = 0; i < np; ++i) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
            src.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof src, paths[i].sourceInfo.adapterId, paths[i].sourceInfo.id};
            DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
            tgt.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof tgt, paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
            if (DisplayConfigGetDeviceInfo(&src.header) || DisplayConfigGetDeviceInfo(&tgt.header)) continue;
            if (!ours.empty() && tgt.monitorDevicePath[0] && is_child_of(tgt.monitorDevicePath, ours)) mine.push_back(src.viewGdiDeviceName);
            else if (is_console(tgt)) console.push_back(src.viewGdiDeviceName);
        }
        if (mine.empty() || console.empty()) return "";
        for (auto& c : console)
            if (std::find(mine.begin(), mine.end(), c) != mine.end()) {
                SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND);
                return "duplicated with a virtual monitor: extended";
            }
        std::string what;
        for (auto& c : console) {
            DEVMODEW dm{};
            dm.dmSize = sizeof dm;
            dm.dmFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;   // all zero: detach
            ChangeDisplaySettingsExW(c.c_str(), &dm, nullptr, CDS_UPDATEREGISTRY | CDS_NORESET, nullptr);
            what += (what.empty() ? "" : " ") + narrow(c);
        }
        LONG r = ChangeDisplaySettingsExW(nullptr, nullptr, nullptr, 0, nullptr);
        return what + (r == DISP_CHANGE_SUCCESSFUL ? " detached" : " detach failed: " + std::to_string(r));
    }

    // The console (every connected display) back on the desktop: farpoint-host --release-console, run by the
    // service when the host stops or keeps failing.
    static bool release_console() {
        return SetDisplayConfig(0, nullptr, 0, nullptr, SDC_APPLY | SDC_TOPOLOGY_EXTEND) == ERROR_SUCCESS;
    }

    // A real monitor connected to this PC (not one of farpoint-idd's, not the console), even if the desktop
    // isn't on it now (detached during a session): its name, or "". A laptop's own panel counts.
    static std::string physical_monitor() {
        std::wstring ours = instance_id();
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &np, &nm) != ERROR_SUCCESS) return "";
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
        if (QueryDisplayConfig(QDC_ALL_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return "";
        for (UINT32 i = 0; i < np; ++i) {
            if (!paths[i].targetInfo.targetAvailable) continue;
            DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
            tgt.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof tgt, paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
            if (DisplayConfigGetDeviceInfo(&tgt.header) || !tgt.monitorDevicePath[0]) continue;
            if (!ours.empty() && is_child_of(tgt.monitorDevicePath, ours)) continue;
            if (is_console(tgt)) continue;
            std::wstring n = tgt.monitorFriendlyDeviceName[0] ? tgt.monitorFriendlyDeviceName
                           : tgt.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ? L"built-in display" : L"monitor";
            return narrow(n);
        }
        return "";
    }

    // A real monitor with the same make and model as the EDID (a virtual monitor's physical twin: the
    // client's monitor plugged into this PC). Its name, or "". Both at once would make Windows mix up their
    // saved layouts.
    static std::string physical_twin(const std::vector<uint8_t>& edid) {
        std::wstring ours = instance_id();
        UINT32 np = 0, nm = 0;
        if (GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &np, &nm) != ERROR_SUCCESS) return "";
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(np);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(nm);
        if (QueryDisplayConfig(QDC_ALL_PATHS, &np, paths.data(), &nm, modes.data(), nullptr) != ERROR_SUCCESS) return "";
        for (UINT32 i = 0; i < np; ++i) {
            if (!paths[i].targetInfo.targetAvailable) continue;
            DISPLAYCONFIG_TARGET_DEVICE_NAME tgt{};
            tgt.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof tgt, paths[i].targetInfo.adapterId, paths[i].targetInfo.id};
            if (DisplayConfigGetDeviceInfo(&tgt.header) || !tgt.monitorDevicePath[0]) continue;
            if (!ours.empty() && is_child_of(tgt.monitorDevicePath, ours)) continue;
            if (is_console(tgt)) continue;
            if (!tgt.flags.edidIdsValid || !edid_matches(edid, tgt.edidManufactureId, tgt.edidProductCodeId)) continue;
            return narrow(tgt.monitorFriendlyDeviceName[0] ? tgt.monitorFriendlyDeviceName
                          : tgt.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ? L"built-in display" : L"monitor");
        }
        return "";
    }

    // Installs (or updates) the driver package from its INF and makes sure the root device exists.
    // A root-enumerated driver (hwid: its hardware id; farpoint-idd by default, also farpoint-audio).
    static bool install(const std::string& inf, std::string* why, const wchar_t* hwid_id = FP_IDD_HARDWARE_ID) {
        std::wstring winf(inf.begin(), inf.end());
        if (!device_exists(hwid_id)) {
            GUID cls;
            wchar_t clsname[64];
            if (!SetupDiGetINFClassW(winf.c_str(), &cls, clsname, 64, nullptr)) { *why = "cannot read " + inf; return false; }
            HDEVINFO set = SetupDiCreateDeviceInfoList(&cls, nullptr);
            SP_DEVINFO_DATA d{};
            d.cbSize = sizeof d;
            std::wstring hwid = std::wstring(hwid_id) + L'\0' + L'\0';   // (a multi-string)
            bool ok = set != INVALID_HANDLE_VALUE &&
                      SetupDiCreateDeviceInfoW(set, clsname, &cls, nullptr, nullptr, DICD_GENERATE_ID, &d) &&
                      SetupDiSetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, reinterpret_cast<const BYTE*>(hwid.c_str()),
                                                        DWORD(hwid.size() * sizeof(wchar_t))) &&
                      SetupDiCallClassInstaller(DIF_REGISTERDEVICE, set, &d);
            DWORD err = GetLastError();
            if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set);
            if (!ok) { *why = "cannot create the device: error " + std::to_string(err); return false; }
        }
        BOOL reboot = FALSE;
        if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, hwid_id, winf.c_str(), INSTALLFLAG_FORCE, &reboot)) {
            *why = "driver install: error 0x" + hex(GetLastError()) + " (signed? test-signing on?)";
            return false;
        }
        return true;
    }
    // Removes the device (the package stays in the driver store).
    static int remove(const wchar_t* hwid_id = FP_IDD_HARDWARE_ID) {
        int n = 0;
        for_each_device([&](HDEVINFO set, SP_DEVINFO_DATA& d) { if (SetupDiCallClassInstaller(DIF_REMOVE, set, &d)) ++n; }, hwid_id);
        return n;
    }

private:
    static std::string narrow(const std::wstring& w) {
        std::string s;
        for (wchar_t c : w) s += c < 128 ? char(c) : '?';
        return s.rfind("\\\\.\\", 0) == 0 ? s.substr(4) : s;
    }
    // The farpoint-idd device's instance ID ("ROOT\DISPLAY\0000").
    static std::wstring instance_id() {
        std::wstring id;
        for_each_device([&](HDEVINFO set, SP_DEVINFO_DATA& d) {
            wchar_t buf[256];
            if (id.empty() && SetupDiGetDeviceInstanceIdW(set, &d, buf, 256, nullptr)) id = buf;
        });
        return id;
    }
    // A monitor (its device interface path, "\\?\DISPLAY#AWS2725#5&2f&0&UID4352#{guid}") is a child of the device
    // `parent` (an instance ID): farpoint-idd's monitors are its children in the device tree, whatever GPU
    // Windows attributes them to.
    static bool is_child_of(const wchar_t* monitor_path, const std::wstring& parent) {
        std::wstring p = monitor_path;
        if (p.rfind(L"\\\\?\\", 0) == 0) p = p.substr(4);
        size_t brace = p.rfind(L"#{");
        if (brace != std::wstring::npos) p = p.substr(0, brace);
        for (wchar_t& c : p) if (c == L'#') c = L'\\';
        DEVINST dn = 0, up = 0;
        wchar_t id[256];
        if (CM_Locate_DevNodeW(&dn, p.data(), CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS || CM_Get_Parent(&up, dn, 0) != CR_SUCCESS ||
            CM_Get_Device_IDW(up, id, 256, 0) != CR_SUCCESS)
            return false;
        return _wcsicmp(id, parent.c_str()) == 0;
    }
    // "ROOT\DISPLAY\0000" of the farpoint-idd device, as found in an adapter device path ("\\?\ROOT#DISPLAY#0000#{guid}").
    static std::wstring instance_path() {
        std::wstring id;
        for_each_device([&](HDEVINFO set, SP_DEVINFO_DATA& d) {
            wchar_t buf[256];
            if (id.empty() && SetupDiGetDeviceInstanceIdW(set, &d, buf, 256, nullptr)) id = buf;
        });
        for (wchar_t& c : id) c = c == L'\\' ? L'#' : wchar_t(towupper(c));
        return id;
    }
    // An EDID's manufacturer and product (bytes 8-11) against what Windows reports for a target (the byte
    // order of its fields isn't documented: both accepted).
    static bool edid_matches(const std::vector<uint8_t>& e, UINT16 mfg, UINT16 prod) {
        if (e.size() < 12) return false;
        UINT16 m_be = UINT16(e[8] << 8 | e[9]), m_le = UINT16(e[9] << 8 | e[8]);
        UINT16 p_le = UINT16(e[11] << 8 | e[10]), p_be = UINT16(e[10] << 8 | e[11]);
        return (mfg == m_be || mfg == m_le) && (prod == p_le || prod == p_be);
    }
    static bool same_device(const wchar_t* adapter_path, const std::wstring& ours) {
        std::wstring p = adapter_path;
        for (wchar_t& c : p) c = wchar_t(towupper(c));
        return p.find(ours + L"#") != std::wstring::npos;
    }
    static std::string hex(DWORD v) { char b[16]; std::snprintf(b, sizeof b, "%08lx", static_cast<unsigned long>(v)); return b; }
    template <typename F> static void for_each_device(F f, const wchar_t* hwid_id = FP_IDD_HARDWARE_ID) {
        HDEVINFO set = SetupDiGetClassDevsW(nullptr, nullptr, nullptr, DIGCF_ALLCLASSES);
        if (set == INVALID_HANDLE_VALUE) return;
        SP_DEVINFO_DATA d{};
        d.cbSize = sizeof d;
        for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &d); ++i) {
            wchar_t ids[512] = {};
            if (!SetupDiGetDeviceRegistryPropertyW(set, &d, SPDRP_HARDWAREID, nullptr, reinterpret_cast<BYTE*>(ids), sizeof ids - 4, nullptr)) continue;
            for (const wchar_t* p = ids; *p; p += wcslen(p) + 1)
                if (_wcsicmp(p, hwid_id) == 0) { f(set, d); break; }
        }
        SetupDiDestroyDeviceInfoList(set);
    }
    static bool device_exists(const wchar_t* hwid_id = FP_IDD_HARDWARE_ID) {
        bool found = false;
        for_each_device([&](HDEVINFO, SP_DEVINFO_DATA&) { found = true; }, hwid_id);
        return found;
    }
    bool ioctl(DWORD code, void* in, DWORD in_len, void* out, DWORD out_len) {
        DWORD got = 0;
        return h_ != INVALID_HANDLE_VALUE && DeviceIoControl(h_, code, in, in_len, out, out_len, &got, nullptr);
    }
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

// ---------------------------------------------------------------- refresh timing

// Windows composes virtual monitors on a grid of whole refresh periods counted from QPC zero (measured on the
// dev laptop, 2026-11-28: frames reach the driver 0.7 ms after each grid point), so a refresh rate also fixes
// where the refreshes fall. All of farpoint-idd's monitors are composed on one such grid: that of the monitor
// whose mode changed last. Windows' arithmetic overflows when QPC x numerator passes 2^63: the grid then no
// longer follows the rate (and the reported present times go wild), so numerators stay under max_num.
//
// rate_through and safe_max_num (the rate whose grid passes a QPC tick): phase_lock.h.

// ---------------------------------------------------------------- frames

// The driver's published monitor state, read-only (the session's power reporting).
class IddStateView {
public:
    ~IddStateView() {
        if (state_) UnmapViewOfFile(state_);
        if (map_) CloseHandle(map_);
    }
    // Windows has given the output's monitor a swap chain: it shows a desktop (not off, not in standby).
    bool active(unsigned output) {
        if (!state_ && !open()) return false;
        return output < FP_IDD_MAX_OUTPUTS && state_->out[output].connected && state_->out[output].active;
    }
    // The refresh rate Windows set for the output's mode (Hz = num / den), 0/0 if none yet.
    bool refresh(unsigned output, uint32_t& num, uint32_t& den) {
        if ((!state_ && !open()) || output >= FP_IDD_MAX_OUTPUTS) return false;
        num = state_->out[output].refresh_num;
        den = state_->out[output].refresh_den;
        return num && den;
    }

private:
    bool open() {
        if (!map_) map_ = OpenFileMappingW(FILE_MAP_READ, FALSE, FP_IDD_STATE_NAME);
        if (map_) state_ = static_cast<const fp_idd_state*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, sizeof(fp_idd_state)));
        return state_ != nullptr;
    }
    HANDLE map_ = nullptr;
    const fp_idd_state* state_ = nullptr;
};

// One virtual monitor's frames. GPU frame path (gpu set): each picture copied on the GPU into a pooled
// D3D11 texture of an FFmpeg hardware frames pool on the render adapter (hw_frame: BGRA, for NVENC / AMF
// to encode directly, converting to YUV themselves). CPU path: copied to memory as BGRX (out). Same
// interface as the Desktop Duplication capture.
class IddSource {
public:
    std::vector<uint8_t> out;
    uint32_t w = 0, h = 0;
    uint64_t ts_ns = 0;
    double readback_ms = 0;
    std::string lost_why;
    bool gpu = false;              // set before next(): hand the picture over as a D3D11 frame when possible
    bool dev_lock = true;          // (testing) take the device lock around keyed mutex and copy
    AVFrame* hw_frame = nullptr;   // gpu: the new picture; the caller takes it (and sets this to nullptr)
    int64_t acquired_qpc = 0;      // when the driver received the new picture (QPC), and the mode's refresh rate
    uint32_t refresh_num = 0, refresh_den = 0;

    ~IddSource() { close(); }
    bool open(unsigned output, std::string* why) {
        close();
        output_ = output;
        map_ = OpenFileMappingW(FILE_MAP_READ, FALSE, FP_IDD_STATE_NAME);
        if (map_) state_ = static_cast<const fp_idd_state*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, sizeof(fp_idd_state)));
        wchar_t name[64];
        swprintf(name, 64, FP_IDD_EVENT_FMT, output);
        event_ = OpenEventW(SYNCHRONIZE, FALSE, name);
        if (!state_ || !event_) { *why = "farpoint-idd shared state: error " + std::to_string(GetLastError()); close(); return false; }
        return true;
    }
    void close() {
        drop_textures();
        av_frame_free(&hw_frame);
        av_buffer_unref(&hw_frames_);
        av_buffer_unref(&hw_device_);
        d3d11va_ = nullptr;
        dev_.Reset();
        ctx_.Reset();
        if (state_) UnmapViewOfFile(state_);
        if (map_) CloseHandle(map_);
        if (event_) CloseHandle(event_);
        state_ = nullptr; map_ = nullptr; event_ = nullptr;
        last_seq_ = -1;
    }
    bool ok() const { return state_ != nullptr; }
    // Monitor state as the driver has it (for the session's log and power reporting).
    bool active() const { return state_ && state_->out[output_].active; }
    uint64_t replaced() const { return state_ ? state_->out[output_].replaced : 0; }

    // 1: a new picture in `out`; 0: nothing new within timeout_ms; -1: failed (open again).
    int next(int timeout_ms) {
        const fp_idd_output_state& s = state_->out[output_];
        int64_t seq = read_seq(s);
        if (seq == last_seq_ || seq == 0) {   // nothing new published yet: wait for the driver's signal
            WaitForSingleObject(event_, DWORD(timeout_ms));
            seq = read_seq(s);
            if (seq == last_seq_ || seq == 0) return 0;
        }
        fp_idd_output_state snap;
        for (int tries = 0;; ++tries) {   // seqlock read
            int64_t a = read_seq(s);
            std::memcpy(&snap, const_cast<const fp_idd_output_state*>(&s), sizeof snap);
            MemoryBarrier();
            if (!(a & 1) && a == read_seq(s)) { seq = a; break; }
            if (tries > 1000) return 0;
            YieldProcessor();
        }
        uint64_t t0 = mono_ns();
        if (!dev_ || snap.adapter_luid_low != luid_.LowPart || snap.adapter_luid_high != luid_.HighPart) {
            if (!make_device(snap)) return -1;
        }
        if (snap.gen != gen_ || !tex_[snap.slot]) {
            drop_textures();
            for (unsigned i = 0; i < FP_IDD_SLOTS; ++i) {
                wchar_t name[96];
                swprintf(name, 96, FP_IDD_TEXTURE_FMT, output_, snap.gen, i);
                HRESULT hr = dev_->OpenSharedResourceByName(name, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                            __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(tex_[i].GetAddressOf()));
                if (SUCCEEDED(hr)) hr = tex_[i].As(&km_[i]);
                if (FAILED(hr)) {
                    char n8[96];
                    std::snprintf(n8, sizeof n8, "%ls", name);
                    lost_why = std::string("open shared texture ") + n8 + ": " + hex(hr);
                    drop_textures();
                    // Gone already (E_INVALIDARG / not found): Windows replaced the monitor's swap chain and the
                    // driver dropped this generation; the next picture names the new one. Not a lost device:
                    // wait for it (rebuilding the device here raced the encoder's first open).
                    if ((hr == E_INVALIDARG || hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) && ++gone_ < 50) {
                        last_seq_ = seq;
                        return 0;
                    }
                    gone_ = 0;
                    return -1;
                }
            }
            gen_ = snap.gen;
            gone_ = 0;
            D3D11_TEXTURE2D_DESC d;
            tex_[0]->GetDesc(&d);
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags = 0;
            staging_.Reset();
            if (FAILED(dev_->CreateTexture2D(&d, nullptr, &staging_))) { lost_why = "staging texture"; return -1; }
            if (d.Format != DXGI_FORMAT_B8G8R8A8_UNORM) { lost_why = "unsupported format " + std::to_string(int(d.Format)); return -1; }
        }
        // GPU frame path: the device is shared with the encoder (NVENC), which FFmpeg drives without the
        // device lock; keyed-mutex and copy calls racing NVENC's on one device deadlocked in the NVIDIA
        // driver. So everything on it goes under the device lock, which the encoder thread takes as well.
        struct DevLock {
            AVD3D11VADeviceContext* d;
            explicit DevLock(AVD3D11VADeviceContext* x) : d(x) { if (d) d->lock(d->lock_ctx); }
            ~DevLock() { if (d) d->unlock(d->lock_ctx); }
        } dev_lock_(gpu && dev_lock ? d3d11va_ : nullptr);
        HRESULT hr = km_[snap.slot]->AcquireSync(0, 100);
        if (hr != S_OK) { last_seq_ = seq; return 0; }   // (the driver is never slow to release: skip this one)
        acquired_qpc = snap.acquire_qpc;
        refresh_num = snap.refresh_num;
        refresh_den = snap.refresh_den;
        // Never in the future (Windows gives the time the frame is to be displayed): latency is from here.
        uint64_t present = snap.present_qpc ? qpc_to_ns(uint64_t(snap.present_qpc)) : t0;
        if (gpu && hw_device_ && ensure_frames(snap.width, snap.height)) {
            AVFrame* f = av_frame_alloc();
            if (f && av_hwframe_get_buffer(hw_frames_, f, 0) == 0) {
                auto* dst = reinterpret_cast<ID3D11Texture2D*>(f->data[0]);
                UINT index = UINT(reinterpret_cast<intptr_t>(f->data[1]));
                ctx_->CopySubresourceRegion(dst, index, 0, 0, 0, tex_[snap.slot].Get(), 0, nullptr);
                km_[snap.slot]->ReleaseSync(0);   // (orders the copy before the driver's next write)
                av_frame_free(&hw_frame);
                hw_frame = f;
                w = snap.width;
                h = snap.height;
                last_seq_ = seq;
                ts_ns = std::min(present, t0);
                readback_ms = (double(mono_ns()) - double(t0)) / 1e6;
                return 1;
            }
            av_frame_free(&f);   // every pooled texture in use: this picture is skipped (a newer one follows)
            km_[snap.slot]->ReleaseSync(0);
            last_seq_ = seq;
            return 0;
        }
        ctx_->CopyResource(staging_.Get(), tex_[snap.slot].Get());
        km_[snap.slot]->ReleaseSync(0);
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &m))) { lost_why = "map"; return -1; }
        w = snap.width;
        h = snap.height;
        out.resize(size_t(w) * h * 4);
        for (uint32_t y = 0; y < h; ++y)
            std::memcpy(out.data() + size_t(y) * w * 4, static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, size_t(w) * 4);
        ctx_->Unmap(staging_.Get(), 0);
        last_seq_ = seq;
        ts_ns = std::min(present, t0);
        readback_ms = (double(mono_ns()) - double(t0)) / 1e6;
        return 1;
    }

private:
    // (The mapping is read-only: no interlocked operation, which would write. Aligned 64-bit reads are atomic on x64.)
    static int64_t read_seq(const fp_idd_output_state& s) {
        int64_t v = *static_cast<const volatile int64_t*>(&s.seq);
        MemoryBarrier();
        return v;
    }
    static std::string hex(HRESULT hr) { char b[16]; std::snprintf(b, sizeof b, "0x%08lx", static_cast<unsigned long>(hr)); return b; }
    bool make_device(const fp_idd_output_state& s) {
        drop_textures();
        av_buffer_unref(&hw_frames_);
        av_buffer_unref(&hw_device_);
        d3d11va_ = nullptr;
        dev_.Reset();
        ctx_.Reset();
        luid_.LowPart = s.adapter_luid_low;
        luid_.HighPart = s.adapter_luid_high;
        Microsoft::WRL::ComPtr<IDXGIFactory4> f;
        Microsoft::WRL::ComPtr<IDXGIAdapter> a;
        HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(f.GetAddressOf()));
        if (SUCCEEDED(hr)) hr = f->EnumAdapterByLuid(luid_, __uuidof(IDXGIAdapter), reinterpret_cast<void**>(a.GetAddressOf()));
        Microsoft::WRL::ComPtr<ID3D11Device> d;
        HRESULT hr2 = hr;
        if (SUCCEEDED(hr))   // video support: FFmpeg's D3D11 device wants it (the GPU frame path)
            hr2 = D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0,
                                    D3D11_SDK_VERSION, &d, nullptr, &ctx_);
        if (SUCCEEDED(hr) && FAILED(hr2))
            hr = D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &d, nullptr, &ctx_);
        if (SUCCEEDED(hr)) hr = d.As(&dev_);
        if (FAILED(hr)) { lost_why = "render adapter device: " + hex(hr); return false; }
        if (SUCCEEDED(hr2)) {   // the same device as an FFmpeg hardware device, for the GPU frame path
            AVBufferRef* b = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
            auto* dc = b ? reinterpret_cast<AVHWDeviceContext*>(b->data) : nullptr;
            if (dc) {
                auto* d3 = static_cast<AVD3D11VADeviceContext*>(dc->hwctx);
                d3->device = d.Get();
                d3->device->AddRef();
                if (av_hwdevice_ctx_init(b) == 0) { hw_device_ = b; d3d11va_ = d3; }
                else av_buffer_unref(&b);
            }
        }
        gen_ = 0;
        return true;
    }
    // The pool of D3D11 textures pictures are copied into (GPU frame path), for this size.
    bool ensure_frames(uint32_t fw, uint32_t fh) {
        if (hw_frames_ && fw == frames_w_ && fh == frames_h_) return true;
        av_buffer_unref(&hw_frames_);
        AVBufferRef* b = av_hwframe_ctx_alloc(hw_device_);
        if (!b) return false;
        auto* fc = reinterpret_cast<AVHWFramesContext*>(b->data);
        fc->format = AV_PIX_FMT_D3D11;
        fc->sw_format = AV_PIX_FMT_BGRA;
        fc->width = int(fw);
        fc->height = int(fh);
        fc->initial_pool_size = 8;   // staged + being encoded + the encoder's own queue, with room
        static_cast<AVD3D11VAFramesContext*>(fc->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
        if (av_hwframe_ctx_init(b) < 0) { av_buffer_unref(&b); return false; }
        hw_frames_ = b;
        frames_w_ = fw;
        frames_h_ = fh;
        return true;
    }
    void drop_textures() {
        for (unsigned i = 0; i < FP_IDD_SLOTS; ++i) { km_[i].Reset(); tex_[i].Reset(); }
        staging_.Reset();
        gen_ = 0;
    }

    unsigned output_ = 0;
    HANDLE map_ = nullptr, event_ = nullptr;
    const fp_idd_state* state_ = nullptr;
    int64_t last_seq_ = -1;
    LUID luid_{};
    uint32_t gen_ = 0;
    unsigned gone_ = 0;               // pictures in a row naming a texture generation that is already gone
    Microsoft::WRL::ComPtr<ID3D11Device1> dev_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex_[FP_IDD_SLOTS], staging_;
    Microsoft::WRL::ComPtr<IDXGIKeyedMutex> km_[FP_IDD_SLOTS];
    AVBufferRef* hw_device_ = nullptr;   // FFmpeg D3D11 device (dev_), GPU frame path
    AVBufferRef* hw_frames_ = nullptr;   // its texture pool
    AVD3D11VADeviceContext* d3d11va_ = nullptr;
    uint32_t frames_w_ = 0, frames_h_ = 0;
};

}  // namespace fp
