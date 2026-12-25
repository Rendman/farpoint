// farpoint-client: Farpoint client for Farstation, M2 slice.
//
// One session with a farpoint-host (protocol: common/farpoint_proto.h):
//   * reports the connected monitors (KMS connectors) and gets one H.264 stream
//     per monitor;
//   * reassembles each stream from UDP, asks for a keyframe on loss, decodes
//     with VAAPI and has the GPU's video processor scale/convert each frame
//     into a scanout buffer of the monitor's mode;
//   * presents with its own KMS page flips per monitor, newest frame wins, on
//     its own virtual terminal (the X/MATE session keeps its VT);
//   * grabs keyboards and mice (evdev) and forwards them on the control
//     channel. Ctrl+Alt+F1..F12 switches VT, Ctrl+Alt+Shift+Esc quits; held
//     keys are released on device removal, VT switch and exit;
//   * Ctrl+Alt+Shift+Space opens Farstation's controls (client/panel.h) on an overlay plane over the
//     video of one monitor; while open, the keyboard and mouse work them instead of the host;
//   * after the first session went live, a lost connection (closed, 3 s without a word from the
//     host, or the host restarting) keeps the VT and monitors, shows a "reconnecting" notice and
//     connects again every second; a fresh handshake brings new streams and audio.
//
//   farpoint-client HOST [--port N] [--udp-port N] [--vt N] [--card PATH] [--render PATH]
//                   [--decode vaapi|sw] [--present kms|none] [--monitors N] [--order DP-1,DP-2] [--layout FILE]
//                   [--mode WxH[@HZ]] [--no-input] [--seconds N] [--status-file PATH --status-id ID]
//
// --present none (with --monitors N) decodes without a display: loopback tests.
// --decode sw is a labelled CPU path (decode + swscale into dumb buffers).
// Logs one JSON line per stream per second plus session events on stdout; the
// same counters go to the host as STATS so one log covers both ends.
#include "audio_out.h"
#include "mic_in.h"
#include "usb_forward.h"
#include "cam_in.h"
#include "panel.h"
#include "layout.h"
#include "../common/farpoint_proto.h"
#include "../common/farpoint_offset.h"
#include "../common/farpoint_time.h"
#include "../common/farpoint_tls.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libswscale/swscale.h>
}

#include <arpa/inet.h>
#include <drm_fourcc.h>
#include <execinfo.h>
#include <fstream>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <linux/vt.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <dirent.h>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_stop{false};
std::mutex g_log_mutex;

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
// Every JSON line gets the wall-clock time first ("ts"), to line it up with the host's log.
void logf(const char* fmt, ...) {
    char small[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(small, sizeof small, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    std::string line(small, std::min(size_t(n), sizeof small - 1));
    if (size_t(n) >= sizeof small) {
        line.assign(size_t(n) + 1, '\0');
        va_start(ap, fmt);
        std::vsnprintf(line.data(), line.size(), fmt, ap);
        va_end(ap);
        line.resize(size_t(n));
    }
    std::string out = fp::stamped(line, fp::wall_stamp());
    std::lock_guard<std::mutex> l(g_log_mutex);
    std::fputs(out.c_str(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))];
}

// ---------------------------------------------------------------- control channel

// The control connection: TLS to the host, its key pinned (see common/farpoint_tls.h). The input thread
// sends while the main thread reads and replaces it.
struct Control {
    int fd = -1;                          // the connection's socket, for poll (-1: none)
    std::unique_ptr<fp::TlsConn> conn;    // under m
    std::mutex m;
    std::atomic<int64_t> offset_ns{0};   // host_mono - client_mono
    std::atomic<bool> have_offset{false};
    std::atomic<int64_t> rtt_ns{INT64_MAX};   // the exchange the offset comes from (stats)
    fp::ClockOffset clock;                    // under m
    // A new connection (or null: none, sends are dropped). The clock offset is measured again.
    void set(std::unique_ptr<fp::TlsConn> c) {
        std::unique_ptr<fp::TlsConn> old;
        {
            std::lock_guard<std::mutex> l(m);
            old = std::move(conn);
            conn = std::move(c);
            fd = conn ? conn->fd : -1;
            clock.reset();
            rtt_ns = INT64_MAX;
            have_offset = false;
        }
    }
    bool send(const std::string& line) {
        std::lock_guard<std::mutex> l(m);
        return conn && conn->write_all(line + "\n");
    }
    // >0 bytes, 0 closed, -1 error, -2 nothing now.
    ssize_t read(void* buf, size_t n) {
        std::lock_guard<std::mutex> l(m);
        return conn ? conn->read(buf, n) : -1;
    }
    // A goodbye the host is sure to read. Closing with unread data here resets the connection, and a
    // Windows host discards what it hadn't read yet, the BYE with it (it would then hold the session's
    // monitors for a reconnect): read until the host closes, at most timeout_ms. Main thread only.
    void bye(const std::string& reason, int timeout_ms = 300) {
        if (!send("BYE reason=" + reason)) return;
        char buf[4096];
        uint64_t end = fp::mono_ns() + uint64_t(timeout_ms) * 1000000ull;
        while (fp::mono_ns() < end) {
            ssize_t n = read(buf, sizeof buf);
            if (n == 0 || n == -1) break;
            if (n == -2) {
                pollfd p{fd, POLLIN, 0};
                poll(&p, 1, 20);
            }
        }
    }
    bool media_key(fp::MediaKey& k) {
        std::lock_guard<std::mutex> l(m);
        return conn && fp::derive_media_key(*conn, k);
    }
    bool mic_key(fp::MediaKey& k) {
        std::lock_guard<std::mutex> l(m);
        return conn && fp::derive_mic_key(*conn, k);
    }
} g_ctrl;

// ---------------------------------------------------------------- paired hosts

// <state>/hosts: one paired host per line, "<address> <certificate SHA-256> <MAC or -> <name>" (the
// machine chooser edits it too). Lines from before the MAC column ("<address> <SHA-256> <name>") read fine.
struct PairedHost { std::string addr, fpr, mac = "-", name; };
bool looks_like_mac(const std::string& t) {
    unsigned b[6];
    return t == "-" || (t.size() == 17 && std::sscanf(t.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6);
}
std::vector<PairedHost> load_hosts(const std::string& dir) {
    std::vector<PairedHost> v;
    std::istringstream is(fp::read_file(dir + "/hosts"));
    for (std::string line; std::getline(is, line);) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ls(line);
        PairedHost h;
        if (!(ls >> h.addr >> h.fpr)) continue;
        std::string rest;
        std::getline(ls >> std::ws, rest);
        size_t sp = rest.find(' ');
        std::string first = rest.substr(0, sp);
        if (looks_like_mac(first)) {
            h.mac = first;
            h.name = sp == std::string::npos ? h.addr : rest.substr(sp + 1);
        } else {
            h.name = rest;
        }
        v.push_back(h);
    }
    return v;
}
bool save_hosts(const std::string& dir, const std::vector<PairedHost>& v) {
    std::string text = "# Farpoint hosts this client is paired with: <address> <certificate SHA-256> <MAC or -> <name>\n";
    for (auto& h : v) text += h.addr + " " + h.fpr + " " + (h.mac.empty() ? "-" : h.mac) + " " + h.name + "\n";
    return fp::write_file(dir + "/hosts", text, 0664);   // not secret: the chooser reads it as the desktop user
}

// The TLS handshake on a connected socket, then the host's key against the paired one.
// Returns the connection, or null with *why (*fatal: retrying won't help, e.g. not paired).
std::unique_ptr<fp::TlsConn> secure(SSL_CTX* tls, int fd, const std::string& host, const std::string& state_dir,
                                    std::string* why, bool* fatal) {
    auto c = std::make_unique<fp::TlsConn>();
    *fatal = false;
    if (!c->handshake(tls, fd, false, 3000, why)) return nullptr;
    for (auto& h : load_hosts(state_dir)) {
        if (h.addr != host) continue;
        if (h.fpr == c->peer_fingerprint) return c;
        *why = "the workstation's key changed (" + fp::short_fingerprint(c->peer_fingerprint) + ", paired " +
               fp::short_fingerprint(h.fpr) + "): pair again if it was reinstalled";
        *fatal = true;
        return nullptr;
    }
    *why = "not paired with " + host + " yet";
    *fatal = true;
    return nullptr;
}

// ---------------------------------------------------------------- KMS outputs

struct ScanoutBuf {
    uint32_t fb = 0, handle = 0;
    VASurfaceID surface = VA_INVALID_SURFACE;   // VAAPI path
    uint8_t* map = nullptr;                     // sw path (dumb buffer)
    uint32_t pitch = 0;
    uint64_t size = 0;
};

struct VaConv {   // per output: video processor that scales/converts decoded surfaces into scanout surfaces
    VADisplay dpy = nullptr;
    VAConfigID cfg = VA_INVALID_ID;
    VAContextID ctx = VA_INVALID_ID;
    bool ok = false;
};

struct Ready {                 // a converted frame waiting for its flip
    int buf = -1;
    uint64_t host_ts = 0, decoded_ns = 0;
    uint32_t frame = 0;
    double to_next_ms = -1;    // predicted time to the next vblank when it became ready
};

// --margin-min MS: the adaptive margin never goes below this (2-8 ms). Some hosts miss more vblanks
// below about 3 ms however calm the stream (Linux host, 2026-12-24); 2 ms suits the rest.
double g_margin_min_ms = 2.0;
struct Output {
    int index = 0;             // monitor index reported to the host (left to right)
    std::string conn;
    uint32_t connector = 0, crtc = 0, plane = 0, mode_blob = 0;
    uint32_t overlay = 0;                      // an ARGB overlay plane on this CRTC (the controls sidebar), 0 = none
    drmModeModeInfo mode{};
    uint32_t edid_serial = 0;
    std::string model;
    std::vector<uint8_t> edid;                 // base block, sent to the host as the monitor's identity
    std::vector<ScanoutBuf> bufs;              // decode targets
    VaConv vc;                                 // VAAPI scaler/converter into bufs (set up once, at start)
    ScanoutBuf black;                          // shown until the first frame (and for monitors without a stream)
    ScanoutBuf notice;                         // "reconnecting" screen while the connection is lost
    fp::Canvas notice_bg, notice_c;            // its background (Farstation's wallpaper), and bg + text
    int displayed = -1, pending = -1;          // indexes into bufs; displayed -1 = black
    std::mutex m;
    Ready ready;                               // newest converted frame (buf -1 = none)
    uint64_t pending_host_ts = 0;
    // props
    uint32_t p_fb = 0, p_crtc_id = 0, p_src_w = 0, p_src_h = 0, p_crtc_w = 0, p_crtc_h = 0,
             p_src_x = 0, p_src_y = 0, p_crtc_x = 0, p_crtc_y = 0, p_conn_crtc = 0, p_active = 0, p_mode = 0;
    uint32_t po_fb = 0, po_crtc_id = 0, po_src_x = 0, po_src_y = 0, po_src_w = 0, po_src_h = 0, po_crtc_x = 0,
             po_crtc_y = 0, po_crtc_w = 0, po_crtc_h = 0;   // overlay plane props
    // per-second stats (present thread)
    std::atomic<uint64_t> presented{0}, replaced{0};
    std::mutex lat_m;
    std::vector<double> latency_ms, flip_interval_ms;
    uint64_t last_flip_ns = 0;
    // phase locking: how long before the next vblank each frame became ready to flip
    std::atomic<uint64_t> last_vblank_ns{0};
    double period_ns = 16666667;
    std::vector<double> phase_err_ms;            // wrapped error from the target, per frame (lat_m)
    std::vector<double> phase_ms;                // raw time to the next vblank (lat_m), for stats
    uint64_t pending_ready_ns = 0;               // when the frame now pending became ready
    double pending_to_next_ms = -1;
    bool pending_prompt = false;                 // committed as soon as it was ready (not queued)
    std::atomic<uint64_t> flips_on_time{0}, flips_missed{0};   // per second; misses of prompt commits only
    std::atomic<uint64_t> queued_late{0}, late_drops{0};       // per second
    uint64_t last_ready_ns = 0;
    double arrival_ema_ns = 0;                   // smoothed interval between ready frames
    unsigned refresh_gaps = 0;                   // the last gaps between ready frames: bit set = about one refresh
    // Frames should be ready this long before the panel's vblank: decode jitter plus the display
    // path's commit deadline. Adapted: raised when flips miss their vblank, trimmed when clean.
    double target_ms = std::max(3.5, g_margin_min_ms);
    int clean_seconds = 0;
    // A raise must pay off. kMarginCheckS steady seconds (10 flips or more, about the full rate) after the
    // first raise of a run, the margin goes back to where the run began for kMarginCheckS steady seconds:
    // unless misses there are 1.3x those at the raised margin or more, the raise was futile and the margin
    // stays there for kMarginHoldS counted seconds, neither raised nor trimmed below it; else the raised
    // margin comes back, and the next run is judged against it. Misses no margin can fix (a host encoder
    // stalling, a game's own hitches) raised it to 4-6 ms for hours: 2% of frames late at 2 ms and at 6 ms
    // alike, 5 ms more latency (Linux host, 2026-12-23). Comparing with the minute before the raise instead
    // judged nearly every raise futile: that minute is the calm before the misses that caused the raise
    // (2026-12-24).
    double raise_base_ms = -1;                   // where the current raise run began (-1: none)
    int raise_age = 0;                           // steady seconds of the window (raised, then probe); <0 settling
    uint64_t hi_missed = 0, hi_flips = 0;        // misses at the raised margin
    uint64_t lo_missed = 0, lo_flips = 0;        // misses at the base margin (probe)
    double probe_back_ms = 0;                    // the raised margin, while probing (0: no probe)
    int raise_hold = 0;                          // counted seconds left without raises
    double hold_floor_ms = g_margin_min_ms;      // no trim below this while raise_hold runs
    // The host desktop switched this monitor's virtual twin off (idle): the real one is in standby
    // (CRTC inactive). Main thread only.
    bool powered_off = false;
    bool host_on = true;                         // what the host last asked for (POWER)
    uint64_t power_on_ns = 0;                   // when it was last switched back on
};

struct Display {
    int fd = -1;
    bool kms = false;
    std::vector<std::unique_ptr<Output>> outs;
    int wake = -1;             // eventfd: a new frame is ready
    std::atomic<bool> master{false};
    bool notice = false;       // the outputs show their notice buffer (connection lost)
};
Display g_disp;


// Session audio (played in step with the video) and the video delay it follows.
std::unique_ptr<fp::AudioOut> g_audio;
std::atomic<double> g_video_delay_ms{17.0};    // smoothed commit->screen delay over all monitors
bool g_want_audio = true;
bool g_want_mic = true;                        // --no-mic: don't offer Farstation's microphone
bool g_want_usb = true;                        // --no-usb: don't attach Farstation's USB devices to the workstation
bool g_want_cam = true;                        // --no-camera: don't offer Farstation's webcam
double g_audio_offset_ms = 0;                  // --audio-offset: user trim (+ later)

uint32_t prop_id(int fd, uint32_t obj, uint32_t type, const char* name) {
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, obj, type);
    uint32_t id = 0;
    for (uint32_t i = 0; props && i < props->count_props && !id; ++i) {
        drmModePropertyRes* p = drmModeGetProperty(fd, props->props[i]);
        if (p && !std::strcmp(p->name, name)) id = p->prop_id;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

void read_edid(int fd, uint32_t connector, uint32_t& serial, std::string& model, std::vector<uint8_t>& raw) {
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, connector, DRM_MODE_OBJECT_CONNECTOR);
    for (uint32_t i = 0; props && i < props->count_props; ++i) {
        drmModePropertyRes* p = drmModeGetProperty(fd, props->props[i]);
        if (p && !std::strcmp(p->name, "EDID") && props->prop_values[i]) {
            drmModePropertyBlobRes* b = drmModeGetPropertyBlob(fd, uint32_t(props->prop_values[i]));
            if (b && b->length >= 128) {
                auto* e = static_cast<const uint8_t*>(b->data);
                raw.assign(e, e + 128);
                serial = e[12] | e[13] << 8 | e[14] << 16 | uint32_t(e[15]) << 24;
                for (int d = 54; d < 126; d += 18)
                    if (e[d] == 0 && e[d + 1] == 0 && e[d + 3] == 0xFC) {
                        for (int k = 5; k < 18 && e[d + k] != '\n'; ++k) model += char(e[d + k]);
                    }
            }
            drmModeFreePropertyBlob(b);
        }
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    while (!model.empty() && model.back() == ' ') model.pop_back();
    for (char& c : model) if (c == ' ') c = '_';
}

// Picks the mode: requested WxH[@Hz], else the preferred resolution at the refresh closest to 60 Hz
// (the farpoint outputs run at 60.000 Hz; a mismatch shows up as repeats or drops).
drmModeModeInfo pick_mode(drmModeConnector* c, unsigned want_w, unsigned want_h, double want_hz) {
    drmModeModeInfo best = c->modes[0];
    unsigned pw = 0, ph = 0;
    for (int i = 0; i < c->count_modes; ++i)
        if (c->modes[i].type & DRM_MODE_TYPE_PREFERRED) { pw = c->modes[i].hdisplay; ph = c->modes[i].vdisplay; }
    if (!want_w) { want_w = pw ? pw : c->modes[0].hdisplay; want_h = ph ? ph : c->modes[0].vdisplay; }
    double target = want_hz > 0 ? want_hz : 60.0, best_d = 1e9;
    for (int i = 0; i < c->count_modes; ++i) {
        const drmModeModeInfo& m = c->modes[i];
        if (m.hdisplay != want_w || m.vdisplay != want_h || (m.flags & DRM_MODE_FLAG_INTERLACE)) continue;
        double hz = double(m.clock) * 1000.0 / (double(m.htotal) * m.vtotal);
        if (std::fabs(hz - target) < best_d) { best_d = std::fabs(hz - target); best = m; }
    }
    return best;
}

double mode_hz(const drmModeModeInfo& m) { return double(m.clock) * 1000.0 / (double(m.htotal) * m.vtotal); }

bool open_display(const std::string& card, std::vector<std::string> order, const std::string& layout, unsigned want_w,
                  unsigned want_h, double want_hz) {
    g_disp.fd = open(card.c_str(), O_RDWR | O_CLOEXEC);
    if (g_disp.fd < 0) { perror(card.c_str()); return false; }
    drmSetClientCap(g_disp.fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    if (drmSetClientCap(g_disp.fd, DRM_CLIENT_CAP_ATOMIC, 1)) { perror("atomic"); return false; }
    drmModeRes* res = drmModeGetResources(g_disp.fd);
    drmModePlaneRes* pres = drmModeGetPlaneResources(g_disp.fd);
    std::set<uint32_t> used_crtcs, used_overlays;
    std::vector<std::unique_ptr<Output>> found;
    for (int i = 0; i < res->count_connectors; ++i) {
        drmModeConnector* c = drmModeGetConnector(g_disp.fd, res->connectors[i]);
        if (!c) continue;
        if (c->connection != DRM_MODE_CONNECTED || c->count_modes == 0) { drmModeFreeConnector(c); continue; }
        auto o = std::make_unique<Output>();
        o->connector = c->connector_id;
        o->conn = std::string(drmModeGetConnectorTypeName(c->connector_type)) + "-" +
                  std::to_string(c->connector_type_id);
        o->mode = pick_mode(c, want_w, want_h, want_hz);
        read_edid(g_disp.fd, c->connector_id, o->edid_serial, o->model, o->edid);
        for (int e = 0; e < c->count_encoders && !o->crtc; ++e) {
            drmModeEncoder* enc = drmModeGetEncoder(g_disp.fd, c->encoders[e]);
            for (int k = 0; enc && k < res->count_crtcs; ++k)
                if ((enc->possible_crtcs & (1u << k)) && !used_crtcs.count(res->crtcs[k])) {
                    o->crtc = res->crtcs[k];
                    used_crtcs.insert(o->crtc);
                    int crtc_idx = k;
                    for (uint32_t p = 0; p < pres->count_planes && !o->plane; ++p) {
                        drmModePlane* pl = drmModeGetPlane(g_disp.fd, pres->planes[p]);
                        uint32_t type_prop = prop_id(g_disp.fd, pl->plane_id, DRM_MODE_OBJECT_PLANE, "type");
                        drmModeObjectProperties* props =
                            drmModeObjectGetProperties(g_disp.fd, pl->plane_id, DRM_MODE_OBJECT_PLANE);
                        bool primary = false;
                        for (uint32_t q = 0; q < props->count_props; ++q)
                            if (props->props[q] == type_prop && props->prop_values[q] == DRM_PLANE_TYPE_PRIMARY)
                                primary = true;
                        drmModeFreeObjectProperties(props);
                        if (primary && (pl->possible_crtcs & (1u << crtc_idx))) o->plane = pl->plane_id;
                        drmModeFreePlane(pl);
                    }
                    // An overlay plane that takes ARGB8888 and no other CRTC uses: the controls sidebar.
                    for (uint32_t p = 0; p < pres->count_planes && !o->overlay; ++p) {
                        drmModePlane* pl = drmModeGetPlane(g_disp.fd, pres->planes[p]);
                        if (!pl) continue;
                        bool argb = false;
                        for (uint32_t f = 0; f < pl->count_formats; ++f) argb |= pl->formats[f] == DRM_FORMAT_ARGB8888;
                        uint32_t type_prop = prop_id(g_disp.fd, pl->plane_id, DRM_MODE_OBJECT_PLANE, "type");
                        drmModeObjectProperties* props =
                            drmModeObjectGetProperties(g_disp.fd, pl->plane_id, DRM_MODE_OBJECT_PLANE);
                        bool overlay = false;
                        for (uint32_t q = 0; props && q < props->count_props; ++q)
                            if (props->props[q] == type_prop && props->prop_values[q] == DRM_PLANE_TYPE_OVERLAY)
                                overlay = true;
                        drmModeFreeObjectProperties(props);
                        if (overlay && argb && (pl->possible_crtcs & (1u << crtc_idx)) && !used_overlays.count(pl->plane_id)) {
                            o->overlay = pl->plane_id;
                            used_overlays.insert(pl->plane_id);
                        }
                        drmModeFreePlane(pl);
                    }
                    break;
                }
            drmModeFreeEncoder(enc);
        }
        drmModeFreeConnector(c);
        if (!o->crtc || !o->plane) { logf("{\"event\":\"warning\",\"what\":\"no crtc/plane for %s\"}", o->conn.c_str()); continue; }
        found.push_back(std::move(o));
    }
    drmModeFreePlaneResources(pres);
    drmModeFreeResources(res);
    // Left to right: --order if given, else the desktop's saved layout (--layout, MATE's monitors.xml),
    // else connector name order (DP-1 left, DP-2 right).
    if (!order.empty()) {
        logf("{\"event\":\"layout\",\"from\":\"--order\"}");
    } else if (!layout.empty()) {
        std::vector<std::string> conns;
        for (const auto& o : found) conns.push_back(o->conn);
        std::string why = "cannot read the file";
        if (FILE* f = std::fopen(layout.c_str(), "r")) {
            std::string xml;
            char buf[4096];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) xml.append(buf, n);
            std::fclose(f);
            order = fp::layout_order(xml, conns, &why);
        }
        std::string list;
        for (const auto& c : order) list += (list.empty() ? "" : ",") + c;
        if (!order.empty())
            logf("{\"event\":\"layout\",\"from\":\"%s\",\"order\":\"%s\"}", layout.c_str(), list.c_str());
        else
            logf("{\"event\":\"layout\",\"from\":\"connector names\",\"why\":\"%s\"}", why.c_str());
    }
    std::sort(found.begin(), found.end(), [&](const auto& a, const auto& b) {
        auto ia = std::find(order.begin(), order.end(), a->conn), ib = std::find(order.begin(), order.end(), b->conn);
        if (ia != ib) return ia < ib;
        return a->conn < b->conn;
    });
    for (auto& o : found) {
        if (!order.empty() && std::find(order.begin(), order.end(), o->conn) == order.end()) continue;
        o->index = int(g_disp.outs.size());
        auto P = [&](uint32_t obj, uint32_t t, const char* n) { return prop_id(g_disp.fd, obj, t, n); };
        o->p_fb = P(o->plane, DRM_MODE_OBJECT_PLANE, "FB_ID");
        o->p_crtc_id = P(o->plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
        o->p_src_x = P(o->plane, DRM_MODE_OBJECT_PLANE, "SRC_X");
        o->p_src_y = P(o->plane, DRM_MODE_OBJECT_PLANE, "SRC_Y");
        o->p_src_w = P(o->plane, DRM_MODE_OBJECT_PLANE, "SRC_W");
        o->p_src_h = P(o->plane, DRM_MODE_OBJECT_PLANE, "SRC_H");
        o->p_crtc_x = P(o->plane, DRM_MODE_OBJECT_PLANE, "CRTC_X");
        o->p_crtc_y = P(o->plane, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
        o->p_crtc_w = P(o->plane, DRM_MODE_OBJECT_PLANE, "CRTC_W");
        o->p_crtc_h = P(o->plane, DRM_MODE_OBJECT_PLANE, "CRTC_H");
        o->p_conn_crtc = P(o->connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
        o->p_active = P(o->crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE");
        o->p_mode = P(o->crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID");
        if (o->overlay) {
            o->po_fb = P(o->overlay, DRM_MODE_OBJECT_PLANE, "FB_ID");
            o->po_crtc_id = P(o->overlay, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
            o->po_src_x = P(o->overlay, DRM_MODE_OBJECT_PLANE, "SRC_X");
            o->po_src_y = P(o->overlay, DRM_MODE_OBJECT_PLANE, "SRC_Y");
            o->po_src_w = P(o->overlay, DRM_MODE_OBJECT_PLANE, "SRC_W");
            o->po_src_h = P(o->overlay, DRM_MODE_OBJECT_PLANE, "SRC_H");
            o->po_crtc_x = P(o->overlay, DRM_MODE_OBJECT_PLANE, "CRTC_X");
            o->po_crtc_y = P(o->overlay, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
            o->po_crtc_w = P(o->overlay, DRM_MODE_OBJECT_PLANE, "CRTC_W");
            o->po_crtc_h = P(o->overlay, DRM_MODE_OBJECT_PLANE, "CRTC_H");
        }
        drmModeCreatePropertyBlob(g_disp.fd, &o->mode, sizeof o->mode, &o->mode_blob);
        o->period_ns = 1e9 / mode_hz(o->mode);
        logf("{\"event\":\"monitor\",\"index\":%d,\"conn\":\"%s\",\"model\":\"%s\",\"edid_serial\":\"%08x\","
             "\"mode\":\"%ux%u@%.3f\",\"crtc\":%u,\"plane\":%u,\"overlay\":%u}", o->index, o->conn.c_str(), o->model.c_str(),
             o->edid_serial, o->mode.hdisplay, o->mode.vdisplay, mode_hz(o->mode), o->crtc, o->plane, o->overlay);
        g_disp.outs.push_back(std::move(o));
    }
    g_disp.kms = true;
    return !g_disp.outs.empty();
}

ScanoutBuf make_dumb(int fd, uint32_t w, uint32_t h, uint32_t format = DRM_FORMAT_XRGB8888) {
    ScanoutBuf b;
    drm_mode_create_dumb c{};
    c.width = w; c.height = h; c.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) return b;
    b.handle = c.handle; b.pitch = c.pitch; b.size = c.size;
    uint32_t handles[4] = {b.handle}, pitches[4] = {b.pitch}, offsets[4] = {0};
    drmModeAddFB2(fd, w, h, format, handles, pitches, offsets, &b.fb, 0);
    drm_mode_map_dumb m{};
    m.handle = b.handle;
    drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m);
    b.map = static_cast<uint8_t*>(mmap(nullptr, b.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, off_t(m.offset)));
    std::memset(b.map, 0, b.size);
    return b;
}

// ---------------------------------------------------------------- notice screen

// A 5x7 font (upper case, digits, a little punctuation) for the "reconnecting" screen: no font files
// or libraries needed on Farstation. Each row is 5 bits, most significant bit left.
struct Glyph { char c; uint8_t rows[7]; };
const Glyph kFont[] = {
    {'A', {0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}},
    {'B', {0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}},
    {'C', {0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}},
    {'D', {0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e}},
    {'E', {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f}},
    {'F', {0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}},
    {'G', {0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f}},
    {'H', {0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}},
    {'I', {0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0c}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f}},
    {'M', {0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}},
    {'O', {0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
    {'P', {0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10}},
    {'Q', {0x0e, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0d}},
    {'R', {0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11}},
    {'S', {0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e}},
    {'T', {0x1f, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0a, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0a}},
    {'X', {0x11, 0x11, 0x0a, 0x04, 0x0a, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x11, 0x0a, 0x04, 0x04, 0x04}},
    {'Z', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f}},
    {'0', {0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e}},
    {'1', {0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e}},
    {'2', {0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f}},
    {'3', {0x1f, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0e}},
    {'4', {0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02}},
    {'5', {0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e}},
    {'6', {0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e}},
    {'7', {0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e}},
    {'9', {0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c}},
    {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x0c}},
    {':', {0x00, 0x0c, 0x0c, 0x00, 0x0c, 0x0c, 0x00}},
    {'+', {0x00, 0x04, 0x04, 0x1f, 0x04, 0x04, 0x00}},
    {'-', {0x00, 0x00, 0x00, 0x1f, 0x00, 0x00, 0x00}},
    {'/', {0x00, 0x01, 0x02, 0x04, 0x08, 0x10, 0x00}},
    {'(', {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}},
    {')', {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08}},
    {'\'', {0x04, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00}},
    {',', {0x00, 0x00, 0x00, 0x00, 0x0c, 0x04, 0x08}},
    {'?', {0x0e, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04}},
    {'!', {0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04}},
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
};

const Glyph& glyph(char c) {
    c = char(std::toupper(static_cast<unsigned char>(c)));
    for (const Glyph& g : kFont) if (g.c == c) return g;
    for (const Glyph& g : kFont) if (g.c == '?') return g;
    return kFont[0];
}

void fill_rect(ScanoutBuf& b, uint32_t w, uint32_t h, int x0, int y0, int rw, int rh, uint32_t color) {
    for (int y = std::max(0, y0); y < std::min(int(h), y0 + rh); ++y) {
        auto* row = reinterpret_cast<uint32_t*>(b.map + size_t(y) * b.pitch);
        for (int x = std::max(0, x0); x < std::min(int(w), x0 + rw); ++x) row[x] = color;
    }
}

// One line of text centred at height y (its top), each font pixel a scale x scale square.
void draw_text(ScanoutBuf& b, uint32_t w, uint32_t h, int y, int scale, const std::string& text, uint32_t color) {
    int adv = 6 * scale;
    int x = (int(w) - int(text.size()) * adv + scale) / 2;
    for (char c : text) {
        const Glyph& g = glyph(c);
        for (int r = 0; r < 7; ++r)
            for (int k = 0; k < 5; ++k)
                if (g.rows[r] & (0x10 >> k)) fill_rect(b, w, h, x + k * scale, y + r * scale, scale, scale, color);
        x += adv;
    }
}

constexpr uint32_t kNoticeBg = 0x0f1318, kNoticeTitle = 0x6fa8dc, kNoticeText = 0xd0d4d8, kNoticeDim = 0x7c838a;

// The 5x7 font has upper case, digits and a little punctuation only.
std::string notice_upper(const std::string& t) {
    std::string u;
    for (unsigned char ch : t) {
        if (ch >= 0x80) continue;   // UTF-8 (the middle dot): dropped
        u += char(std::toupper(ch));
    }
    return u;
}

// Farstation's wallpaper (its background.svg): a diagonal from deep plum to lilac, a soft glow upper right,
// three faint arcs; warm off-white lettering. The notice uses DejaVu Sans when it loads (as the sidebar),
// else the 5x7 font on a plain background.
constexpr uint32_t kFsSkyA = 0x302535, kFsSkyB = 0xa47dab, kFsGlow = 0xd6b9dc, kFsArc = 0xe0cbe5,
                   kFsText = 0xf4f1eb, kFsSoft = 0xeadcee, kFsChip = 0x28252a;
fp::Font g_nfont;
bool g_nfont_ok = false;

uint32_t mix_rgb(uint32_t a, uint32_t b, double t) {
    uint32_t r = 0;
    for (int sh = 0; sh <= 16; sh += 8) {
        double x = (a >> sh) & 255, y = (b >> sh) & 255;
        r |= uint32_t(std::lround(x + (y - x) * t)) << sh;
    }
    return r;
}

void notice_background(fp::Canvas& c, int w, int h) {
    c.resize(w, h);
    // The glow: centred at (1430, 400) of 1920x1080, radius 650 (of the width), 35 % at its centre.
    double gx = w * 1430.0 / 1920, gy = h * 400.0 / 1080, gr = w * 650.0 / 1920;
    for (int y = 0; y < h; ++y) {
        uint32_t* row = &c.px[size_t(y) * size_t(w)];
        for (int x = 0; x < w; ++x) {
            uint32_t col = mix_rgb(kFsSkyA, kFsSkyB, (double(x) / w + double(y) / h) / 2);
            double d = std::hypot(x - gx, y - gy);
            if (d < gr) col = mix_rgb(col, kFsGlow, 0.35 * (1 - d / gr));
            row[x] = 0xff000000u | col;
        }
    }
    // The arcs: quadratic curves from the left edge to the right one, 16 % opacity.
    double sx = w / 1920.0, sy = h / 1080.0, lw = std::max(1.0, sx);
    for (int i = 0; i < 3; ++i) {
        double y0 = (880 + 40 * i) * sy, cy = (380 + 40 * i) * sy, y1 = (650 + 40 * i) * sy;
        int steps = w * 2;
        for (int k = 0; k <= steps; ++k) {
            double t = double(k) / steps, m = 1 - t;
            double x = 2 * m * t * 700 * sx + t * t * 1920 * sx;
            double y = m * m * y0 + 2 * m * t * cy + t * t * y1;
            c.fill(int(x), int(y), int(lw), int(lw), kFsArc, 10);   // ~4 overlapping samples per pixel: ~16 %
        }
    }
}

// Geometry of the notice's lines at height h (shared by the full draw and the per-second update).
struct NoticeLayout {
    double k;
    int title_px, what_px, status_px, hint_px, title_y, what_y, status_y, dots_y, dot_r, dot_gap;
    explicit NoticeLayout(int h) : k(h / 1080.0) {
        title_px = int(46 * k); what_px = int(23 * k); status_px = int(19 * k); hint_px = int(16 * k);
        title_y = int(h * 0.42); what_y = title_y + int(54 * k); status_y = what_y + int(46 * k);
        dots_y = status_y + int(40 * k); dot_r = std::max(3, int(6 * k)); dot_gap = int(26 * k);
    }
};

void blit_notice(Output& o, int y0, int y1) {
    const fp::Canvas& c = o.notice_c;
    y0 = std::max(0, y0); y1 = std::min(c.h, y1);
    for (int y = y0; y < y1; ++y)
        std::memcpy(o.notice.map + size_t(y) * o.notice.pitch, &c.px[size_t(y) * size_t(c.w)], size_t(c.w) * 4);
}

void notice_status(Output& o, const NoticeLayout& L, const std::string& status, uint64_t secs) {
    fp::Canvas& c = o.notice_c;
    int top = L.status_y - L.status_px, bottom = L.dots_y + 2 * L.dot_r;
    for (int y = std::max(0, top); y < std::min(c.h, bottom); ++y)
        std::memcpy(&c.px[size_t(y) * size_t(c.w)], &o.notice_bg.px[size_t(y) * size_t(c.w)], size_t(c.w) * 4);
    g_nfont.draw(c, (c.w - g_nfont.width(status, L.status_px)) / 2, L.status_y, status, L.status_px, kFsSoft);
    // Three dots, one lit per second: it is still trying.
    for (int i = 0; i < 3; ++i)
        c.circle(c.w / 2.0 + (i - 1) * L.dot_gap, L.dots_y, L.dot_r, kFsText, uint64_t(i) == secs % 3 ? 255 : 80);
}

// The notice: what is going on (title), why, the status line (redrawn every second), how to leave.
void draw_notice(Output& o, const std::string& title, const std::string& what, const std::string& status,
                 uint64_t secs) {
    uint32_t w = o.mode.hdisplay, h = o.mode.vdisplay;
    if (!o.notice.map) return;
    if (!g_nfont_ok) {
        int s = std::max(2, int(h) / 360);
        fill_rect(o.notice, w, h, 0, 0, int(w), int(h), kNoticeBg);
        int y = int(h) / 2 - 24 * s;
        draw_text(o.notice, w, h, y, 2 * s, "FARPOINT", kNoticeTitle);
        draw_text(o.notice, w, h, y + 24 * s, s, notice_upper(what), kNoticeText);
        draw_text(o.notice, w, h, y + 36 * s, s, notice_upper(title + "  " + status), kNoticeText);
        draw_text(o.notice, w, h, y + 56 * s, s, "CTRL+ALT+SHIFT+ESC RETURNS TO FARSTATION", kNoticeDim);
        return;
    }
    if (o.notice_bg.w != int(w) || o.notice_bg.h != int(h)) notice_background(o.notice_bg, int(w), int(h));
    o.notice_c = o.notice_bg;
    fp::Canvas& c = o.notice_c;
    NoticeLayout L{int(h)};
    g_nfont.draw(c, (c.w - g_nfont.width(title, L.title_px, true)) / 2, L.title_y, title, L.title_px, kFsText, true);
    std::string why = g_nfont.fit(what, L.what_px, c.w - int(80 * L.k));
    g_nfont.draw(c, (c.w - g_nfont.width(why, L.what_px)) / 2, L.what_y, why, L.what_px, kFsSoft);
    notice_status(o, L, status, secs);
    // How to leave, on a dark chip near the bottom.
    const std::string hint = "Ctrl+Alt+Shift+Esc returns to Farstation";
    int hw = g_nfont.width(hint, L.hint_px), cw = hw + int(44 * L.k), ch = int(40 * L.k);
    int cx = (c.w - cw) / 2, cy = c.h - int(96 * L.k);
    c.round_rect(cx, cy, cw, ch, ch / 2.0, kFsChip, 140);
    g_nfont.draw(c, (c.w - hw) / 2, cy + ch / 2 + g_nfont.ascent(L.hint_px) / 2, hint, L.hint_px, kFsSoft);
    blit_notice(o, 0, c.h);
}

void update_notice_attempt(Output& o, const std::string& title, const std::string& status, uint64_t secs) {
    uint32_t w = o.mode.hdisplay, h = o.mode.vdisplay;
    if (!o.notice.map) return;
    if (!g_nfont_ok) {
        int s = std::max(2, int(h) / 360);
        int y = int(h) / 2 - 24 * s + 36 * s;
        fill_rect(o.notice, w, h, 0, y - s, int(w), 9 * s, kNoticeBg);
        draw_text(o.notice, w, h, y, s, notice_upper(title + "  " + status), kNoticeText);
        return;
    }
    if (o.notice_c.w != int(w) || o.notice_c.h != int(h)) return;   // not drawn yet
    NoticeLayout L{int(h)};
    notice_status(o, L, status, secs);
    blit_notice(o, L.status_y - L.status_px, L.dots_y + 2 * L.dot_r);
}

// ---------------------------------------------------------------- controls sidebar (client/panel.h)

struct PanelKms {
    Output* out = nullptr;      // the monitor it shows on (the rightmost); nullptr: unavailable
    ScanoutBuf buf;             // ARGB, the sidebar plus its shadow strip, drawn in place
    int w = 0, h = 0, shadow = 0;
    bool shown = false;         // on the overlay plane now (main thread)
    bool forced_on = false;     // its monitor was in standby and woken for the sidebar
    fp::Canvas canvas;
    fp::Font font;
} g_pk;
fp::Panel g_panel;

// The overlay plane in an atomic request: the sidebar at the monitor's right edge, or off.
void add_overlay(drmModeAtomicReq* req, Output& o, bool show) {
    if (!o.overlay) return;
    if (!show) {
        drmModeAtomicAddProperty(req, o.overlay, o.po_fb, 0);
        drmModeAtomicAddProperty(req, o.overlay, o.po_crtc_id, 0);
        return;
    }
    drmModeAtomicAddProperty(req, o.overlay, o.po_fb, g_pk.buf.fb);
    drmModeAtomicAddProperty(req, o.overlay, o.po_crtc_id, o.crtc);
    drmModeAtomicAddProperty(req, o.overlay, o.po_src_x, 0);
    drmModeAtomicAddProperty(req, o.overlay, o.po_src_y, 0);
    drmModeAtomicAddProperty(req, o.overlay, o.po_src_w, uint64_t(g_pk.w) << 16);
    drmModeAtomicAddProperty(req, o.overlay, o.po_src_h, uint64_t(g_pk.h) << 16);
    drmModeAtomicAddProperty(req, o.overlay, o.po_crtc_x, o.mode.hdisplay - uint32_t(g_pk.w));
    drmModeAtomicAddProperty(req, o.overlay, o.po_crtc_y, 0);
    drmModeAtomicAddProperty(req, o.overlay, o.po_crtc_w, uint32_t(g_pk.w));
    drmModeAtomicAddProperty(req, o.overlay, o.po_crtc_h, uint32_t(g_pk.h));
}

// Draws the sidebar into its buffer (rendered in memory, then copied: the buffer is write-combined).
void panel_draw() {
    if (!g_pk.out) return;
    g_panel.render(g_pk.canvas, g_pk.font);
    for (int y = 0; y < g_pk.h; ++y)
        std::memcpy(g_pk.buf.map + size_t(y) * g_pk.buf.pitch, g_pk.canvas.px.data() + size_t(y) * size_t(g_pk.w),
                    size_t(g_pk.w) * 4);
    drmModeDirtyFB(g_disp.fd, g_pk.buf.fb, nullptr, 0);
}

void add_plane(drmModeAtomicReq* req, Output& o, uint32_t fb) {
    drmModeAtomicAddProperty(req, o.plane, o.p_fb, fb);
    drmModeAtomicAddProperty(req, o.plane, o.p_crtc_id, o.crtc);
    drmModeAtomicAddProperty(req, o.plane, o.p_src_x, 0);
    drmModeAtomicAddProperty(req, o.plane, o.p_src_y, 0);
    drmModeAtomicAddProperty(req, o.plane, o.p_src_w, uint64_t(o.mode.hdisplay) << 16);
    drmModeAtomicAddProperty(req, o.plane, o.p_src_h, uint64_t(o.mode.vdisplay) << 16);
    drmModeAtomicAddProperty(req, o.plane, o.p_crtc_x, 0);
    drmModeAtomicAddProperty(req, o.plane, o.p_crtc_y, 0);
    drmModeAtomicAddProperty(req, o.plane, o.p_crtc_w, o.mode.hdisplay);
    drmModeAtomicAddProperty(req, o.plane, o.p_crtc_h, o.mode.vdisplay);
}

// One output's state in an atomic request: on (mode, plane on its displayed buffer) or in standby.
void add_output(drmModeAtomicReq* req, Output& o) {
    drmModeAtomicAddProperty(req, o.connector, o.p_conn_crtc, o.crtc);
    drmModeAtomicAddProperty(req, o.crtc, o.p_mode, o.mode_blob);
    if (o.powered_off) {   // standby: CRTC off, plane detached (an inactive CRTC can't hold a plane)
        drmModeAtomicAddProperty(req, o.crtc, o.p_active, 0);
        drmModeAtomicAddProperty(req, o.plane, o.p_fb, 0);
        drmModeAtomicAddProperty(req, o.plane, o.p_crtc_id, 0);
        add_overlay(req, o, false);
    } else {
        drmModeAtomicAddProperty(req, o.crtc, o.p_active, 1);
        add_plane(req, o, g_disp.notice ? o.notice.fb : o.displayed >= 0 ? o.bufs[size_t(o.displayed)].fb : o.black.fb);
        add_overlay(req, o, &o == g_pk.out && g_pk.shown);
    }
}

// Full modeset of every output onto its currently displayed buffer (start and VT re-acquire).
bool modeset_all() {
    drmModeAtomicReq* req = drmModeAtomicAlloc();
    for (auto& o : g_disp.outs) {
        add_output(req, *o);
        o->pending = -1;
    }
    int r = drmModeAtomicCommit(g_disp.fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
    drmModeAtomicFree(req);
    if (r) logf("{\"event\":\"error\",\"what\":\"modeset failed: %s\"}", strerror(errno));
    return r == 0;
}

// ---------------------------------------------------------------- VAAPI conversion

bool va_setup_output(VADisplay dpy, Output& o, VaConv& vc, int nbufs) {
    vc.dpy = dpy;
    if (vaCreateConfig(dpy, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &vc.cfg) != VA_STATUS_SUCCESS) return false;
    uint32_t w = o.mode.hdisplay, h = o.mode.vdisplay;
    std::vector<VASurfaceID> surfs(static_cast<size_t>(nbufs));
    VASurfaceAttrib attr[1] = {};
    attr[0].type = VASurfaceAttribPixelFormat;
    attr[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attr[0].value.type = VAGenericValueTypeInteger;
    attr[0].value.value.i = VA_FOURCC_BGRX;
    if (vaCreateSurfaces(dpy, VA_RT_FORMAT_RGB32, w, h, surfs.data(), unsigned(nbufs), attr, 1) != VA_STATUS_SUCCESS)
        return false;
    if (vaCreateContext(dpy, vc.cfg, int(w), int(h), VA_PROGRESSIVE, surfs.data(), nbufs, &vc.ctx) != VA_STATUS_SUCCESS)
        return false;
    for (int i = 0; i < nbufs; ++i) {
        VADRMPRIMESurfaceDescriptor d{};
        if (vaExportSurfaceHandle(dpy, surfs[size_t(i)], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS, &d) != VA_STATUS_SUCCESS)
            return false;
        ScanoutBuf b;
        b.surface = surfs[size_t(i)];
        uint32_t handle = 0;
        drmPrimeFDToHandle(g_disp.fd, d.objects[0].fd, &handle);
        for (uint32_t k = 0; k < d.num_objects; ++k) close(d.objects[k].fd);
        uint32_t handles[4] = {handle}, pitches[4] = {d.layers[0].pitch[0]}, offsets[4] = {d.layers[0].offset[0]};
        uint64_t mods[4] = {d.objects[0].drm_format_modifier};
        if (drmModeAddFB2WithModifiers(g_disp.fd, w, h, DRM_FORMAT_XRGB8888, handles, pitches, offsets, mods, &b.fb,
                                       DRM_MODE_FB_MODIFIERS)) {
            logf("{\"event\":\"error\",\"what\":\"addfb2 for VA surface (fourcc %08x modifier %llx): %s\"}",
                 d.layers[0].drm_format, (unsigned long long)mods[0], strerror(errno));
            return false;
        }
        b.handle = handle;
        if (i == 0) logf("{\"event\":\"scanout\",\"output\":%d,\"path\":\"vaapi-vpp\",\"size\":\"%ux%u\","
                         "\"modifier\":\"0x%llx\",\"pitch\":%u}", o.index, w, h, (unsigned long long)mods[0],
                         d.layers[0].pitch[0]);
        o.bufs.push_back(b);
    }
    vc.ok = true;
    return true;
}

// ---------------------------------------------------------------- streams

struct AU {
    std::vector<uint8_t> data;
    uint32_t frame = 0;
    uint64_t host_ts = 0, complete_ns = 0;
    bool key = false;
};

struct Stream {
    int id = -1;
    int monitor = -1;
    unsigned w = 0, h = 0;
    Output* out = nullptr;       // null with --present none
    std::atomic<bool> quit{false};   // the connection ended: the decoder thread exits
    // reassembly (UDP thread)
    uint32_t cur_frame = 0;
    bool have_cur = false;
    std::vector<uint8_t> buf;
    std::vector<bool> got;
    uint16_t got_count = 0, cur_count = 0;
    uint64_t cur_host_ts = 0;
    bool cur_key = false;
    std::atomic<bool> broken{true};          // drop until a keyframe (set by UDP and decoder threads)
    int64_t last_started = -1;               // newest frame number that had any packet
    std::atomic<uint64_t> last_keyreq_ns{0};
    // decode queue
    std::mutex m;
    std::condition_variable cv;
    std::deque<AU> q;
    std::thread th;
    // per-second stats
    std::atomic<uint64_t> rx_frames{0}, rx_bytes{0}, lost{0}, incomplete{0}, keyreqs{0}, decoded{0}, q_overflow{0},
        decode_errors{0};
    std::mutex st_m;
    std::vector<double> decode_ms, net_ms;   // net: host commit -> AU complete (clock-corrected)
};

// The current connection's streams and audio. Replaced by the main thread on (re)connect, under g_sess_m;
// the UDP thread looks them up under it.
std::mutex g_sess_m;
std::vector<std::unique_ptr<Stream>> g_streams;
// Media encryption (under g_sess_m): this connection's key, its generation (the UDP thread rekeys when it
// changes). Off: only unencrypted packets are accepted; on: only packets that decrypt and authenticate.
fp::MediaKey g_media;
uint64_t g_media_gen = 0;
bool g_plain_media = false;                    // --plain-media: don't ask for encryption (comparisons)
std::atomic<uint64_t> g_crypt_ns{0}, g_auth_fail{0}, g_plain_dropped{0};   // per second
bool g_phase_lock = true;
Stream* stream_by_id(int id) {
    for (auto& s : g_streams) if (s->id == id) return s.get();
    return nullptr;
}

void request_key(Stream& s, const char* reason) {
    uint64_t now = fp::mono_ns();
    if (now - s.last_keyreq_ns < 200000000ull) return;   // at most every 200 ms
    s.last_keyreq_ns = now;
    s.keyreqs++;
    g_ctrl.send("KEYFRAME stream=" + std::to_string(s.id) + " reason=" + reason);
}

void udp_thread(int sock) {
    std::vector<uint8_t> pkt(2048);
    fp::MediaCipher cipher;
    uint64_t cipher_gen = 0;
    while (!g_stop) {
        pollfd p{sock, POLLIN, 0};
        if (poll(&p, 1, 200) <= 0) continue;
        ssize_t n = recv(sock, pkt.data(), pkt.size(), 0);
        std::lock_guard<std::mutex> sess_lock(g_sess_m);
        if (cipher_gen != g_media_gen) {
            cipher.set_key(g_media, false);
            cipher_gen = g_media_gen;
        }
        bool enc = g_media.on && cipher.on();
        // Encrypted session: the payload decrypted in place and its tag checked (header authenticated);
        // anything else is dropped, so nobody on the network can inject or replay into the session.
        auto unseal = [&](bool flagged, size_t hdr, const uint8_t tail[8], size_t& payload) {
            if (flagged != enc) { g_plain_dropped++; return false; }
            if (!enc) { payload = size_t(n) - hdr; return true; }
            if (size_t(n) < hdr + fp::MEDIA_TAG) return false;
            payload = size_t(n) - hdr - fp::MEDIA_TAG;
            uint64_t c0 = fp::mono_ns();
            bool ok = cipher.open(tail, pkt.data(), hdr, pkt.data() + hdr, payload);
            g_crypt_ns += fp::mono_ns() - c0;
            if (!ok) g_auth_fail++;
            return ok;
        };
        if (n >= ssize_t(sizeof(fp::AudioHeader))) {
            fp::AudioHeader ah;
            std::memcpy(&ah, pkt.data(), sizeof ah);
            if (ah.magic == fp::AUDIO_MAGIC) {
                uint8_t tail[8];
                fp::audio_nonce_tail(ah.seq, tail);
                size_t payload = 0;
                if (g_audio && ah.version == fp::PROTO_VERSION && unseal(ah.flags & fp::AF_ENCRYPTED, sizeof ah, tail, payload))
                    g_audio->packet(ah, pkt.data() + sizeof ah, payload);
                continue;
            }
        }
        if (n < ssize_t(sizeof(fp::VideoHeader))) continue;
        fp::VideoHeader h;
        std::memcpy(&h, pkt.data(), sizeof h);
        if (h.magic != fp::VIDEO_MAGIC || h.version != fp::PROTO_VERSION) continue;
        Stream* s = stream_by_id(h.stream);
        if (!s || h.count == 0 || h.index >= h.count) continue;
        uint8_t tail[8];
        fp::video_nonce_tail(h.stream, h.frame, h.index, tail);
        size_t payload = 0;
        if (!unseal(h.flags & fp::VF_ENCRYPTED, sizeof h, tail, payload)) continue;
        if (!s->have_cur || h.frame != s->cur_frame) {
            if (s->have_cur && int32_t(h.frame - s->cur_frame) < 0) continue;   // late packet of an old frame
            if (s->have_cur && s->got_count != s->cur_count) {                // previous frame never completed
                s->incomplete++;
                s->broken = true;
                request_key(*s, "loss");
            }
            if (s->last_started >= 0 && int64_t(h.frame) > s->last_started + 1) {  // whole frames never seen
                s->lost += uint64_t(int64_t(h.frame) - s->last_started - 1);
                s->broken = true;
                request_key(*s, "gap");
            }
            s->last_started = h.frame;
            s->have_cur = true;
            s->cur_frame = h.frame;
            s->cur_count = h.count;
            s->got_count = 0;
            s->got.assign(h.count, false);
            s->buf.assign(h.frame_bytes, 0);
            s->cur_host_ts = h.host_ts_ns;
            s->cur_key = h.flags & fp::VF_KEYFRAME;
        }
        size_t off = size_t(h.index) * fp::MAX_PAYLOAD;
        if (s->got[h.index] || off + payload > s->buf.size()) continue;
        std::memcpy(s->buf.data() + off, pkt.data() + sizeof h, payload);
        s->got[h.index] = true;
        if (++s->got_count == s->cur_count) {
            s->rx_frames++;
            s->rx_bytes += s->buf.size();
            if (s->broken && !s->cur_key) { request_key(*s, "waiting"); continue; }
            s->broken = false;
            AU au;
            au.data.swap(s->buf);
            au.frame = s->cur_frame;
            au.host_ts = s->cur_host_ts;
            au.complete_ns = fp::mono_ns();
            au.key = s->cur_key;
            if (g_ctrl.have_offset) {
                // Frames re-sent from a static screen carry their original commit time; keep them out of
                // the latency figures (anything over 2 s is not transport latency).
                double ms = (double(au.complete_ns) + double(g_ctrl.offset_ns) - double(au.host_ts)) / 1e6;
                std::lock_guard<std::mutex> l(s->st_m);
                if (ms < 2000) s->net_ms.push_back(ms);
            }
            {
                std::lock_guard<std::mutex> l(s->m);
                if (s->q.size() >= 8) {       // decoder can't keep up: start over at a keyframe
                    s->q.clear();
                    s->q_overflow++;
                    s->broken = true;
                    request_key(*s, "decoder_behind");
                } else {
                    s->q.push_back(std::move(au));
                }
            }
            s->cv.notify_one();
        }
    }
}

enum AVPixelFormat pick_vaapi(AVCodecContext*, const enum AVPixelFormat* fmts) {
    for (const enum AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == AV_PIX_FMT_VAAPI) return *p;
    return AV_PIX_FMT_NONE;
}

struct DecoderCfg {
    bool vaapi = true;
    std::string render = "/dev/dri/renderD128";
    AVBufferRef* hw = nullptr;
    VADisplay dpy = nullptr;
};
DecoderCfg g_dec;

void hand_to_present(Output& o, int buf, const AU& au) {
    uint64_t now = fp::mono_ns(), lv = o.last_vblank_ns;
    if (lv && now > lv) {
        double since = double(now - lv), P = o.period_ns;
        double to_next = (P - std::fmod(since, P)) / 1e6;          // ms until the next vblank
        double err = to_next - o.target_ms, Pm = P / 1e6;
        if (err > Pm / 2) err -= Pm;                               // wrap: just missed == slightly early
        if (err <= -Pm / 2) err += Pm;
        std::lock_guard<std::mutex> l(o.lat_m);
        o.phase_ms.push_back(to_next);
        o.phase_err_ms.push_back(err);
    }
    {
        std::lock_guard<std::mutex> l(o.m);
        if (o.ready.buf >= 0) o.replaced++;   // never shown: a newer frame arrived first
        o.ready = {buf, au.host_ts, fp::mono_ns(), au.frame, -1};
        if (o.last_ready_ns) {
            double dt = double(now - o.last_ready_ns);
            o.arrival_ema_ns = o.arrival_ema_ns ? 0.8 * o.arrival_ema_ns + 0.2 * dt : dt;
            o.refresh_gaps = (o.refresh_gaps << 1) | (dt < 1.25 * o.period_ns ? 1u : 0u);
        }
        o.last_ready_ns = now;
        if (lv && now > lv) {
            double since = double(now - lv), P = o.period_ns;
            o.ready.to_next_ms = (P - std::fmod(since, P)) / 1e6;
        }
    }
    uint64_t one = 1;
    if (write(g_disp.wake, &one, sizeof one) < 0) {}
}

// Picks a scanout buffer that is neither on screen, pending a flip, nor already queued.
int free_buf(Output& o) {
    std::lock_guard<std::mutex> l(o.m);
    for (int i = 0; i < int(o.bufs.size()); ++i)
        if (i != o.displayed && i != o.pending && i != o.ready.buf) return i;
    return -1;
}

void decoder_thread(Stream& s) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    ctx->thread_count = 1;            // frame threading adds a frame of latency per thread
    if (g_dec.vaapi) {
        ctx->hw_device_ctx = av_buffer_ref(g_dec.hw);
        ctx->get_format = pick_vaapi;
    }
    if (avcodec_open2(ctx, codec, nullptr) < 0) { logf("{\"event\":\"error\",\"what\":\"open h264 decoder\"}"); return; }
    AVPacket* pkt = av_packet_alloc();
    AVFrame* fr = av_frame_alloc();
    SwsContext* sws = nullptr;
    while (!g_stop && !s.quit) {
        AU au;
        {
            std::unique_lock<std::mutex> l(s.m);
            s.cv.wait_for(l, std::chrono::milliseconds(200), [&] { return !s.q.empty() || g_stop || s.quit; });
            if (s.q.empty()) continue;
            au = std::move(s.q.front());
            s.q.pop_front();
        }
        uint64_t d0 = fp::mono_ns();
        pkt->data = au.data.data();
        pkt->size = int(au.data.size());
        if (avcodec_send_packet(ctx, pkt) < 0) {
            s.decode_errors++;
            s.broken = true;
            request_key(s, "decode_error");
            continue;
        }
        while (avcodec_receive_frame(ctx, fr) == 0) {
            s.decoded++;
            if (s.out) {
                int b = free_buf(*s.out);
                if (b < 0) { av_frame_unref(fr); continue; }   // all buffers busy: drop this frame
                ScanoutBuf& sb = s.out->bufs[size_t(b)];
                if (fr->format == AV_PIX_FMT_VAAPI) {
                    // GPU: scale + convert NV12 -> BGRX into the scanout surface
                    VaConv& vc = s.out->vc;
                    VASurfaceID src = VASurfaceID(reinterpret_cast<uintptr_t>(fr->data[3]));
                    VAProcPipelineParameterBuffer pp{};
                    pp.surface = src;
                    pp.surface_color_standard = VAProcColorStandardBT709;
                    pp.output_color_standard = VAProcColorStandardBT709;
                    pp.filter_flags = VA_FILTER_SCALING_FAST;
                    VABufferID pb;
                    vaCreateBuffer(vc.dpy, vc.ctx, VAProcPipelineParameterBufferType, sizeof pp, 1, &pp, &pb);
                    vaBeginPicture(vc.dpy, vc.ctx, sb.surface);
                    vaRenderPicture(vc.dpy, vc.ctx, &pb, 1);
                    vaEndPicture(vc.dpy, vc.ctx);
                    vaSyncSurface(vc.dpy, sb.surface);
                    vaDestroyBuffer(vc.dpy, pb);
                } else {
                    // --- CPU path (labelled): swscale into the dumb buffer ---
                    sws = sws_getCachedContext(sws, fr->width, fr->height, AVPixelFormat(fr->format),
                                               int(s.out->mode.hdisplay), int(s.out->mode.vdisplay), AV_PIX_FMT_BGR0,
                                               SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                    uint8_t* dst[1] = {sb.map};
                    int dst_stride[1] = {int(sb.pitch)};
                    sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, dst_stride);
                }
                hand_to_present(*s.out, b, au);
            }
            {
                std::lock_guard<std::mutex> l(s.st_m);
                s.decode_ms.push_back(double(fp::mono_ns() - d0) / 1e6);
            }
            av_frame_unref(fr);
        }
    }
    sws_freeContext(sws);
    av_frame_free(&fr);
    av_packet_free(&pkt);
    avcodec_free_context(&ctx);
}

// ---------------------------------------------------------------- presentation

void on_flip(int, unsigned, unsigned sec, unsigned usec, unsigned, void* data) {
    auto* o = static_cast<Output*>(data);
    uint64_t t = uint64_t(sec) * 1000000000ull + uint64_t(usec) * 1000ull;   // CLOCK_MONOTONIC
    std::lock_guard<std::mutex> l(o->m);
    o->displayed = o->pending;
    o->pending = -1;
    o->presented++;
    o->last_vblank_ns = t;
    if (o->pending_ready_ns && o->pending_to_next_ms >= 0 && t > o->pending_ready_ns) {
        // Did the flip make the vblank we predicted, or the one after?
        double wait = double(t - o->pending_ready_ns) / 1e6;
        bool missed = wait > o->pending_to_next_ms + o->period_ns / 2e6;
        if (!missed) o->flips_on_time++;
        else if (o->pending_prompt) o->flips_missed++;   // a real deadline miss: the margin is too small
    }
    std::lock_guard<std::mutex> l2(o->lat_m);
    if (g_ctrl.have_offset && o->pending_host_ts) {
        double ms = (double(t) + double(g_ctrl.offset_ns) - double(o->pending_host_ts)) / 1e6;
        if (ms < 2000) o->latency_ms.push_back(ms);   // see net_ms: re-sent static frames excluded
        // The audio follows the live video delay (re-sent old frames don't count).
        if (ms > 0 && ms < 60) g_video_delay_ms = 0.98 * g_video_delay_ms.load() + 0.02 * ms;
    }
    if (o->last_flip_ns) o->flip_interval_ms.push_back(double(t - o->last_flip_ns) / 1e6);
    o->last_flip_ns = t;
}

void present_pending() {
    if (!g_disp.master) return;
    for (auto& op : g_disp.outs) {
        Output& o = *op;
        if (o.powered_off) continue;   // in standby: nothing to show
        int buf;
        uint64_t host_ts;
        {
            std::lock_guard<std::mutex> l(o.m);
            if (o.pending >= 0 || o.ready.buf < 0) continue;
            uint64_t now = fp::mono_ns(), lv = o.last_vblank_ns;
            bool blocked = lv && o.ready.decoded_ns + 500000 < lv;   // ready before the last vblank: it waited for a flip
            if (blocked) {
                o.queued_late++;
                // Streaming every refresh: showing this frame now would land every following frame one
                // refresh late too (one flip in flight). Drop it; the next frame arrives on its own vblank.
                // Below the refresh rate (a game at 40 fps: frames 1 and 2 refreshes apart) the next gap
                // catches up by itself, and a drop is a visible hitch: shown late instead.
                if (__builtin_popcount(o.refresh_gaps & 0xffu) >= 7) {   // 7 of the last 8 gaps one refresh
                    o.late_drops++;
                    o.ready.buf = -1;
                    continue;
                }
            }
            o.pending_prompt = !blocked && now - o.ready.decoded_ns < 2000000;
            buf = o.ready.buf;
            host_ts = o.ready.host_ts;
            o.pending_ready_ns = o.ready.decoded_ns;
            o.pending_to_next_ms = o.ready.to_next_ms;
            o.ready.buf = -1;
            o.pending = buf;
            o.pending_host_ts = host_ts;
        }
        drmModeAtomicReq* req = drmModeAtomicAlloc();
        drmModeAtomicAddProperty(req, o.plane, o.p_fb, o.bufs[size_t(buf)].fb);
        int r = drmModeAtomicCommit(g_disp.fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, &o);
        drmModeAtomicFree(req);
        if (r) {
            std::lock_guard<std::mutex> l(o.m);
            o.pending = -1;
            if (errno != EBUSY && errno != EACCES)
                logf("{\"event\":\"error\",\"what\":\"flip output %d: %s\"}", o.index, strerror(errno));
        }
    }
}

// ---------------------------------------------------------------- VT handling

// The session's VT shows as text for a moment when it's taken (before the first frame) and handed back
// (text mode again, then the desktop), and kernel messages printed there meanwhile (USB devices moving
// between Farstation and the host on every switch) flashed up. It's wiped, cursor hidden, both times.
void vt_blank(int fd) {
    static const char kClear[] = "\033[H\033[2J\033[3J\033[?25l\033[?1c";   // home, clear, scrollback, no cursor
    if (write(fd, kClear, sizeof kClear - 1) < 0) {}
}

struct Vt {
    int fd = -1, num = 0, prev = 0;
    int sigfd = -1;
    bool active = true;
} g_vt;

bool vt_setup(int num) {
    char path[32];
    std::snprintf(path, sizeof path, "/dev/tty%d", num);
    g_vt.fd = open(path, O_RDWR | O_CLOEXEC | O_NOCTTY);
    if (g_vt.fd < 0) { perror(path); return false; }
    vt_stat st{};
    if (ioctl(g_vt.fd, VT_GETSTATE, &st) == 0) g_vt.prev = st.v_active;
    g_vt.num = num;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigaddset(&mask, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &mask, nullptr);
    g_vt.sigfd = signalfd(-1, &mask, SFD_CLOEXEC);
    vt_blank(g_vt.fd);
    ioctl(g_vt.fd, VT_ACTIVATE, num);
    ioctl(g_vt.fd, VT_WAITACTIVE, num);
    ioctl(g_vt.fd, KDSETMODE, KD_GRAPHICS);
    ioctl(g_vt.fd, KDSKBMODE, K_OFF);
    vt_mode vm{};
    vm.mode = VT_PROCESS;
    vm.relsig = SIGUSR1;
    vm.acqsig = SIGUSR2;
    ioctl(g_vt.fd, VT_SETMODE, &vm);
    logf("{\"event\":\"vt\",\"vt\":%d,\"previous\":%d}", num, g_vt.prev);
    return true;
}

void vt_restore() {
    if (g_vt.fd < 0) return;
    vt_mode vm{};
    vm.mode = VT_AUTO;
    ioctl(g_vt.fd, VT_SETMODE, &vm);
    ioctl(g_vt.fd, KDSKBMODE, K_UNICODE);
    vt_blank(g_vt.fd);
    ioctl(g_vt.fd, KDSETMODE, KD_TEXT);
    if (g_vt.prev > 0 && g_vt.prev != g_vt.num) ioctl(g_vt.fd, VT_ACTIVATE, g_vt.prev);
    close(g_vt.fd);
    g_vt.fd = -1;
}

// True while at least one of the session's monitors is still connected (sysfs status of its connector
// on the display card, e.g. /sys/class/drm/card0-DP-1/status).
bool session_monitors_connected(const std::string& card_path) {
    std::string card = card_path.substr(card_path.rfind('/') + 1);   // "card0"
    for (auto& o : g_disp.outs) {
        std::ifstream f("/sys/class/drm/" + card + "-" + o->conn + "/status");
        std::string st;
        if (!(f >> st) || st == "connected") return true;   // unreadable: assume present
    }
    return g_disp.outs.empty();
}

// A crash gives the console back first (text mode, automatic VT switching, the previous VT: the
// desktop), so Farstation never stays on a black screen, then writes a stack trace to the session log
// (stderr) and dies as it would have. Only ioctls and writes: safe in a signal handler.
void crash_handler(int sig) {
    if (g_disp.fd >= 0) drmDropMaster(g_disp.fd);
    vt_restore();
    void* frames[64];
    int n = backtrace(frames, 64);
    const char msg[] = "farpoint-client: fatal signal, stack (binary offsets for addr2line -e farpoint-client):\n";
    ssize_t ignored = write(2, msg, sizeof msg - 1);
    (void)ignored;
    backtrace_symbols_fd(frames, n, 2);
    signal(sig, SIG_DFL);
    raise(sig);
}

// ---------------------------------------------------------------- input (evdev)

struct InputDev {
    int fd = -1;
    std::string path, name;
    std::set<int> held;
    int acc_dx = 0, acc_dy = 0, acc_wv = 0, acc_wh = 0;
    bool keyboard = false;        // has lock LEDs to light
};

struct InputState {
    std::mutex m;
    std::map<std::string, InputDev> devs;
    std::atomic<bool> grabbed{true};
    std::set<int> mods;           // locally tracked modifiers across devices
    std::set<std::string> ignored;   // probed once and not a keyboard/mouse (scan thread only)
    std::map<int, int> leds;      // the host desktop's lock LEDs (LED_NUML, LED_CAPSL, ...), under m
} g_in;

bool test_bit(const unsigned long* bits, int b) { return bits[b / (8 * sizeof(long))] & (1ul << (b % (8 * sizeof(long)))); }

void write_led(int fd, int code, int value) {
    input_event e[2] = {};
    e[0].type = EV_LED; e[0].code = uint16_t(code); e[0].value = value;
    e[1].type = EV_SYN; e[1].code = SYN_REPORT;
    if (write(fd, e, sizeof e) < 0) { /* read-only node or gone: no light, no harm */ }
}

// The host desktop's lock state (Caps/Num/Scroll Lock) on every grabbed keyboard: they are grabbed, so
// nothing local lights them.
void set_led(int code, int value) {
    if (code < 0 || code > LED_MAX) return;
    std::lock_guard<std::mutex> l(g_in.m);
    g_in.leds[code] = value;
    for (auto& [p, d] : g_in.devs)
        if (d.keyboard) write_led(d.fd, code, value);
}

// Probes new /dev/input/event* nodes. Runs on the scan thread, never on the forwarding path:
// closing an evdev node can take 15-50 ms (measured on Farstation), so a device that is not a
// keyboard or mouse is probed once and remembered, and the lock is held only to add a device.
void input_scan() {
    DIR* d = opendir("/dev/input");
    if (!d) return;
    while (dirent* e = readdir(d)) {
        if (std::strncmp(e->d_name, "event", 5)) continue;
        std::string path = std::string("/dev/input/") + e->d_name;
        if (g_in.ignored.count(path)) continue;
        {
            std::lock_guard<std::mutex> l(g_in.m);
            if (g_in.devs.count(path)) continue;
        }
        int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);   // write: lock LEDs
        if (fd < 0) fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        unsigned long ev[1] = {}, keys[(KEY_MAX + 1) / (8 * sizeof(long)) + 1] = {}, rels[1] = {};
        ioctl(fd, EVIOCGBIT(0, sizeof ev), ev);
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
        ioctl(fd, EVIOCGBIT(EV_REL, sizeof rels), rels);
        bool keyboard = test_bit(ev, EV_KEY) && test_bit(keys, KEY_A) && test_bit(keys, KEY_Z);
        bool mouse = test_bit(ev, EV_REL) && test_bit(rels, REL_X) && test_bit(keys, BTN_LEFT);
        // A keyboard's media keys usually come from a node of their own ("... Consumer Control"), without
        // letters: volume, mute, play/pause, next/previous belong to the session too. (Not the ACPI power
        // button: it has none of these.)
        bool media = test_bit(ev, EV_KEY) && (test_bit(keys, KEY_VOLUMEUP) || test_bit(keys, KEY_MUTE) ||
                                              test_bit(keys, KEY_PLAYPAUSE) || test_bit(keys, KEY_NEXTSONG));
        char name[128] = "?";
        ioctl(fd, EVIOCGNAME(sizeof name), name);
        if ((!keyboard && !mouse && !media) || std::strstr(name, "Farpoint")) { g_in.ignored.insert(path); close(fd); continue; }
        if (g_in.grabbed && ioctl(fd, EVIOCGRAB, 1)) { close(fd); continue; }
        InputDev dev;
        dev.fd = fd;
        dev.path = path;
        dev.name = name;
        dev.keyboard = keyboard;
        for (char& c : dev.name) if (c == '"' || c == '\\') c = '_';
        logf("{\"event\":\"input_device\",\"path\":\"%s\",\"name\":\"%s\",\"keyboard\":%s,\"mouse\":%s,\"media\":%s}",
             path.c_str(), dev.name.c_str(), keyboard ? "true" : "false", mouse ? "true" : "false",
             media && !keyboard ? "true" : "false");
        std::lock_guard<std::mutex> l(g_in.m);
        if (keyboard)   // plugged in mid-session (KVM): the current lock state
            for (auto [code, value] : g_in.leds) write_led(fd, code, value);
        g_in.devs[path] = dev;
    }
    closedir(d);
}

// Rescans when /dev/input changes (USB devices come and go with the KVM).
void scan_thread() {
    int in = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    inotify_add_watch(in, "/dev/input", IN_CREATE | IN_DELETE | IN_ATTRIB);
    input_scan();
    alignas(inotify_event) char buf[4096];
    while (!g_stop) {
        pollfd p{in, POLLIN, 0};
        if (poll(&p, 1, 200) <= 0) continue;
        bool changed = false;
        ssize_t n;
        while ((n = read(in, buf, sizeof buf)) > 0) {
            for (char* ptr = buf; ptr < buf + n;) {
                auto* ev = reinterpret_cast<inotify_event*>(ptr);
                if (ev->len && !std::strncmp(ev->name, "event", 5)) {
                    changed = true;
                    if (ev->mask & IN_DELETE) g_in.ignored.erase(std::string("/dev/input/") + ev->name);
                }
                ptr += sizeof(inotify_event) + ev->len;
            }
        }
        if (changed) { usleep(100000); input_scan(); }   // let udev finish with the new node
    }
    close(in);
}

void release_device(InputDev& d, const char* why) {
    for (int code : d.held) {
        g_ctrl.send("KEY code=" + std::to_string(code) + " value=0");
        g_in.mods.erase(code);
    }
    if (!d.held.empty())
        logf("{\"event\":\"input_released\",\"device\":\"%s\",\"keys\":%zu,\"why\":\"%s\"}", d.name.c_str(),
             d.held.size(), why);
    d.held.clear();
}

void set_grab(bool on) {
    std::lock_guard<std::mutex> l(g_in.m);
    g_in.grabbed = on;
    for (auto& [p, d] : g_in.devs) {
        if (!on) release_device(d, "ungrab");
        ioctl(d.fd, EVIOCGRAB, on ? 1 : 0);
    }
    if (!on) g_ctrl.send("RELEASE_ALL reason=ungrab");
}

bool mod(int a, int b) { return g_in.mods.count(a) || g_in.mods.count(b); }

void input_thread() {
    while (!g_stop) {
        std::vector<pollfd> pfds;
        std::vector<std::string> paths;
        {
            std::lock_guard<std::mutex> l(g_in.m);
            for (auto& [p, d] : g_in.devs) { pfds.push_back({d.fd, POLLIN, 0}); paths.push_back(p); }
        }
        if (pfds.empty()) { usleep(200000); continue; }
        if (poll(pfds.data(), pfds.size(), 200) <= 0) continue;
        for (size_t i = 0; i < pfds.size(); ++i) {
            if (!(pfds[i].revents & (POLLIN | POLLERR | POLLHUP))) continue;
            std::lock_guard<std::mutex> l(g_in.m);
            auto it = g_in.devs.find(paths[i]);
            if (it == g_in.devs.end()) continue;
            InputDev& d = it->second;
            input_event evs[64];
            ssize_t n = read(d.fd, evs, sizeof evs);
            if (n < 0 && errno == ENODEV) {      // unplugged (e.g. KVM switched away)
                release_device(d, "device_removed");
                logf("{\"event\":\"input_device_removed\",\"path\":\"%s\"}", d.path.c_str());
                int fd = d.fd;
                g_in.devs.erase(it);
                std::thread([fd] { close(fd); }).detach();   // slow close off the forwarding path
                continue;
            }
            for (ssize_t k = 0; k < n / ssize_t(sizeof(input_event)); ++k) {
                const input_event& e = evs[k];
                if (!g_in.grabbed) continue;
                if (e.type == EV_KEY && g_panel.is_open() && e.value == 2) { g_panel.key(e.code, 2); continue; }
                if (e.type == EV_KEY && e.value != 2) {           // repeats are generated by the host desktop
                    if (!g_panel.is_open()) { if (e.value == 1) d.held.insert(e.code); else d.held.erase(e.code); }
                    bool is_mod = e.code == KEY_LEFTCTRL || e.code == KEY_RIGHTCTRL || e.code == KEY_LEFTALT ||
                                  e.code == KEY_RIGHTALT || e.code == KEY_LEFTSHIFT || e.code == KEY_RIGHTSHIFT;
                    if (is_mod) { if (e.value) g_in.mods.insert(e.code); else g_in.mods.erase(e.code); }
                    bool ctrl_alt = mod(KEY_LEFTCTRL, KEY_RIGHTCTRL) && mod(KEY_LEFTALT, KEY_RIGHTALT);
                    if (e.value == 1 && ctrl_alt && mod(KEY_LEFTSHIFT, KEY_RIGHTSHIFT) && e.code == KEY_ESC) {
                        logf("{\"event\":\"escape\",\"keys\":\"ctrl+alt+shift+esc\"}");
                        g_stop = true;
                        continue;
                    }
                    if (e.value == 1 && ctrl_alt && ((e.code >= KEY_F1 && e.code <= KEY_F10) || e.code == KEY_F11 ||
                                                     e.code == KEY_F12) && g_vt.fd >= 0) {
                        int target = e.code <= KEY_F10 ? e.code - KEY_F1 + 1 : (e.code == KEY_F11 ? 11 : 12);
                        if (target != g_vt.num) {
                            d.held.erase(e.code);
                            logf("{\"event\":\"vt_switch_request\",\"to\":%d}", target);
                            ioctl(g_vt.fd, VT_ACTIVATE, target);
                        }
                        continue;
                    }
                    // Farstation's controls: the host gets key-ups for everything held (the shortcut's
                    // modifiers too), then the keyboard and mouse work the sidebar until it closes.
                    if (e.value == 1 && ctrl_alt && mod(KEY_LEFTSHIFT, KEY_RIGHTSHIFT) && e.code == KEY_SPACE) {
                        if (!g_pk.out) {
                            logf("{\"event\":\"panel\",\"available\":false}");
                            continue;
                        }
                        d.held.erase(e.code);
                        if (!g_panel.is_open()) {   // (local modifier tracking stays: the shortcut closes it too)
                            for (auto& [p2, d2] : g_in.devs) {
                                for (int code : d2.held) g_ctrl.send("KEY code=" + std::to_string(code) + " value=0");
                                d2.held.clear();
                            }
                            g_ctrl.send("RELEASE_ALL reason=panel");
                        }
                        g_panel.toggle();
                        logf("{\"event\":\"panel\",\"open\":%s}", g_panel.is_open() ? "true" : "false");
                        continue;
                    }
                    if (g_panel.is_open()) { g_panel.key(e.code, e.value); continue; }
                    g_ctrl.send("KEY code=" + std::to_string(e.code) + " value=" + std::to_string(e.value));
                } else if (e.type == EV_REL) {
                    if (e.code == REL_X) d.acc_dx += e.value;
                    else if (e.code == REL_Y) d.acc_dy += e.value;
                    else if (e.code == REL_WHEEL) d.acc_wv += e.value;
                    else if (e.code == REL_HWHEEL) d.acc_wh += e.value;
                } else if (e.type == EV_SYN && e.code == SYN_REPORT && g_panel.is_open()) {
                    if (d.acc_dx || d.acc_dy) g_panel.motion(d.acc_dx, d.acc_dy);
                    if (d.acc_wv) g_panel.wheel(d.acc_wv);
                    d.acc_dx = d.acc_dy = d.acc_wv = d.acc_wh = 0;
                } else if (e.type == EV_SYN && e.code == SYN_REPORT) {
                    if (d.acc_dx || d.acc_dy)
                        g_ctrl.send("REL dx=" + std::to_string(d.acc_dx) + " dy=" + std::to_string(d.acc_dy));
                    if (d.acc_wv || d.acc_wh)
                        g_ctrl.send("WHEEL v=" + std::to_string(d.acc_wv) + " h=" + std::to_string(d.acc_wh));
                    d.acc_dx = d.acc_dy = d.acc_wv = d.acc_wh = 0;
                }
            }
        }
    }
    std::lock_guard<std::mutex> l(g_in.m);
    for (auto& [p, d] : g_in.devs) {
        release_device(d, "exit");
        ioctl(d.fd, EVIOCGRAB, 0);
        close(d.fd);
    }
    g_in.devs.clear();
}

// ---------------------------------------------------------------- session

// Starts a non-blocking connect; the caller polls for POLLOUT, then calls finish_connect. -1 on failure.
int start_connect(const std::string& host, int port, std::string* why) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) || !res) {
        if (why) *why = "unknown host";
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int r = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (r && errno != EINPROGRESS) {
        if (why) *why = std::strerror(errno);
        close(fd);
        return -1;
    }
    return fd;
}

// After POLLOUT: true if connected (the socket is then blocking, with low-delay options).
bool finish_connect(int fd, std::string* why) {
    int err = 0;
    socklen_t len = sizeof err;
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
    if (err) {
        if (why) *why = err == ECONNREFUSED ? "refused (is farpoint-host running?)" : std::strerror(err);
        return false;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    timeval snd{1, 0};   // a dead network never blocks a sender (the input thread) on a full buffer
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &snd, sizeof snd);
    return true;
}

// Connects with a timeout, so an unreachable host (powered off, asleep) fails in seconds, not minutes.
// On failure *why says what happened ("refused", "timed out", ...).
int connect_tcp(const std::string& host, int port, int timeout_ms, std::string* why) {
    int fd = start_connect(host, port, why);
    if (fd < 0) return -1;
    pollfd p{fd, POLLOUT, 0};
    if (poll(&p, 1, timeout_ms) <= 0) { if (why) *why = "timed out"; close(fd); return -1; }
    if (!finish_connect(fd, why)) { close(fd); return -1; }
    return fd;
}

// Wake-on-LAN: the magic packet (6 x 0xff, then the MAC 16 times) as a UDP broadcast to port 9.
bool send_magic(const std::string& mac_text) {
    unsigned m[6];
    if (std::sscanf(mac_text.c_str(), "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) return false;
    uint8_t pkt[102];
    std::memset(pkt, 0xff, 6);
    for (int r = 0; r < 16; ++r)
        for (int k = 0; k < 6; ++k) pkt[6 + r * 6 + k] = uint8_t(m[k]);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(9);
    a.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    bool ok = sendto(fd, pkt, sizeof pkt, 0, reinterpret_cast<sockaddr*>(&a), sizeof a) == ssize_t(sizeof pkt);
    close(fd);
    return ok;
}

void log_stats(double span) {
    if (g_audio) {
        std::string a = g_audio->stats();
        std::string json = "{\"kind\":\"client_audio\",\"video_delay_ms\":" + std::to_string(g_video_delay_ms.load());
        std::istringstream is(a);
        for (std::string kv; is >> kv;) {
            size_t eq = kv.find('=');
            json += ",\"" + kv.substr(0, eq) + "\":" + kv.substr(eq + 1);
        }
        logf("%s}", json.c_str());
        g_ctrl.send("STATS stream=audio video_delay_ms=" + std::to_string(g_video_delay_ms.load()) + " " + a);
    }
    // Decryption covers all streams (one UDP thread): the same per-second figures on each stream's line.
    double crypt_ms = double(g_crypt_ns.exchange(0)) / 1e6 / span;
    uint64_t auth_fail = g_auth_fail.exchange(0), plain_dropped = g_plain_dropped.exchange(0);
    double panel_lat = 0, panel_fps = 0, panel_kbps = 0;   // for the sidebar: worst latency, best fps, all streams' rate
    for (auto& sp : g_streams) {
        Stream& s = *sp;
        std::vector<double> dec, net, lat, flip;
        {
            std::lock_guard<std::mutex> l(s.st_m);
            dec.swap(s.decode_ms);
            net.swap(s.net_ms);
        }
        uint64_t presented = 0, replaced = 0;
        std::vector<double> perr, ph;
        if (s.out) {
            std::lock_guard<std::mutex> l(s.out->lat_m);
            lat.swap(s.out->latency_ms);
            flip.swap(s.out->flip_interval_ms);
            perr.swap(s.out->phase_err_ms);
            ph.swap(s.out->phase_ms);
            presented = s.out->presented.exchange(0);
            replaced = s.out->replaced.exchange(0);
        }
        double fmax = flip.empty() ? 0 : *std::max_element(flip.begin(), flip.end());
        // Phase lock: ask the host to move this output's frame timing by most of the median error.
        int adjust_us = 0;
        uint64_t missed = 0, on_time = 0;
        if (s.out) {
            missed = s.out->flips_missed.exchange(0);
            on_time = s.out->flips_on_time.exchange(0);
            // Only a stream at about its full refresh rate can show that the margin is short. Below it (a
            // game's menus and loading screens at 15-25 fps, a game dipping) frames arrive off their usual
            // time and ~5% miss at any margin; raising it there kept it at 5-8 ms for minutes after each dip
            // and the host's phase lock followed it back and forth (a test PC, 2026-12-22: 0.01% missed at
            // 60 fps, 70% of the raises from seconds under 30 fps).
            bool steady = double(presented) * s.out->period_ns >= 0.9 * span * 1e9;
            if (g_phase_lock && missed + on_time >= 10) {
                Output& o = *s.out;
                constexpr int kMarginCheckS = 60, kMarginHoldS = 600;
                constexpr int kSettleS = 5;   // steady seconds for the host to follow a margin change
                if (o.raise_hold > 0) o.raise_hold--;
                if (o.probe_back_ms > 0) {   // probing the base margin: no raise, no trim
                    if (steady) {
                        if (o.raise_age++ >= 0) { o.lo_missed += missed; o.lo_flips += missed + on_time; }
                        if (o.raise_age >= kMarginCheckS) {
                            double hi = double(o.hi_missed) / double(o.hi_flips);
                            double lo = double(o.lo_missed) / double(o.lo_flips);
                            bool futile = lo < 1.3 * hi || o.lo_missed == 0;
                            logf("{\"event\":\"%s\",\"stream\":%d,\"raised_ms\":%.2f,\"base_ms\":%.2f,"
                                 "\"missed_raised\":%.4f,\"missed_base\":%.4f}", futile ? "margin_futile" : "margin_kept",
                                 s.id, o.probe_back_ms, o.raise_base_ms, hi, lo);
                            if (futile) o.raise_hold = kMarginHoldS, o.hold_floor_ms = o.target_ms;
                            else o.target_ms = o.probe_back_ms;
                            o.probe_back_ms = 0;
                            o.raise_base_ms = -1;
                            o.clean_seconds = 0;
                        }
                    }
                } else {
                    bool begun = false;
                    if (steady && missed * 20 > missed + on_time) {   // >5% missed: need more margin
                        if (!o.raise_hold) {
                            if (o.raise_base_ms < 0) {   // a run begins: its baseline
                                o.raise_base_ms = o.target_ms;
                                o.raise_age = -kSettleS;
                                begun = true;
                                o.hi_missed = o.hi_flips = 0;
                            }
                            o.target_ms = std::min(8.0, o.target_ms + 0.5);
                            o.clean_seconds = 0;
                        }
                    } else if (missed == 0 && ++o.clean_seconds >= 10) {
                        o.target_ms = std::max(o.raise_hold ? o.hold_floor_ms : g_margin_min_ms, o.target_ms - 0.25);
                        o.clean_seconds = 0;
                    }
                    if (o.raise_base_ms >= 0) {
                        if (o.target_ms <= o.raise_base_ms) {
                            o.raise_base_ms = -1;   // trimmed back already
                        } else if (steady && !begun) {   // every steady second at the raised margin counts
                            if (o.raise_age++ >= 0) { o.hi_missed += missed; o.hi_flips += missed + on_time; }
                            if (o.raise_age >= kMarginCheckS) {   // probe the base margin
                                o.probe_back_ms = o.target_ms;
                                o.target_ms = o.raise_base_ms;
                                o.raise_age = -kSettleS;
                                o.lo_missed = o.lo_flips = 0;
                            }
                        }
                    }
                }
            }
        }
        if (perr.size() >= 10 && g_phase_lock) {
            double e = pct(perr, 0.5);
            if (std::fabs(e) > 0.4) {
                adjust_us = int(std::lround(e * 0.7 * 1000));
                g_ctrl.send("PHASE stream=" + std::to_string(s.id) + " adjust_us=" + std::to_string(adjust_us));
            }
        }
        double rx_kbps = double(s.rx_bytes.exchange(0)) * 8 / 1000 / span;
        panel_kbps += rx_kbps;
        panel_fps = std::max(panel_fps, double(presented) / span);
        if (!lat.empty()) panel_lat = std::max(panel_lat, pct(lat, 0.5));
        char line[1536];
        std::snprintf(line, sizeof line,
                      "stream=%d rx_frames=%llu rx_kbps=%.0f lost=%llu incomplete=%llu keyreqs=%llu decoded=%llu "
                      "decode_errors=%llu queue_overflow=%llu decode=%s decode_ms_p50=%.2f decode_ms_p95=%.2f "
                      "net_ms_p50=%.2f net_ms_p95=%.2f presented=%llu replaced=%llu flip_ms_p50=%.2f flip_ms_max=%.2f "
                      "latency_ms_p50=%.2f latency_ms_p95=%.2f latency_ms_max=%.2f clock_rtt_us=%lld span=%.2f "
                      "phase_ms_p50=%.2f phase_err_ms_p50=%.2f phase_adjust_us=%d phase_target_ms=%.2f "
                      "flips_missed=%llu flips_on_time=%llu queued_late=%llu late_drops=%llu media=%s crypt_ms=%.3f "
                      "auth_fail=%llu plain_dropped=%llu",
                      s.id, (unsigned long long)s.rx_frames.exchange(0), rx_kbps,
                      (unsigned long long)s.lost.exchange(0), (unsigned long long)s.incomplete.exchange(0),
                      (unsigned long long)s.keyreqs.exchange(0), (unsigned long long)s.decoded.exchange(0),
                      (unsigned long long)s.decode_errors.exchange(0), (unsigned long long)s.q_overflow.exchange(0),
                      g_dec.vaapi ? "vaapi" : "cpu", pct(dec, 0.5), pct(dec, 0.95), pct(net, 0.5), pct(net, 0.95),
                      (unsigned long long)presented, (unsigned long long)replaced, pct(flip, 0.5), fmax, pct(lat, 0.5),
                      pct(lat, 0.95), lat.empty() ? 0 : *std::max_element(lat.begin(), lat.end()),
                      (long long)(g_ctrl.rtt_ns == INT64_MAX ? -1 : g_ctrl.rtt_ns / 1000), span,
                      pct(ph, 0.5), pct(perr, 0.5), adjust_us, s.out ? s.out->target_ms : 0.0,
                      (unsigned long long)missed, (unsigned long long)on_time,
                      (unsigned long long)(s.out ? s.out->queued_late.exchange(0) : 0),
                      (unsigned long long)(s.out ? s.out->late_drops.exchange(0) : 0), g_media.on ? "aes128gcm" : "plain",
                      crypt_ms, (unsigned long long)auth_fail, (unsigned long long)plain_dropped);
        g_ctrl.send(std::string("STATS ") + line);
        // same counters locally, as JSON
        std::string js = "{\"kind\":\"client_stream\"";
        fp::Msg m = fp::parse_msg(std::string("STATS ") + line);
        for (auto& [k, v] : m.kv)
            js += ",\"" + k + "\":" + (v.find_first_not_of("-.0123456789") == std::string::npos ? v : "\"" + v + "\"");
        logf("%s}", js.c_str());
    }
    g_panel.set_stats(panel_lat, panel_fps, panel_kbps / 1000);
}

}  // namespace

int main(int argc, char** argv) {
    std::string host, card = "/dev/dri/card0", present = "kms", decode = "vaapi";
    int port = fp::CONTROL_PORT, udp_port = fp::CONTROL_PORT + 1, vt = 0, fake_monitors = 2;
    double seconds = 0, want_hz = 0;
    unsigned want_w = 0, want_h = 0;
    bool input = true;
    std::vector<std::string> order;
    std::string layout;                                  // --layout FILE: the desktop's monitors.xml
    std::string status_file, status_id = "manual";
    std::string state_dir = "/var/lib/farpoint-client";   // --state DIR: identity and paired hosts
    std::string pair_code, client_name;                  // --pair CODE [--name NAME]
    std::string command;                                 // --command shutdown|restart [--force]
    bool force = false;
    bool init_only = false;
    std::string wake_mac;          // --wake MAC: wake the workstation (Wake-on-LAN) if it doesn't answer
    double wake_timeout_s = 120;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--port") port = std::atoi(next().c_str());
        else if (a == "--udp-port") udp_port = std::atoi(next().c_str());
        else if (a == "--vt") vt = std::atoi(next().c_str());
        else if (a == "--card") card = next();
        else if (a == "--render") g_dec.render = next();
        else if (a == "--decode") decode = next();
        else if (a == "--present") present = next();
        else if (a == "--monitors") fake_monitors = std::atoi(next().c_str());
        else if (a == "--seconds") seconds = std::atof(next().c_str());
        else if (a == "--no-input") input = false;
        else if (a == "--no-phase-lock") g_phase_lock = false;
        else if (a == "--no-audio") g_want_audio = false;
        else if (a == "--plain-media") g_plain_media = true;
        else if (a == "--no-mic") g_want_mic = false;
        else if (a == "--no-usb") g_want_usb = false;
        else if (a == "--usb-list") { std::fputs(fp::UsbForwarder::list().c_str(), stdout); return 0; }
        else if (a == "--usb-handback") return fp::UsbForwarder::handback();
        else if (a == "--no-camera") g_want_cam = false;
        else if (a == "--audio-offset" && i + 1 < argc) g_audio_offset_ms = std::atof(argv[++i]);
        else if (a == "--status-file") status_file = next();
        else if (a == "--status-id") status_id = next();
        else if (a == "--wake") wake_mac = next();
        else if (a == "--state") state_dir = next();
        else if (a == "--pair") pair_code = next();
        else if (a == "--name") client_name = next();
        else if (a == "--init") init_only = true;
        else if (a == "--command") command = next();
        else if (a == "--force") force = true;
        else if (a == "--margin-min") g_margin_min_ms = std::min(8.0, std::max(2.0, std::atof(next().c_str())));
        else if (a == "--wake-timeout") wake_timeout_s = std::atof(next().c_str());
        else if (a == "--order") {
            std::string v = next();
            size_t s = 0;
            while (s <= v.size()) { size_t c = v.find(',', s); if (c == std::string::npos) c = v.size(); order.push_back(v.substr(s, c - s)); s = c + 1; }
        } else if (a == "--layout") layout = next();
        else if (a == "--mode") {
            std::string v = next();
            if (std::sscanf(v.c_str(), "%ux%u@%lf", &want_w, &want_h, &want_hz) < 2) { std::fprintf(stderr, "bad --mode\n"); return 2; }
        } else if (a[0] != '-' && host.empty()) host = a;
        else {
            std::fprintf(stderr,
                         "usage: %s HOST [--port N] [--udp-port N] [--vt N] [--card PATH] [--render PATH]\n"
                         "       [--decode vaapi|sw] [--present kms|none] [--monitors N] [--order DP-1,DP-2] [--layout FILE]\n"
                         "       [--mode WxH[@HZ]] [--margin-min MS] [--no-input] [--no-phase-lock] [--no-audio] [--no-mic] [--no-usb] [--no-camera] [--plain-media] [--audio-offset MS]\n"
                         "       [--seconds N] [--status-file PATH --status-id ID]\n"
                         "       [--wake MAC [--wake-timeout S]] [--state DIR]\n"
                         "       %s HOST --pair CODE [--name NAME] [--state DIR]   pair with a host (its farpoint-host --pair-code)\n"
                         "       %s HOST --command shutdown|restart [--force]      power control (paired host)\n"
                         "       %s --init [--state DIR]                           create this client's key\n"
                         "       %s --usb-list                                     USB devices: which go to the workstation\n",
                         argv[0], argv[0], argv[0], argv[0], argv[0]);
            return 2;
        }
    }
    // --- identity: this client's key (created on first use; group-readable for the pairing UI) ---
    mkdir(state_dir.c_str(), 02770);
    fp::Identity identity;
    {
        char hn[64] = "farstation";
        gethostname(hn, sizeof hn);
        if (client_name.empty()) client_name = hn;
        std::string why;
        if (!fp::load_or_create_identity(state_dir, "client", client_name, 0640, identity, &why)) {
            std::fprintf(stderr, "farpoint-client: identity in %s: %s\n", state_dir.c_str(), why.c_str());
            return 1;
        }
    }
    if (init_only) {
        std::printf("client key %s in %s\n", fp::short_fingerprint(identity.fingerprint).c_str(), state_dir.c_str());
        return 0;
    }
    if (host.empty()) { std::fprintf(stderr, "HOST required\n"); return 2; }
    SSL_CTX* tls = nullptr;
    {
        std::string why;
        tls = fp::make_tls_ctx(false, identity, &why);
        if (!tls) { std::fprintf(stderr, "farpoint-client: TLS: %s\n", why.c_str()); return 1; }
    }

    // --- power control: one command over the pinned connection, no session ---
    if (!command.empty()) {
        std::string why;
        bool fatal = false;
        int fd = connect_tcp(host, port, 3000, &why);
        std::unique_ptr<fp::TlsConn> c = fd >= 0 ? secure(tls, fd, host, state_dir, &why, &fatal) : nullptr;
        if (!c) {
            std::printf("{\"event\":\"command\",\"ok\":false,\"what\":\"%s\"}\n", why.c_str());
            return 1;
        }
        c->write_all("COMMAND action=" + command + (force ? " force=1" : "") + "\n");
        std::string line;
        if (!c->read_line(line, 10000)) {
            std::printf("{\"event\":\"command\",\"ok\":false,\"what\":\"no answer from %s\"}\n", host.c_str());
            return 1;
        }
        fp::Msg m = fp::parse_msg(line);
        std::string what = m.get("what");   // percent-encoded (spaces)
        std::string text;
        for (size_t i = 0; i < what.size(); ++i) {
            unsigned v;
            if (what[i] == '%' && i + 2 < what.size() && std::sscanf(what.c_str() + i + 1, "%2x", &v) == 1) { text += char(v); i += 2; }
            else text += what[i];
        }
        for (char& ch : text) if (ch == '"' || ch == '\\') ch = '\'';
        bool ok = m.type == "DONE" && m.num("ok", 0);
        std::printf("{\"event\":\"command\",\"ok\":%s,\"blocked\":%s,\"what\":\"%s\"}\n", ok ? "true" : "false",
                    m.num("blocked", 0) ? "true" : "false",
                    m.type == "BYE" ? ("refused: " + m.get("reason")).c_str() : text.c_str());
        return ok ? 0 : m.num("blocked", 0) ? 3 : 1;
    }

    // --- pairing: prove the host's code, check the host's proof, remember its key ---
    if (pair_code == "-") {   // from stdin (the chooser's helper: never on a command line)
        char line[128] = "";
        if (!std::fgets(line, sizeof line, stdin)) line[0] = 0;
        pair_code = line;
        while (!pair_code.empty() && (pair_code.back() == '\n' || pair_code.back() == '\r')) pair_code.pop_back();
        if (pair_code.empty()) { std::printf("{\"event\":\"pair_failed\",\"what\":\"no pairing code\"}\n"); return 1; }
    }
    if (!pair_code.empty()) {
        std::string why;
        int fd = connect_tcp(host, port, 3000, &why);
        fp::TlsConn c;
        if (fd < 0 || !c.handshake(tls, fd, false, 3000, &why)) {
            std::printf("{\"event\":\"pair_failed\",\"what\":\"cannot connect to %s: %s\"}\n", host.c_str(), why.c_str());
            return 1;
        }
        std::string host_fpr = c.peer_fingerprint;
        std::string safe_name = client_name;
        for (char& ch : safe_name) if (ch == ' ' || ch == '=') ch = '-';
        c.write_all("PAIR name=" + safe_name + " proof=" +
                    fp::pairing_proof(pair_code, "client", host_fpr, identity.fingerprint) + "\n");
        std::string line;
        if (!c.read_line(line, 10000)) {
            std::printf("{\"event\":\"pair_failed\",\"what\":\"no answer from %s\"}\n", host.c_str());
            return 1;
        }
        fp::Msg m = fp::parse_msg(line);
        if (m.type != "PAIRED") {
            std::string r = m.get("reason");
            std::printf("{\"event\":\"pair_failed\",\"what\":\"%s\"}\n",
                        r == "pairing_failed" ? "wrong pairing code" : ("refused: " + r).c_str());
            return 1;
        }
        if (!fp::proof_equal(m.get("proof"), fp::pairing_proof(pair_code, "host", host_fpr, identity.fingerprint))) {
            std::printf("{\"event\":\"pair_failed\",\"what\":\"the host could not prove it knows the code (not the real host?)\"}\n");
            return 1;
        }
        std::vector<PairedHost> hosts = load_hosts(state_dir), keep;
        for (auto& h : hosts) if (h.addr != host) keep.push_back(h);
        std::string mac = m.get("mac", "-");
        keep.push_back({host, host_fpr, looks_like_mac(mac) ? mac : "-", m.get("name", host)});
        if (!save_hosts(state_dir, keep)) {
            std::printf("{\"event\":\"pair_failed\",\"what\":\"cannot write %s/hosts\"}\n", state_dir.c_str());
            return 1;
        }
        std::printf("{\"event\":\"paired\",\"host\":\"%s\",\"name\":\"%s\",\"host_key\":\"%s\",\"mac\":\"%s\"}\n",
                    host.c_str(), m.get("name", host).c_str(), fp::short_fingerprint(host_fpr).c_str(), mac.c_str());
        return 0;
    }
    struct sigaction sa{};
    sa.sa_handler = [](int) { g_stop = true; };
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
    for (int sig : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT}) signal(sig, crash_handler);
    g_dec.vaapi = decode == "vaapi";
    bool kms = present == "kms";

    // --- decoder device ---
    if (g_dec.vaapi) {
        if (av_hwdevice_ctx_create(&g_dec.hw, AV_HWDEVICE_TYPE_VAAPI, g_dec.render.c_str(), nullptr, 0) < 0) {
            logf("{\"event\":\"error\",\"what\":\"video decoder (VAAPI on %s) unavailable\"}", g_dec.render.c_str());
            std::fprintf(stderr, "VAAPI device %s unavailable (try --decode sw)\n", g_dec.render.c_str());
            return 1;
        }
        auto* dev = reinterpret_cast<AVHWDeviceContext*>(g_dec.hw->data);
        g_dec.dpy = static_cast<AVVAAPIDeviceContext*>(dev->hwctx)->display;
        logf("{\"event\":\"decoder\",\"api\":\"vaapi\",\"device\":\"%s\",\"vendor\":\"%s\"}", g_dec.render.c_str(),
             vaQueryVendorString(g_dec.dpy));
    } else {
        logf("{\"event\":\"decoder\",\"api\":\"cpu\",\"cpu_decode\":true}");
    }

    // --- control connection first: if the host is unreachable, fail before touching the display ---
    // No answer at all (powered off, asleep) with --wake: send the magic packet and wait for it on the
    // screens below. "Refused" means the workstation is up without farpoint-host: that fails at once.
    int first_fd = -1;
    bool waking = false;
    {
        std::string why;
        // A running workstation on the LAN answers within a millisecond; with --wake, decide after 1 s
        // that it's off, so the magic packet and the "waking" screen come without a long pause.
        first_fd = connect_tcp(host, port, wake_mac.empty() ? 3000 : 1000, &why);
        if (first_fd < 0 && !wake_mac.empty() && why.rfind("refused", 0) != 0) {
            if (!send_magic(wake_mac)) {
                logf("{\"event\":\"error\",\"what\":\"cannot send Wake-on-LAN to %s (bad MAC?)\"}", wake_mac.c_str());
                return 1;
            }
            waking = true;
            logf("{\"event\":\"waking\",\"host\":\"%s\",\"mac\":\"%s\",\"because\":\"%s\",\"timeout_s\":%.0f}",
                 host.c_str(), wake_mac.c_str(), why.c_str(), wake_timeout_s);
        } else if (first_fd < 0) {
            logf("{\"event\":\"error\",\"what\":\"cannot connect to %s:%d: %s\"}", host.c_str(), port, why.c_str());
            std::fprintf(stderr, "cannot connect to %s:%d: %s\n", host.c_str(), port, why.c_str());
            return 1;
        }
    }

    // TLS and the host's key, before touching the display: not paired is an error to show on the desktop.
    std::unique_ptr<fp::TlsConn> first_conn;
    if (first_fd >= 0) {
        std::string why;
        bool fatal = false;
        first_conn = secure(tls, first_fd, host, state_dir, &why, &fatal);
        if (!first_conn) {
            logf("{\"event\":\"error\",\"what\":\"%s\"}", why.c_str());
            std::fprintf(stderr, "%s\n", why.c_str());
            return 1;
        }
    }

    // --- display: own VT, then KMS ---
    if (kms) {
        if (vt > 0 && !vt_setup(vt)) return 1;
        if (!open_display(card, order, layout, want_w, want_h, want_hz)) {
            vt_restore();
            logf("{\"event\":\"error\",\"what\":\"no connected monitors\"}");
            std::fprintf(stderr, "no monitors\n");
            return 1;
        }
        if (drmSetMaster(g_disp.fd)) {
            logf("{\"event\":\"error\",\"what\":\"drmSetMaster failed (is X on this VT? use --vt)\"}");
            vt_restore();
            return 1;
        }
        g_disp.master = true;
        // Per monitor, once for all connections: decode targets, the black screen, the notice screen.
        for (auto& o : g_disp.outs) {
            o->black = make_dumb(g_disp.fd, o->mode.hdisplay, o->mode.vdisplay);
            o->notice = make_dumb(g_disp.fd, o->mode.hdisplay, o->mode.vdisplay);
            if (g_dec.vaapi) {
                if (!va_setup_output(g_dec.dpy, *o, o->vc, 4)) {
                    logf("{\"event\":\"error\",\"what\":\"VAAPI video processing setup failed for monitor %d\"}", o->index);
                    drmDropMaster(g_disp.fd);
                    vt_restore();
                    return 1;
                }
            } else {
                for (int k = 0; k < 4; ++k) o->bufs.push_back(make_dumb(g_disp.fd, o->mode.hdisplay, o->mode.vdisplay));
                logf("{\"event\":\"scanout\",\"output\":%d,\"path\":\"cpu-swscale\",\"cpu_convert\":true}", o->index);
            }
        }
        modeset_all();
    }
    g_disp.wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (kms) {   // the reconnect notice's font (else it falls back to the built-in 5x7 font)
        std::string why;
        g_nfont_ok = g_nfont.load({"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"},
                                  {"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"}, &why);
        if (!g_nfont_ok) logf("{\"event\":\"warning\",\"what\":\"notice font: %s\"}", why.c_str());
    }
    // Farstation's controls: the sidebar on the rightmost monitor that has an overlay plane.
    if (kms && input) {
        Output* po = nullptr;
        for (auto& o : g_disp.outs) if (o->overlay) po = o.get();
        std::string why;
        if (!po) {
            logf("{\"event\":\"panel\",\"available\":false,\"why\":\"no overlay plane\"}");
        } else if (!g_pk.font.load({"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"},
                                   {"/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"}, &why)) {
            logf("{\"event\":\"panel\",\"available\":false,\"why\":\"%s\"}", why.c_str());
        } else {
            int mh = int(po->mode.vdisplay);
            int sw = fp::Panel::width_for(mh);
            g_pk.shadow = std::max(8, sw / 24);
            g_pk.w = std::min(int(po->mode.hdisplay), sw + g_pk.shadow);
            g_pk.h = mh;
            g_pk.buf = make_dumb(g_disp.fd, uint32_t(g_pk.w), uint32_t(g_pk.h), DRM_FORMAT_ARGB8888);
            if (g_pk.buf.fb && g_pk.buf.map) {
                g_pk.out = po;
                g_pk.canvas.resize(g_pk.w, g_pk.h);
                g_panel.layout(g_pk.w - g_pk.shadow, g_pk.h, mh / 1080.0);
                int wake_fd = g_disp.wake;
                g_panel.wake = [wake_fd] { uint64_t one = 1; if (write(wake_fd, &one, sizeof one) < 0) {} };
                g_panel.disconnect = [] { g_stop = true; };
                g_panel.log = [](const std::string& j) { logf("%s", j.c_str()); };
                const char* helper = std::getenv("FARPOINT_CONTROL");
                g_panel.start(helper ? helper : "/usr/local/sbin/farstation-control");
                logf("{\"event\":\"panel\",\"available\":true,\"monitor\":%d,\"plane\":%u,\"size\":\"%dx%d\"}",
                     po->index, po->overlay, g_pk.w, g_pk.h);
            } else {
                logf("{\"event\":\"panel\",\"available\":false,\"why\":\"no ARGB buffer\"}");
            }
        }
    }

    // --- UDP ---
    int udp = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    // Both monitors' frames arrive together in line-rate bursts (a keyframe alone is ~300 KB): the buffer must
    // hold several. SO_RCVBUF is silently capped at net.core.rmem_max (Debian: 208 KB, so 416 KB), which
    // dropped datagrams - incomplete frames, and a frozen monitor until the next keyframe (~0.25 s).
    // As root, SO_RCVBUFFORCE ignores the cap; the size we got goes in the log.
    int rcvbuf = 8 << 20;
    if (setsockopt(udp, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof rcvbuf) != 0)
        setsockopt(udp, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
    int got = 0;
    socklen_t gotlen = sizeof got;
    getsockopt(udp, SOL_SOCKET, SO_RCVBUF, &got, &gotlen);
    logf("{\"event\":\"udp\",\"rcvbuf_kb\":%d}", got / 1024);
    sockaddr_in ua{};
    ua.sin_family = AF_INET;
    ua.sin_port = htons(uint16_t(udp_port));
    if (bind(udp, reinterpret_cast<sockaddr*>(&ua), sizeof ua)) { perror("bind udp"); vt_restore(); return 1; }
    char hn[64] = "farstation";
    gethostname(hn, sizeof hn);

    std::thread ut(udp_thread, udp);
    std::thread it;
    std::thread st;
    if (input) {
        st = std::thread(scan_thread);
        it = std::thread(input_thread);
    }
    drmEventContext ev{};
    ev.version = 3;
    ev.page_flip_handler2 = [](int fd, unsigned seq, unsigned tv_sec, unsigned tv_usec, unsigned crtc, void* data) {
        on_flip(fd, seq, tv_sec, tv_usec, crtc, data);
    };

    // --- the connection ---
    // handshake -> live; a lost connection (or the host restarting) -> waiting <-> connecting -> handshake ...
    // The VT, the monitors and input stay ours throughout; the monitors show a notice while it's lost.
    enum class Link { handshake, live, waiting, connecting };
    Link link = Link::handshake;
    int conn_fd = -1;                                 // Link::connecting: connect in progress
    uint64_t t0 = fp::mono_ns(), link_since = t0, last_rx = t0, next_attempt = 0, lost_ns = 0;
    bool ever_live = false;                           // the first connection reached GO
    int attempts = 0, rc = 0;
    std::string lost_what;                            // the notice's line: what happened
    std::vector<std::unique_ptr<Stream>> incoming;    // the handshake's STREAMs, live at GO
    std::unique_ptr<fp::AudioOut> incoming_audio;
    fp::MediaKey incoming_media;                      // the handshake's media key, live at GO
    // Microphone: the host's virtual microphone (MIC port=N) and, while it's in use (MIC on=1), capture.
    std::unique_ptr<fp::MicIn> mic;
    fp::MediaKey mic_key;
    sockaddr_in mic_dest{};
    std::atomic<uint64_t> mic_sent{0}, mic_send_errors{0};
    // Remote USB: Farstation's eligible devices on the workstation while the session is live.
    fp::UsbForwarder usb;
    // Webcam: offered if Farstation has an MJPEG camera; it runs only while the workstation asks (CAM on=1).
    std::string cam_device = g_want_cam && kms ? fp::find_mjpeg_camera() : std::string();
    fp::CamIn cam;
    auto reconnect_for_device = [&](std::string* why) -> std::unique_ptr<fp::TlsConn> {
        bool fatal = false;
        int fd = connect_tcp(host, port, 3000, why);
        return fd >= 0 ? secure(tls, fd, host, state_dir, why, &fatal) : nullptr;
    };
    auto mic_stop = [&]() {
        if (mic) logf("{\"event\":\"mic\",\"capturing\":false}");
        mic.reset();
    };
    fp::LineReader rd;

    std::string host_label = host;                    // the sidebar names the workstation as paired
    for (auto& h : load_hosts(state_dir)) if (h.addr == host && !h.name.empty()) host_label = h.name;
    g_panel.set_session(host_label, "connecting");
    auto set_status = [&](const char* state) {        // for the menu launcher (see farpoint-session)
        g_panel.set_session(host_label, state);
        if (status_file.empty()) return;
        std::string tmp = status_file + ".client";
        FILE* f = std::fopen(tmp.c_str(), "w");
        if (!f) return;
        std::fprintf(f, "%s %s\n", status_id.c_str(), state);
        std::fclose(f);
        chmod(tmp.c_str(), 0644);
        rename(tmp.c_str(), status_file.c_str());
    };

    auto begin_handshake = [&](std::unique_ptr<fp::TlsConn> c) {
        int fd = c->fd;
        g_ctrl.set(std::move(c));
        rd = fp::LineReader();
        incoming.clear();
        incoming_audio.reset();
        link = Link::handshake;
        link_since = last_rx = fp::mono_ns();
        sockaddr_in local{};
        socklen_t ll = sizeof local;
        getsockname(fd, reinterpret_cast<sockaddr*>(&local), &ll);
        char local_s[64];
        inet_ntop(AF_INET, &local.sin_addr, local_s, sizeof local_s);
        g_ctrl.send("HELLO version=" + std::to_string(fp::PROTO_VERSION) + " udp_port=" + std::to_string(udp_port) +
                    " udp_addr=" + local_s + " client=" + hn + (g_want_audio ? " audio=opus" : "") +
                    (g_plain_media ? "" : " media=aes128gcm") + (g_want_mic && kms ? " mic=opus" : "") +
                    (cam_device.empty() ? "" : " cam=mjpeg"));
        int nmon = kms ? int(g_disp.outs.size()) : fake_monitors;
        for (int i = 0; i < nmon; ++i) {
            if (kms) {
                Output& o = *g_disp.outs[size_t(i)];
                char line[512];
                const drmModeModeInfo& md = o.mode;
                std::snprintf(line, sizeof line,
                              "MONITOR index=%d id=%08x model=%s conn=%s w=%u h=%u mhz=%.0f "
                              "modeline=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u", i,
                              o.edid_serial, o.model.empty() ? "unknown" : o.model.c_str(), o.conn.c_str(),
                              md.hdisplay, md.vdisplay, mode_hz(md) * 1000, md.clock, md.hdisplay, md.hsync_start,
                              md.hsync_end, md.htotal, md.vdisplay, md.vsync_start, md.vsync_end, md.vtotal, md.flags);
                std::string msg = line;
                if (o.edid.size() == 128) {   // identity: the host's virtual monitor presents this monitor's make/model/serial
                    static const char* hex = "0123456789abcdef";
                    msg += " edid=";
                    for (uint8_t b : o.edid) { msg += hex[b >> 4]; msg += hex[b & 15]; }
                }
                g_ctrl.send(msg);
            } else {
                g_ctrl.send("MONITOR index=" + std::to_string(i) + " id=none conn=none w=1920 h=1080 mhz=60000");
            }
        }
        g_ctrl.send("READY");
    };

    // Ends the current connection's streams and audio (the monitors keep what they show).
    auto teardown = [&]() {
        std::vector<std::unique_ptr<Stream>> old;
        std::unique_ptr<fp::AudioOut> old_audio;
        {
            std::lock_guard<std::mutex> l(g_sess_m);
            old.swap(g_streams);
            old_audio = std::move(g_audio);
            g_media = fp::MediaKey{};   // the old connection's packets: no longer accepted
            g_media_gen++;
        }
        for (auto& s : old) {
            s->quit = true;
            s->cv.notify_all();
            if (s->th.joinable()) s->th.join();
        }
        old_audio.reset();
        incoming.clear();
        incoming_audio.reset();
        mic_stop();
        mic_key = fp::MediaKey{};
        usb.stop();   // devices back to Farstation (attached again once reconnected)
        cam.stop();
        g_ctrl.set(nullptr);
    };

    auto notice_secs = [&]() { return (fp::mono_ns() - lost_ns) / 1000000000ull; };
    auto notice_title = [&]() { return (waking ? "Waking " : "Reconnecting to ") + host_label; };
    auto attempt_line = [&]() {
        return (waking ? "Waiting " : "Trying again \xc2\xb7 ") + std::to_string(notice_secs()) + " s";
    };

    auto show_notice = [&]() {
        if (!kms) return;
        // Let flips in flight land (up to 200 ms), then the notice on every monitor at once.
        for (int i = 0; i < 20; ++i) {
            bool busy = false;
            for (auto& o : g_disp.outs) { std::lock_guard<std::mutex> l(o->m); busy |= o->pending >= 0; }
            if (!busy) break;
            pollfd p{g_disp.fd, POLLIN, 0};
            if (poll(&p, 1, 10) > 0) drmHandleEvent(g_disp.fd, &ev);
        }
        for (auto& o : g_disp.outs) {
            draw_notice(*o, notice_title(), lost_what, attempt_line(), notice_secs());
            std::lock_guard<std::mutex> l(o->m);
            o->ready.buf = -1;
        }
        g_disp.notice = true;
        if (g_disp.master) {
            drmModeAtomicReq* req = drmModeAtomicAlloc();
            for (auto& o : g_disp.outs) add_plane(req, *o, o->notice.fb);
            if (drmModeAtomicCommit(g_disp.fd, req, 0, nullptr))
                logf("{\"event\":\"warning\",\"what\":\"notice commit: %s\"}", strerror(errno));
            drmModeAtomicFree(req);
        }
        for (auto& o : g_disp.outs) { std::lock_guard<std::mutex> l(o->m); o->displayed = -1; o->pending = -1; }
    };

    // The host desktop switched a monitor off (idle) or on again: standby for the real one, or back on.
    auto set_power = [&](Output& o, bool on) {
        if (!kms || o.powered_off == !on) return;
        for (int i = 0; i < 10; ++i) {   // let a flip in flight land first
            { std::lock_guard<std::mutex> l(o.m); if (o.pending < 0) break; }
            pollfd p{g_disp.fd, POLLIN, 0};
            if (poll(&p, 1, 10) > 0) drmHandleEvent(g_disp.fd, &ev);
        }
        o.powered_off = !on;
        if (on) o.power_on_ns = fp::mono_ns();
        {
            std::lock_guard<std::mutex> l(o.m);
            o.pending = -1;
            o.ready.buf = -1;
        }
        if (!g_disp.master) return;   // another VT: applied when we're back (modeset_all)
        drmModeAtomicReq* req = drmModeAtomicAlloc();
        add_output(req, o);
        int r = drmModeAtomicCommit(g_disp.fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
        drmModeAtomicFree(req);
        logf("{\"event\":\"monitor_power\",\"output\":%d,\"on\":%s,\"ok\":%s}", o.index, on ? "true" : "false",
             r == 0 ? "true" : "false");
    };
    auto all_on = [&]() {   // e.g. the connection is lost: the notice must be visible
        for (auto& o : g_disp.outs) set_power(*o, true);
    };

    // The connection is gone. Before the first session was live that ends the client (with the reason);
    // after, it reconnects. Returns false if the client ends.
    auto lose = [&](const std::string& why, const std::string& what, uint64_t retry_after_ns) {
        teardown();
        if (!ever_live && !waking) {
            logf("{\"event\":\"error\",\"what\":\"%s\"}", why.c_str());
            rc = 1;
            g_stop = true;
            return false;
        }
        uint64_t now = fp::mono_ns();
        bool was_live = link == Link::live;
        logf("{\"event\":\"connection_lost\",\"why\":\"%s\",\"was\":\"%s\"}", why.c_str(), was_live ? "live" : "handshake");
        link = Link::waiting;
        next_attempt = now + retry_after_ns;
        if (was_live) {   // a failed reconnect handshake keeps the first loss's time and attempt count
            lost_ns = now;
            attempts = 0;
        }
        if (!waking) lost_what = what;
        all_on();
        show_notice();
        set_status(waking ? "waking" : "reconnecting");
        return true;
    };

    auto go_live = [&]() {
        {
            std::lock_guard<std::mutex> l(g_sess_m);
            g_streams = std::move(incoming);
            g_audio = std::move(incoming_audio);
            g_media = incoming_media;
            g_media_gen++;
        }
        incoming_media = fp::MediaKey{};
        incoming.clear();
        for (auto& s : g_streams) s->th = std::thread(decoder_thread, std::ref(*s));
        for (auto& s : g_streams) request_key(*s, ever_live ? "reconnect" : "start");
        if (ever_live)
            logf("{\"event\":\"reconnected\",\"after_s\":%.1f,\"attempts\":%d}", double(fp::mono_ns() - lost_ns) / 1e9,
                 attempts);
        if (waking)
            logf("{\"event\":\"woke\",\"after_s\":%.1f,\"attempts\":%d}", double(fp::mono_ns() - lost_ns) / 1e9, attempts);
        waking = false;
        ever_live = true;
        link = Link::live;
        if (g_want_usb && kms)
            usb.start([&](std::string* why) -> std::unique_ptr<fp::TlsConn> {
                bool fatal = false;
                int fd = connect_tcp(host, port, 3000, why);
                return fd >= 0 ? secure(tls, fd, host, state_dir, why, &fatal) : nullptr;
            }, [](const std::string& json) { logf("%s", json.c_str()); });
        g_disp.notice = false;   // the first frame flips over the notice
        set_status("running");
    };

    uint64_t last_magic = fp::mono_ns();
    if (waking) {   // the notice until the workstation is up and its host answers
        link = Link::waiting;
        lost_ns = next_attempt = fp::mono_ns();
        lost_what = "Farstation sent it a wake-up signal. Starting can take a minute.";
        show_notice();
        set_status("waking");
    } else {
        begin_handshake(std::move(first_conn));
    }
    uint64_t last_ping = 0, last_stats = t0, last_mon_check = 0, monitors_gone_since = 0, last_notice = 0;
    char buf[4096];
    while (!g_stop) {
        uint64_t now = fp::mono_ns();
        if (seconds > 0 && double(now - t0) / 1e9 >= seconds) break;
        // The KVM switched away: Farstation's monitors are gone, and the same physical monitors are about to
        // appear on the workstation. End the session now, so the host removes the virtual monitors before the
        // desktop sees both (it would then mix up their saved layouts).
        bool power_settling = false;   // a monitor in standby, or woken < 5 s ago: its hotplug state isn't news
        for (auto& o : g_disp.outs)
            power_settling |= o->powered_off || (o->power_on_ns && now - o->power_on_ns < 5000000000ull);
        if (kms && now - last_mon_check >= 250000000ull) {
            last_mon_check = now;
            if (power_settling || session_monitors_connected(card)) monitors_gone_since = 0;
            else if (!monitors_gone_since) monitors_gone_since = now;
            else if (now - monitors_gone_since >= 500000000ull) {
                logf("{\"event\":\"monitors_disconnected\",\"action\":\"end session\"}");
                g_ctrl.bye("monitors_disconnected");
                g_ctrl.set(nullptr);
                break;
            }
        }
        // --- connection upkeep ---
        if (link == Link::waiting && now >= next_attempt) {
            attempts++;
            std::string why;
            conn_fd = start_connect(host, port, &why);
            if (conn_fd >= 0) { link = Link::connecting; link_since = now; }
            else next_attempt = now + 1000000000ull;
        }
        if (link == Link::connecting && now - link_since > 1500000000ull) {   // no answer: try again
            close(conn_fd);
            conn_fd = -1;
            link = Link::waiting;
            next_attempt = now;
        }
        if (link == Link::handshake && now - link_since > 10000000000ull &&
            !lose("no answer from host", "The workstation did not answer.", 0))
            break;
        if (link == Link::live && now - last_rx > 3000000000ull &&
            !lose("no data from the host for 3 s", "The connection to the workstation was lost.", 0))
            break;
        if (waking) {
            if (now - lost_ns > uint64_t(wake_timeout_s * 1e9)) {
                logf("{\"event\":\"error\",\"what\":\"the workstation did not wake up within %.0f s (Wake-on-LAN on, ErP off in its BIOS?)\"}",
                     wake_timeout_s);
                rc = 1;
                break;
            }
            if (now - last_magic >= 5000000000ull && link != Link::handshake) {   // in case one was missed
                send_magic(wake_mac);
                last_magic = now;
            }
        }
        if (g_disp.notice && now - last_notice >= 1000000000ull) {
            last_notice = now;
            for (auto& o : g_disp.outs) {
                update_notice_attempt(*o, notice_title(), attempt_line(), notice_secs());
                // Drawn straight into the buffer on screen: tell the driver, or a display that compresses
                // its scanout (i915 FBC, on Farstation's first monitor) keeps showing the old picture.
                drmModeDirtyFB(g_disp.fd, o->notice.fb, nullptr, 0);
            }
        }
        if ((link == Link::live || link == Link::handshake) && now - last_ping > 200000000ull) {   // 5/s: farpoint_offset.h
            g_ctrl.send("PING t=" + std::to_string(now));
            last_ping = now;
        }
        if (now - last_stats >= 1000000000ull) {
            if (link == Link::live) log_stats(double(now - last_stats) / 1e9);
            if (mic) {
                logf("{\"kind\":\"client_mic\",\"packets\":%llu,\"sent\":%llu,\"send_errors\":%llu,\"peak\":%.3f}",
                     (unsigned long long)mic->packets.exchange(0), (unsigned long long)mic_sent.exchange(0),
                     (unsigned long long)mic_send_errors.exchange(0), double(mic->peak.exchange(0)));
            }
            last_stats = now;
        }

        // Farstation's controls: draw when changed, put on or take off the overlay plane.
        if (g_pk.out && g_disp.master) {
            Output& po = *g_pk.out;
            bool want = g_panel.is_open();
            if (want && po.powered_off) {   // the host desktop put this monitor to sleep: wake it for the sidebar
                set_power(po, true);
                g_pk.forced_on = true;
            }
            bool changed = g_panel.take_dirty();
            if (want && (changed || !g_pk.shown)) panel_draw();
            if (want != g_pk.shown) {
                drmModeAtomicReq* req = drmModeAtomicAlloc();
                add_overlay(req, po, want);
                int r = drmModeAtomicCommit(g_disp.fd, req, 0, nullptr);   // blocking: after a flip in flight
                drmModeAtomicFree(req);
                if (r) logf("{\"event\":\"warning\",\"what\":\"panel plane: %s\"}", strerror(errno));
                g_pk.shown = want && r == 0;
                if (want && r) g_panel.set_open(false);
                if (!want && g_pk.forced_on) {
                    g_pk.forced_on = false;
                    if (!po.host_on) set_power(po, false);
                }
            }
        }
        std::vector<pollfd> pfds = {{g_disp.wake, POLLIN, 0}};
        int i_ctrl = -1, i_conn = -1, i_drm = -1, i_vt = -1;
        if (link == Link::live || link == Link::handshake) { i_ctrl = int(pfds.size()); pfds.push_back({g_ctrl.fd, POLLIN, 0}); }
        if (link == Link::connecting) { i_conn = int(pfds.size()); pfds.push_back({conn_fd, POLLOUT, 0}); }
        if (kms) { i_drm = int(pfds.size()); pfds.push_back({g_disp.fd, POLLIN, 0}); }
        if (g_vt.sigfd >= 0) { i_vt = int(pfds.size()); pfds.push_back({g_vt.sigfd, POLLIN, 0}); }
        if (poll(pfds.data(), pfds.size(), 100) < 0) continue;

        if (i_conn >= 0 && (pfds[size_t(i_conn)].revents & (POLLOUT | POLLERR | POLLHUP))) {
            std::string why;
            bool fatal = false;
            std::unique_ptr<fp::TlsConn> c;
            int fd = conn_fd;
            conn_fd = -1;
            if (!finish_connect(fd, &why)) close(fd);               // not connected: the socket is still ours
            else c = secure(tls, fd, host, state_dir, &why, &fatal);   // takes the socket either way
            if (c) {
                logf("{\"event\":\"reconnecting\",\"attempt\":%d,\"what\":\"connected, handshake\"}", attempts);
                begin_handshake(std::move(c));
            } else if (fatal) {
                logf("{\"event\":\"error\",\"what\":\"%s\"}", why.c_str());
                rc = 1;
                break;
            } else {
                link = Link::waiting;
                next_attempt = std::max<uint64_t>(fp::mono_ns(), link_since + 1000000000ull);   // one attempt a second
            }
        }
        if (i_ctrl >= 0 && (pfds[size_t(i_ctrl)].revents & (POLLIN | POLLERR | POLLHUP))) {
            // Everything TLS has now (a wake-up can carry several records).
            ssize_t n;
            bool got = false;
            while ((n = g_ctrl.read(buf, sizeof buf)) > 0) { rd.feed(buf, size_t(n)); got = true; }
            if (got) last_rx = fp::mono_ns();
            if (!got && n != -2) {
                std::string why = n == 0 ? "connection closed by the host" : "connection lost";
                if (!lose(why, "The connection to the workstation was lost.", 0)) break;
            } else {
                std::string line;
                while (link == Link::live || link == Link::handshake) {
                    if (!rd.next(line)) break;
                    fp::Msg m = fp::parse_msg(line);
                    if (m.type == "PONG") {
                        // The offset from the fastest exchange of the last second (common/farpoint_offset.h).
                        std::lock_guard<std::mutex> l(g_ctrl.m);
                        g_ctrl.clock.add(m.num("t"), m.num("h"), int64_t(fp::mono_ns()));
                        if (g_ctrl.clock.have()) {
                            g_ctrl.offset_ns = g_ctrl.clock.offset_ns();
                            g_ctrl.rtt_ns = g_ctrl.clock.rtt_ns();
                            g_ctrl.have_offset = true;
                        }
                    } else if (m.type == "POWER" && link == Link::live) {
                        Stream* s = nullptr;
                        for (auto& sp : g_streams) if (sp->id == int(m.num("stream", -1))) s = sp.get();
                        if (s && s->out) {
                            s->out->host_on = m.num("on", 1) != 0;
                            if (s->out == g_pk.out && g_pk.forced_on && !s->out->host_on) continue;   // stays on while the sidebar is open
                            if (s->out == g_pk.out && s->out->host_on) g_pk.forced_on = false;
                            set_power(*s->out, m.num("on", 1) != 0);
                            if (m.num("on", 1)) request_key(*s, "power_on");
                        }
                    } else if (m.type == "MIC" && m.kv.count("port")) {   // the host has a virtual microphone
                        sockaddr_in peer{};
                        socklen_t pl = sizeof peer;
                        getpeername(g_ctrl.fd, reinterpret_cast<sockaddr*>(&peer), &pl);
                        mic_dest = peer;
                        mic_dest.sin_port = htons(uint16_t(m.num("port")));
                        if (!g_ctrl.mic_key(mic_key)) mic_key = fp::MediaKey{};
                        logf("{\"event\":\"mic\",\"host_port\":%lld,\"key\":%s}", m.num("port"), mic_key.on ? "true" : "false");
                    } else if (m.type == "MIC" && m.kv.count("on")) {     // an app there records (1) or stopped (0)
                        if (m.num("on") && !mic && mic_key.on && mic_dest.sin_port) {
                            auto cipher = std::make_shared<fp::MediaCipher>();
                            cipher->set_key(mic_key, true);
                            sockaddr_in dest = mic_dest;
                            auto in = std::make_unique<fp::MicIn>();
                            std::string why, rt = std::getenv("FARPOINT_AUDIO_RUNTIME") ? std::getenv("FARPOINT_AUDIO_RUNTIME")
                                                                                       : fp::seat_user_runtime_dir();
                            // From the UDP socket the video arrives on: the host's firewall sees replies.
                            bool ok = !rt.empty() && in->start(rt, [cipher, dest, udp, &mic_sent, &mic_send_errors](
                                                                           const uint8_t* opus, size_t len, uint32_t seq) {
                                uint8_t pkt[fp::MAX_DATAGRAM];
                                fp::AudioHeader h{};
                                h.magic = fp::MIC_MAGIC;
                                h.version = uint8_t(fp::PROTO_VERSION);
                                h.channels = uint8_t(fp::MIC_CHANNELS);
                                h.samples = uint16_t(fp::MIC_FRAME);
                                h.seq = seq;
                                h.flags = fp::AF_ENCRYPTED;
                                h.host_ts_ns = fp::mono_ns();
                                if (sizeof h + len + fp::MEDIA_TAG > sizeof pkt) return;
                                std::memcpy(pkt, &h, sizeof h);
                                std::memcpy(pkt + sizeof h, opus, len);
                                uint8_t tail[8];
                                fp::mic_nonce_tail(seq, tail);
                                if (!cipher->seal(tail, pkt, sizeof h, pkt + sizeof h, len)) return;
                                if (sendto(udp, pkt, sizeof h + len + fp::MEDIA_TAG, 0, reinterpret_cast<const sockaddr*>(&dest),
                                           sizeof dest) < 0) mic_send_errors++;
                                else mic_sent++;
                            }, &why);
                            if (ok) {
                                mic = std::move(in);
                                logf("{\"event\":\"mic\",\"capturing\":true}");
                            } else {
                                logf("{\"event\":\"warning\",\"what\":\"microphone: %s\"}", rt.empty() ? "no desktop user" : why.c_str());
                            }
                        } else if (!m.num("on")) {
                            mic_stop();
                        }
                    } else if (m.type == "CAM") {   // an application on the workstation uses the camera (1) or stopped (0)
                        if (m.num("on") && !cam_device.empty()) {
                            cam.start(cam_device, unsigned(m.num("w", 1280)), unsigned(m.num("h", 720)), unsigned(m.num("fps", 30)),
                                      reconnect_for_device, [](const std::string& j) { logf("%s", j.c_str()); });
                        } else {
                            cam.stop();
                        }
                    } else if (m.type == "LED") {
                        set_led(int(m.num("code", -1)), int(m.num("value", 0)));
                    } else if (m.type == "WELCOME") {
                        incoming_media = fp::MediaKey{};
                        if (m.get("media") == "aes128gcm" && !g_ctrl.media_key(incoming_media))
                            logf("{\"event\":\"warning\",\"what\":\"media key export failed\"}");
                        if (!g_plain_media && !incoming_media.on)
                            logf("{\"event\":\"warning\",\"what\":\"video and audio are not encrypted (host: media=%s)\"}",
                                 m.get("media", "none").c_str());
                        logf("{\"event\":\"welcome\",\"session\":\"%s\",\"media\":\"%s\"}", m.get("session").c_str(),
                             incoming_media.on ? "aes128gcm" : "plain");
                    } else if (m.type == "STREAM" && link == Link::handshake) {
                        auto s = std::make_unique<Stream>();
                        s->id = int(m.num("id"));
                        s->monitor = int(m.num("monitor"));
                        s->w = unsigned(m.num("w"));
                        s->h = unsigned(m.num("h"));
                        if (kms && s->monitor >= 0 && s->monitor < int(g_disp.outs.size()))
                            s->out = g_disp.outs[size_t(s->monitor)].get();
                        logf("{\"event\":\"stream\",\"stream\":%d,\"monitor\":%d,\"source\":\"%ux%u@%.3f\",\"host_output\":%lld}",
                             s->id, s->monitor, s->w, s->h, double(m.num("mhz")) / 1000, m.num("output"));
                        incoming.push_back(std::move(s));
                    } else if (m.type == "AUDIO" && link == Link::handshake && g_want_audio && kms) {
                        // Play through the desktop user's PipeWire (on Farstation: the MATE user's, which keeps
                        // the speaker while this session holds its own VT).
                        fp::AudioOut::Config ac;
                        const char* rt = std::getenv("FARPOINT_AUDIO_RUNTIME");
                        ac.runtime_dir = rt && *rt ? rt : fp::seat_user_runtime_dir();
                        ac.sink_latency_ms = double(m.num("sink_latency_us", 5333)) / 1000.0;
                        ac.extra_offset_ms = g_audio_offset_ms;
                        auto a = std::make_unique<fp::AudioOut>();
                        std::string why;
                        if (ac.runtime_dir.empty() ||
                            !a->start(ac, [] { return int64_t(g_ctrl.offset_ns); }, [] { return g_video_delay_ms.load(); }, &why)) {
                            logf("{\"event\":\"warning\",\"what\":\"no audio: %s\"}",
                                 ac.runtime_dir.empty() ? "no desktop user on seat0" : why.c_str());
                        } else {
                            incoming_audio = std::move(a);
                            logf("{\"event\":\"audio\",\"codec\":\"%s\",\"pipewire\":\"%s\",\"sink_latency_ms\":%.2f,"
                                 "\"offset_ms\":%.1f}", m.get("codec").c_str(), ac.runtime_dir.c_str(), ac.sink_latency_ms,
                                 ac.extra_offset_ms);
                        }
                    } else if (m.type == "GO" && link == Link::handshake) {
                        go_live();
                        last_stats = fp::mono_ns();
                    } else if (m.type == "BYE") {
                        std::string r = m.get("reason");
                        // The host restarting, or (reconnecting) not ready for us yet: keep trying.
                        bool retry = r == "host_stopping" ||
                                     ((ever_live || waking) && link == Link::handshake && (r == "busy" || r == "no-driver" || r == "no-encoder"));
                        if (retry) {
                            std::string what = r == "host_stopping" ? "The workstation's Farpoint service stopped."
                                             : r == "busy"          ? "The workstation is serving another client."
                                                                    : "The workstation is not ready yet.";
                            lose("host: " + r, what, 1000000000ull);
                        } else {
                            logf("{\"event\":\"bye\",\"reason\":\"%s\"}", r.c_str());
                            if (!ever_live) rc = 1;
                            g_stop = true;
                            break;
                        }
                    }
                }
            }
        }
        if (pfds[0].revents & POLLIN) {
            uint64_t v;
            if (read(g_disp.wake, &v, sizeof v) < 0) {}
        }
        if (i_drm >= 0 && (pfds[size_t(i_drm)].revents & POLLIN)) drmHandleEvent(g_disp.fd, &ev);
        if (i_vt >= 0 && (pfds[size_t(i_vt)].revents & POLLIN)) {
            signalfd_siginfo si;
            if (read(g_vt.sigfd, &si, sizeof si) == sizeof si) {
                if (si.ssi_signo == SIGUSR1) {          // leaving our VT
                    g_panel.set_open(false);
                    g_pk.shown = false;                 // the overlay goes with the CRTC; set again on return
                    set_grab(false);
                    g_disp.master = false;
                    drmDropMaster(g_disp.fd);
                    ioctl(g_vt.fd, VT_RELDISP, 1);
                    logf("{\"event\":\"vt_leave\"}");
                } else {                               // back on our VT
                    ioctl(g_vt.fd, VT_RELDISP, VT_ACKACQ);
                    if (drmSetMaster(g_disp.fd) == 0) {
                        g_disp.master = true;
                        for (auto& o : g_disp.outs) { std::lock_guard<std::mutex> l(o->m); o->pending = -1; }
                        modeset_all();
                    }
                    set_grab(true);
                    for (auto& s : g_streams) request_key(*s, "vt_return");
                    logf("{\"event\":\"vt_enter\"}");
                }
            }
        }
        if (kms && !g_disp.notice) present_pending();
    }
    g_stop = true;
    g_ctrl.send("RELEASE_ALL reason=client_exit");
    g_ctrl.bye("client_exit");
    teardown();
    g_panel.stop();
    if (conn_fd >= 0) close(conn_fd);
    ut.join();
    if (st.joinable()) st.join();
    if (it.joinable()) it.join();
    if (kms) drmDropMaster(g_disp.fd);
    vt_restore();
    logf("{\"event\":\"exit\"}");
    return rc;
}
