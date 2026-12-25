// Farstation controls during a session: a sidebar the client draws on a KMS overlay plane of one monitor,
// over the live video. Ctrl+Alt+Shift+Space opens and closes it (Esc closes it); while it is open the
// keyboard and mouse work the sidebar instead of the workstation.
//
// The sidebar's sound, Bluetooth and power controls come from Farstation's firmware helper,
// /usr/local/sbin/farstation-control (Farstation repository, docs/farpoint-contract.md "Session
// controls"), run on a worker thread. On firmware without it, only the session controls show.
//
// Threads: the input thread calls key/motion/wheel; the main thread calls tick/render and owns KMS;
// the worker thread runs the helper. One mutex guards the model.
#pragma once

#include <ft2build.h>
#include FT_FREETYPE_H

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace fp {

inline uint64_t panel_now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

// ---------------------------------------------------------------- canvas (premultiplied ARGB)

struct Canvas {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
    void resize(int nw, int nh) { w = nw; h = nh; px.assign(size_t(w) * size_t(h), 0); }

    static uint32_t argb(uint32_t rgb, unsigned a) {   // premultiplied
        unsigned r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
        return a << 24 | (r * a / 255) << 16 | (g * a / 255) << 8 | (b * a / 255);
    }
    void blend(int x, int y, uint32_t rgb, unsigned a) {   // a: coverage 0..255
        if (x < 0 || y < 0 || x >= w || y >= h || !a) return;
        uint32_t& d = px[size_t(y) * size_t(w) + size_t(x)];
        if (a >= 255) { d = 0xff000000u | (rgb & 0xffffff); return; }
        unsigned ia = 255 - a;
        auto ch = [&](int sh) {
            unsigned s = ((rgb >> sh) & 255) * a / 255, dv = (d >> sh) & 255;
            return (s + dv * ia / 255) << sh;
        };
        unsigned da = d >> 24;
        d = (a + da * ia / 255) << 24 | ch(16) | ch(8) | ch(0);
    }
    void fill(int x0, int y0, int rw, int rh, uint32_t rgb, unsigned a = 255) {
        int x1 = std::min(w, x0 + rw), y1 = std::min(h, y0 + rh);
        for (int y = std::max(0, y0); y < y1; ++y)
            for (int x = std::max(0, x0); x < x1; ++x) blend(x, y, rgb, a);
    }
    void set(int x0, int y0, int rw, int rh, uint32_t premul) {   // replace, no blending
        int x1 = std::min(w, x0 + rw), y1 = std::min(h, y0 + rh);
        for (int y = std::max(0, y0); y < y1; ++y)
            std::fill(px.begin() + y * w + std::max(0, x0), px.begin() + y * w + x1, premul);
    }
    // Anti-aliased rounded rectangle (radius r), filled.
    void round_rect(double x0, double y0, double rw, double rh, double r, uint32_t rgb, unsigned a = 255) {
        r = std::min({r, rw / 2, rh / 2});
        for (int y = int(std::floor(y0)); y < int(std::ceil(y0 + rh)); ++y)
            for (int x = int(std::floor(x0)); x < int(std::ceil(x0 + rw)); ++x) {
                double px_ = x + 0.5, py = y + 0.5;
                double cx = std::clamp(px_, x0 + r, x0 + rw - r), cy = std::clamp(py, y0 + r, y0 + rh - r);
                double d = std::hypot(px_ - cx, py - cy) - r;           // signed distance to the edge
                double edge = std::min({px_ - x0, x0 + rw - px_, py - y0, y0 + rh - py});
                double cov = std::clamp(0.5 - d, 0.0, 1.0) * std::clamp(edge + 0.5, 0.0, 1.0);
                if (cov > 0) blend(x, y, rgb, unsigned(cov * a + 0.5));
            }
    }
    void circle(double cx, double cy, double r, uint32_t rgb, unsigned a = 255) { round_rect(cx - r, cy - r, 2 * r, 2 * r, r, rgb, a); }
    void ring(double cx, double cy, double r, double t, uint32_t rgb) {
        for (int y = int(cy - r - 1); y <= int(cy + r + 1); ++y)
            for (int x = int(cx - r - 1); x <= int(cx + r + 1); ++x) {
                double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
                double cov = std::clamp(0.5 - (d - r), 0.0, 1.0) * std::clamp(0.5 + (d - (r - t)), 0.0, 1.0);
                if (cov > 0) blend(x, y, rgb, unsigned(cov * 255 + 0.5));
            }
    }
    // Anti-aliased stroke with round caps, t thick.
    void line(double x0, double y0, double x1, double y1, double t, uint32_t rgb) {
        double r = t / 2, dx = x1 - x0, dy = y1 - y0, len2 = std::max(1e-9, dx * dx + dy * dy);
        for (int y = int(std::floor(std::min(y0, y1) - r - 1)); y <= int(std::ceil(std::max(y0, y1) + r + 1)); ++y)
            for (int x = int(std::floor(std::min(x0, x1) - r - 1)); x <= int(std::ceil(std::max(x0, x1) + r + 1)); ++x) {
                double px_ = x + 0.5, py = y + 0.5;
                double k = std::clamp(((px_ - x0) * dx + (py - y0) * dy) / len2, 0.0, 1.0);
                double d = std::hypot(px_ - (x0 + k * dx), py - (y0 + k * dy)) - r;
                double cov = std::clamp(0.5 - d, 0.0, 1.0);
                if (cov > 0) blend(x, y, rgb, unsigned(cov * 255 + 0.5));
            }
    }
    // Anti-aliased filled triangle.
    void triangle(double ax, double ay, double bx, double by, double cx, double cy, uint32_t rgb) {
        double area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
        if (std::abs(area) < 1e-9) return;
        double sgn = area > 0 ? 1 : -1;
        auto edge = [&](double x0, double y0, double x1, double y1, double px_, double py) {   // inside > 0, in pixels
            double ex = x1 - x0, ey = y1 - y0;
            return sgn * (ex * (py - y0) - ey * (px_ - x0)) / std::hypot(ex, ey);
        };
        for (int y = int(std::floor(std::min({ay, by, cy}))) - 1; y <= int(std::ceil(std::max({ay, by, cy}))) + 1; ++y)
            for (int x = int(std::floor(std::min({ax, bx, cx}))) - 1; x <= int(std::ceil(std::max({ax, bx, cx}))) + 1; ++x) {
                double px_ = x + 0.5, py = y + 0.5;
                double d = std::min({edge(ax, ay, bx, by, px_, py), edge(bx, by, cx, cy, px_, py), edge(cx, cy, ax, ay, px_, py)});
                double cov = std::clamp(d + 0.5, 0.0, 1.0);
                if (cov > 0) blend(x, y, rgb, unsigned(cov * 255 + 0.5));
            }
    }
    // A ring stroke from angle a0 to a1 (radians, clockwise on screen from 3 o'clock), round caps.
    void arc(double cx, double cy, double r, double t, double a0, double a1, uint32_t rgb) {
        const double tau = 6.283185307179586;
        double span = std::fmod(std::fmod(a1 - a0, tau) + tau, tau);
        for (int y = int(cy - r - t); y <= int(cy + r + t); ++y)
            for (int x = int(cx - r - t); x <= int(cx + r + t); ++x) {
                double px_ = x + 0.5 - cx, py = y + 0.5 - cy;
                double a = std::fmod(std::fmod(std::atan2(py, px_) - a0, tau) + tau, tau);
                double d;
                if (a <= span) d = std::abs(std::hypot(px_, py) - r) - t / 2;
                else d = std::min(std::hypot(px_ - r * std::cos(a0), py - r * std::sin(a0)),
                                  std::hypot(px_ - r * std::cos(a0 + span), py - r * std::sin(a0 + span))) - t / 2;
                double cov = std::clamp(0.5 - d, 0.0, 1.0);
                if (cov > 0) blend(x, y, rgb, unsigned(cov * 255 + 0.5));
            }
    }
};

// ---------------------------------------------------------------- text (FreeType)

inline std::vector<uint32_t> utf8_decode(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
        if (n < 0 || i + size_t(n) >= s.size() + (n ? 0 : 1)) { out.push_back('?'); ++i; continue; }
        if (n) cp = c & (0x3f >> n);
        for (int k = 1; k <= n; ++k) cp = cp << 6 | (static_cast<unsigned char>(s[i + size_t(k)]) & 0x3f);
        out.push_back(cp);
        i += size_t(n) + 1;
    }
    return out;
}

class Font {
public:
    ~Font() {
        for (FT_Face f : faces_) if (f) FT_Done_Face(f);
        if (lib_) FT_Done_FreeType(lib_);
    }
    // Regular and bold faces; false if neither loads (then the sidebar is unavailable).
    bool load(const std::vector<std::string>& regular, const std::vector<std::string>& bold, std::string* why) {
        if (FT_Init_FreeType(&lib_)) { *why = "FreeType init failed"; return false; }
        auto open = [&](const std::vector<std::string>& paths) -> FT_Face {
            for (auto& p : paths) {
                FT_Face f = nullptr;
                if (!FT_New_Face(lib_, p.c_str(), 0, &f)) return f;
            }
            return nullptr;
        };
        faces_[0] = open(regular);
        faces_[1] = open(bold);
        if (!faces_[1]) faces_[1] = faces_[0] ? open(regular) : nullptr;
        if (!faces_[0]) { *why = "no font (DejaVu Sans) found"; return false; }
        return true;
    }
    int width(const std::string& s, int px, bool bold = false) {
        int x = 0;
        for (uint32_t cp : utf8_decode(s)) x += glyph(cp, px, bold).advance;
        return x;
    }
    // Draws with its baseline at y. Returns the end x.
    int draw(Canvas& c, int x, int y, const std::string& s, int px, uint32_t rgb, bool bold = false) {
        for (uint32_t cp : utf8_decode(s)) {
            const G& g = glyph(cp, px, bold);
            for (int r = 0; r < g.h; ++r)
                for (int k = 0; k < g.w; ++k) {
                    unsigned a = g.bits[size_t(r * g.w + k)];
                    if (a) c.blend(x + g.left + k, y - g.top + r, rgb, a);
                }
            x += g.advance;
        }
        return x;
    }
    // Shortens s with an ellipsis to fit max_w.
    std::string fit(const std::string& s, int px, int max_w, bool bold = false) {
        if (width(s, px, bold) <= max_w) return s;
        std::vector<uint32_t> cps = utf8_decode(s);
        int ell = glyph(0x2026, px, bold).advance, x = 0;
        size_t n = 0;
        for (; n < cps.size(); ++n) {
            int a = glyph(cps[n], px, bold).advance;
            if (x + a + ell > max_w) break;
            x += a;
        }
        std::string out;
        for (size_t i = 0; i < n; ++i) out += encode(cps[i]);
        return out + "\xe2\x80\xa6";
    }
    int ascent(int px) { return int(std::lround(px * 0.76)); }

private:
    struct G { int w = 0, h = 0, left = 0, top = 0, advance = 0; std::vector<uint8_t> bits; };
    static std::string encode(uint32_t cp) {
        std::string o;
        if (cp < 0x80) o += char(cp);
        else if (cp < 0x800) { o += char(0xc0 | cp >> 6); o += char(0x80 | (cp & 0x3f)); }
        else if (cp < 0x10000) { o += char(0xe0 | cp >> 12); o += char(0x80 | ((cp >> 6) & 0x3f)); o += char(0x80 | (cp & 0x3f)); }
        else { o += char(0xf0 | cp >> 18); o += char(0x80 | ((cp >> 12) & 0x3f)); o += char(0x80 | ((cp >> 6) & 0x3f)); o += char(0x80 | (cp & 0x3f)); }
        return o;
    }
    const G& glyph(uint32_t cp, int px, bool bold) {
        uint64_t key = uint64_t(cp) << 16 | uint64_t(px & 0x7fff) << 1 | (bold ? 1 : 0);
        auto it = cache_.find(key);
        if (it != cache_.end()) return it->second;
        G g;
        FT_Face f = faces_[bold ? 1 : 0];
        if (f && !FT_Set_Pixel_Sizes(f, 0, FT_UInt(px)) &&
            !FT_Load_Char(f, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)) {
            FT_GlyphSlot s = f->glyph;
            g.w = int(s->bitmap.width);
            g.h = int(s->bitmap.rows);
            g.left = s->bitmap_left;
            g.top = s->bitmap_top;
            g.advance = int((s->advance.x + 32) >> 6);
            g.bits.resize(size_t(g.w) * size_t(g.h));
            for (int r = 0; r < g.h; ++r)
                std::memcpy(g.bits.data() + size_t(r * g.w), s->bitmap.buffer + r * s->bitmap.pitch, size_t(g.w));
        }
        return cache_.emplace(key, std::move(g)).first->second;
    }
    FT_Library lib_ = nullptr;
    FT_Face faces_[2] = {nullptr, nullptr};
    std::map<uint64_t, G> cache_;
};

// ---------------------------------------------------------------- the helper

// Runs argv (no shell), returns its exit status (-1: could not run or timed out) with stdout and stderr.
inline int run_tool(const std::vector<std::string>& argv, std::string* out, std::string* err, int timeout_ms) {
    int po[2], pe[2];
    if (pipe2(po, O_CLOEXEC)) return -1;
    if (pipe2(pe, O_CLOEXEC)) { close(po[0]); close(po[1]); return -1; }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, po[1], 1);
    posix_spawn_file_actions_adddup2(&fa, pe[1], 2);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t none, def;
    sigemptyset(&none);
    sigemptyset(&def);
    sigaddset(&def, SIGPIPE);
    posix_spawnattr_setsigmask(&at, &none);       // the client blocks the VT signals
    posix_spawnattr_setsigdefault(&at, &def);     // and ignores SIGPIPE
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    std::vector<char*> args;
    for (auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    pid_t pid = -1;
    int rc = posix_spawn(&pid, args[0], &fa, &at, args.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(po[1]);
    close(pe[1]);
    if (rc) { close(po[0]); close(pe[0]); return -1; }
    uint64_t deadline = panel_now_ns() + uint64_t(timeout_ms) * 1000000ull;
    bool open_o = true, open_e = true, timed_out = false;
    char buf[4096];
    while (open_o || open_e) {
        uint64_t now = panel_now_ns();
        if (now >= deadline) { timed_out = true; break; }
        pollfd p[2] = {{open_o ? po[0] : -1, POLLIN, 0}, {open_e ? pe[0] : -1, POLLIN, 0}};
        if (poll(p, 2, int((deadline - now) / 1000000ull) + 1) < 0 && errno != EINTR) break;
        for (int i = 0; i < 2; ++i) {
            if (!(p[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t n = read(i ? pe[0] : po[0], buf, sizeof buf);
            if (n <= 0) (i ? open_e : open_o) = false;
            else (i ? err : out)->append(buf, size_t(n));
        }
    }
    close(po[0]);
    close(pe[0]);
    if (timed_out) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (timed_out) { *err = "timed out"; return -1; }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

// ---------------------------------------------------------------- the sidebar

class Panel {
public:
    struct AudioNode { int id = 0; bool is_default = false, muted = false; int volume = 100; std::string label; };
    struct BtDevice { std::string mac, label; bool connected = false; };

    // Callbacks, set before start(). wake: ask the main thread for tick/render. disconnect: end the session.
    std::function<void()> wake, disconnect;
    std::function<void(const std::string&)> log;   // one JSON object

    ~Panel() { stop(); }

    void start(const std::string& helper) {
        helper_ = helper;
        struct stat st{};
        have_helper_ = !helper_.empty() && stat(helper_.c_str(), &st) == 0 && (st.st_mode & S_IXUSR);
        worker_ = std::thread([this] { work(); });
    }
    void stop() {
        {
            std::lock_guard<std::mutex> l(m_);
            quit_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    bool is_open() const { return open_; }
    void set_open(bool on) {
        {
            std::lock_guard<std::mutex> l(m_);
            if (open_ == on) return;
            open_ = on;
            confirm_.clear();
            dragging_ = false;
            if (on) {
                focus_ = -1;
                scroll_ = 0;
                pointer_ = {double(w_) * 0.5, double(h_) * 0.35};
                want_refresh_ = true;
            }
        }
        if (on) cv_.notify_all();
        dirty();
    }
    void toggle() { set_open(!open_); }

    // The session line: workstation name and link state ("running", "reconnecting", "waking").
    void set_session(const std::string& host, const std::string& state) {
        std::lock_guard<std::mutex> l(m_);
        if (host_ == host && link_ == state) return;
        host_ = host;
        link_ = state;
        dirty_locked();
    }
    void set_stats(double latency_ms, double fps, double mbps) {
        std::lock_guard<std::mutex> l(m_);
        latency_ = latency_ms; fps_ = fps; mbps_ = mbps;
        if (open_) dirty_locked();
    }

    // Size in pixels of the sidebar on its monitor; scale from the monitor's height.
    void layout(int w, int h, double scale) {
        std::lock_guard<std::mutex> l(m_);
        w_ = w; h_ = h; s_ = scale;
    }
    static int width_for(int monitor_h) { return int(std::lround(392.0 * monitor_h / 1080.0)); }

    // ---- input (input thread). Codes are evdev's.
    void key(int code, int value) {
        if (value == 2 && code != KEY_UP && code != KEY_DOWN && code != KEY_LEFT && code != KEY_RIGHT &&
            code != KEY_VOLUMEUP && code != KEY_VOLUMEDOWN) return;
        std::unique_lock<std::mutex> l(m_);
        if (!open_) return;
        if (code == BTN_LEFT) {
            if (value == 1) press_at(pointer_.x, pointer_.y);
            else dragging_ = false;
            dirty_locked();
            return;
        }
        if (!value) return;
        switch (code) {
        case KEY_ESC: l.unlock(); set_open(false); return;
        case KEY_UP: case KEY_K: move_focus(-1); break;
        case KEY_DOWN: case KEY_J: case KEY_TAB: move_focus(+1); break;
        case KEY_LEFT: adjust_focus(-5); break;
        case KEY_RIGHT: adjust_focus(+5); break;
        case KEY_HOME: focus_ = -1; move_focus(+1); break;
        case KEY_ENTER: case KEY_KPENTER: case KEY_SPACE: activate_focus(); break;
        case KEY_VOLUMEUP: case KEY_VOLUMEDOWN: {
            if (AudioNode* n = default_node(outputs_)) set_volume(*n, n->volume + (code == KEY_VOLUMEUP ? 5 : -5));
            break;
        }
        case KEY_MUTE: if (AudioNode* n = default_node(outputs_)) set_mute(*n, !n->muted); break;
        default: return;
        }
        dirty_locked();
    }
    void motion(int dx, int dy) {
        std::lock_guard<std::mutex> l(m_);
        if (!open_) return;
        pointer_.x = std::clamp(pointer_.x + dx, 0.0, double(w_ - 1));
        pointer_.y = std::clamp(pointer_.y + dy, 0.0, double(h_ - 1));
        if (dragging_) drag_to(pointer_.x);
        else hover(pointer_.x, pointer_.y);
        dirty_locked();
    }
    void wheel(int v) {
        std::lock_guard<std::mutex> l(m_);
        if (!open_ || !v) return;
        int i = row_at(pointer_.x, pointer_.y);
        if (i >= 0 && rows_[size_t(i)].kind == Row::slider) {
            focus_ = i;
            adjust_focus(v * 5);
        } else {
            scroll_ = std::clamp(scroll_ - v * int(std::lround(48 * s_)), 0, std::max(0, content_h_ - h_));
        }
        dirty_locked();
    }

    // ---- main thread
    // Timers (a confirmation or a message running out). Returns true if the sidebar needs drawing.
    bool take_dirty() {
        std::lock_guard<std::mutex> l(m_);
        uint64_t now = panel_now_ns();
        if (!confirm_.empty() && now > confirm_until_) { confirm_.clear(); dirty_ = true; }
        if (!toast_.empty() && now > toast_until_) { toast_.clear(); dirty_ = true; }
        bool d = dirty_;
        dirty_ = false;
        return d;
    }
    void render(Canvas& c, Font& f) {
        std::lock_guard<std::mutex> l(m_);
        build_rows(f);
        draw(c, f);
    }

private:
    struct Row {
        enum Kind { title, info, section, sub, radio, slider, toggle, device, button, note, icon } kind = note;
        int y = 0, h = 0;                 // content coordinates (before scrolling); screen ones if pinned
        int x = 0, w = 0;                 // icons only: their slot in the row (w 0: the full width)
        bool pinned = false;              // the icon bar above the footer, which never scrolls
        std::string text, detail, pill;   // label, second line or value, button text
        bool on = false, enabled = true, danger = false;
        int value = 0;
        std::string action, target;       // what activating it does, and to what
        bool focusable() const { return enabled && (kind == radio || kind == slider || kind == toggle || kind == device || kind == button || kind == icon); }
    };
    struct Pt { double x = 0, y = 0; };
    static Row mk(Row::Kind k, const std::string& text, const std::string& detail = "") {
        Row r;
        r.kind = k; r.text = text; r.detail = detail;
        return r;
    }

    void dirty_locked() {
        dirty_ = true;
        if (wake) wake();
    }
    void dirty() {
        { std::lock_guard<std::mutex> l(m_); dirty_ = true; }
        if (wake) wake();
    }
    int u(double v) const { return int(std::lround(v * s_)); }

    static AudioNode* default_node(std::vector<AudioNode>& v) {
        for (auto& n : v) if (n.is_default) return &n;
        return nullptr;
    }

    // ---- model -> rows
    void build_rows(Font& f) {
        int focus_key_y = focus_ >= 0 && focus_ < int(rows_.size()) ? rows_[size_t(focus_)].y : -1;
        std::string focus_action = focus_ >= 0 && focus_ < int(rows_.size()) ? rows_[size_t(focus_)].action + rows_[size_t(focus_)].target : "";
        rows_.clear();
        int y = u(20);
        auto add = [&](Row r, int h) { r.y = y; r.h = h; y += h; rows_.push_back(std::move(r)); };
        add(mk(Row::title, "Farstation"), u(40));
        std::string state = link_ == "running" ? "Connected" : link_ == "reconnecting" ? "Reconnecting\xe2\x80\xa6"
                          : link_ == "waking" ? "Waking the workstation\xe2\x80\xa6" : "Connecting\xe2\x80\xa6";
        std::string detail = state;
        if (link_ == "running" && fps_ > 0) {
            char b[96];
            std::snprintf(b, sizeof b, "%.0f ms \xc2\xb7 %.0f fps \xc2\xb7 %.0f Mb/s", latency_, fps_, mbps_);
            detail = b;
        }
        add(mk(Row::info, host_.empty() ? "Workstation" : host_, detail), u(50));

        if (!have_helper_) {
            y += u(14);
            add(mk(Row::note, "Sound and Bluetooth controls need newer Farstation firmware."), u(44));
        } else if (!loaded_) {
            y += u(14);
            add(mk(Row::note, "Loading\xe2\x80\xa6"), u(30));
        } else {
            y += u(10);
            add(mk(Row::section, "Sound"), u(34));
            add(mk(Row::sub, "Output"), u(26));
            for (auto& n : outputs_) {
                Row r = mk(Row::radio, n.label);
                r.on = n.is_default; r.action = "default"; r.target = std::to_string(n.id);
                add(r, u(36));
            }
            if (AudioNode* n = default_node(outputs_)) {
                Row r = mk(Row::slider, "Volume");
                r.value = n->volume; r.on = n->muted; r.action = "volume"; r.target = std::to_string(n->id);
                add(r, u(44));
                Row t = mk(Row::toggle, "Mute");
                t.on = n->muted; t.action = "mute"; t.target = std::to_string(n->id);
                add(t, u(36));
            }
            if (!inputs_.empty()) {
                y += u(6);
                add(mk(Row::sub, "Microphone"), u(26));
                for (auto& n : inputs_) {
                    Row r = mk(Row::radio, n.label);
                    r.on = n.is_default; r.action = "default"; r.target = std::to_string(n.id);
                    add(r, u(36));
                }
                if (AudioNode* n = default_node(inputs_)) {
                    Row t = mk(Row::toggle, "Mute microphone");
                    t.on = n->muted; t.action = "mute"; t.target = std::to_string(n->id);
                    add(t, u(36));
                }
            }
            y += u(14);
            add(mk(Row::section, "Bluetooth"), u(34));
            if (bt_.empty())
                add(mk(Row::note, "No paired devices. Pair one in Settings \xe2\x86\x92 Hardware \xe2\x86\x92 Bluetooth on the Farstation desktop."), u(62));
            for (auto& d : bt_) {
                Row r = mk(Row::device, d.label);
                bool busy = busy_.count(d.mac) > 0;
                r.detail = busy ? (d.connected ? "Disconnecting\xe2\x80\xa6" : "Connecting\xe2\x80\xa6")
                                : d.connected ? "Connected" : "Not connected";
                r.on = d.connected;
                r.pill = d.connected ? "Disconnect" : "Connect";
                r.enabled = !busy;
                r.action = d.connected ? "bt-disconnect" : "bt-connect";
                r.target = d.mac;
                add(r, u(50));
            }
        }
        // Session and power: icons in a bar above the footer, named in the footer when focused.
        {
            std::vector<Row> icons;
            Row d = mk(Row::icon, "Disconnect \xe2\x80\x94 back to the Farstation desktop");
            d.action = "disconnect";
            icons.push_back(d);
            if (have_helper_) {
                Row r = mk(Row::icon, confirm_ == "reboot" ? "Click again to restart" : "Restart Farstation");
                r.action = "reboot"; r.danger = confirm_ == "reboot";
                icons.push_back(r);
                Row p = mk(Row::icon, confirm_ == "poweroff" ? "Click again to power off" : "Power off Farstation");
                p.action = "poweroff"; p.danger = confirm_ == "poweroff";
                icons.push_back(p);
            }
            int slot = u(64), gap = u(20), n = int(icons.size());
            int x = (w_ - (n * slot + (n - 1) * gap)) / 2;
            for (Row& r : icons) {
                r.pinned = true;
                r.x = x; r.w = slot; r.y = h_ - footer_h() - bar_h() + (bar_h() - slot) / 2; r.h = slot;
                x += slot + gap;
                rows_.push_back(std::move(r));
            }
        }
        content_h_ = y + footer_h() + bar_h() + u(24);
        (void)f;
        // Keep the focus on the same item across rebuilds (status refreshes move rows around).
        if (!focus_action.empty()) {
            int best = -1;
            for (size_t i = 0; i < rows_.size(); ++i)
                if (rows_[i].focusable() && rows_[i].action + rows_[i].target == focus_action) { best = int(i); break; }
            if (best < 0)
                for (size_t i = 0; i < rows_.size(); ++i)
                    if (rows_[i].focusable() && rows_[i].y >= focus_key_y) { best = int(i); break; }
            focus_ = best;
        } else if (focus_ >= int(rows_.size())) {
            focus_ = -1;
        }
        scroll_ = std::clamp(scroll_, 0, std::max(0, content_h_ - h_));
    }

    int footer_h() const { return u(46); }
    int bar_h() const { return u(84); }
    // The row under the pointer: icons by their slot, the bar's gaps and the footer hit nothing.
    int row_at(double px, double py) const {
        if (py >= h_ - footer_h() - bar_h()) {
            for (size_t i = 0; i < rows_.size(); ++i) {
                const Row& r = rows_[i];
                if (r.pinned && px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h) return int(i);
            }
            return -1;
        }
        double cy = py + scroll_;
        for (size_t i = 0; i < rows_.size(); ++i)
            if (!rows_[i].pinned && cy >= rows_[i].y && cy < rows_[i].y + rows_[i].h) return int(i);
        return -1;
    }
    void hover(double px, double py) {
        int i = row_at(px, py);
        focus_ = i >= 0 && rows_[size_t(i)].focusable() ? i : -1;
    }
    void move_focus(int dir) {
        int n = int(rows_.size());
        for (int i = focus_ + dir; i >= 0 && i < n; i += dir)
            if (rows_[size_t(i)].focusable()) { focus_ = i; ensure_visible(); return; }
        if (focus_ < 0)
            for (int i = 0; i < n; ++i) if (rows_[size_t(i)].focusable()) { focus_ = i; ensure_visible(); return; }
    }
    void ensure_visible() {
        if (focus_ < 0) return;
        const Row& r = rows_[size_t(focus_)];
        if (r.pinned) return;
        if (r.y - scroll_ < u(10)) scroll_ = std::max(0, r.y - u(10));
        int bottom = h_ - footer_h() - bar_h() - u(14);
        if (r.y + r.h - scroll_ > bottom) scroll_ = std::min(std::max(0, content_h_ - h_), r.y + r.h - bottom);
    }
    // Slider geometry, shared by drawing and pointer handling.
    void slider_track(int& x0, int& x1) const { x0 = u(24); x1 = w_ - u(80); }
    void drag_to(double px) {
        if (focus_ < 0 || rows_[size_t(focus_)].kind != Row::slider) return;
        int x0, x1;
        slider_track(x0, x1);
        int v = int(std::lround(std::clamp((px - x0) / std::max(1, x1 - x0), 0.0, 1.0) * 100));
        if (AudioNode* n = find_node(rows_[size_t(focus_)].target)) set_volume(*n, v);
    }
    void press_at(double px, double py) {
        int i = row_at(px, py);
        if (i < 0 || !rows_[size_t(i)].focusable()) return;
        focus_ = i;
        if (rows_[size_t(i)].kind == Row::slider) { dragging_ = true; drag_to(px); return; }
        activate_focus();
    }
    AudioNode* find_node(const std::string& id) {
        for (auto* v : {&outputs_, &inputs_})
            for (auto& n : *v) if (std::to_string(n.id) == id) return &n;
        return nullptr;
    }
    void adjust_focus(int delta) {
        if (focus_ < 0) return;
        Row& r = rows_[size_t(focus_)];
        if (r.kind == Row::icon) {   // left/right walk the bar
            int j = focus_ + (delta > 0 ? 1 : -1);
            if (j >= 0 && j < int(rows_.size()) && rows_[size_t(j)].kind == Row::icon) focus_ = j;
        } else if (r.kind == Row::slider) {
            if (AudioNode* n = find_node(r.target)) set_volume(*n, n->volume + delta);
        } else if (r.kind == Row::toggle) {
            if (AudioNode* n = find_node(r.target)) if (n->muted != (delta > 0)) set_mute(*n, delta > 0);
        }
    }
    void activate_focus() {
        if (focus_ < 0) return;
        Row r = rows_[size_t(focus_)];
        if (r.action == "default") {
            AudioNode* n = find_node(r.target);
            if (!n) return;
            bool output = false;
            for (auto& o : outputs_) if (&o == n) output = true;
            for (auto& o : output ? outputs_ : inputs_) o.is_default = &o == n;   // shown at once
            queue({"default", r.target});
        } else if (r.action == "mute") {
            if (AudioNode* n = find_node(r.target)) set_mute(*n, !n->muted);
        } else if (r.action == "bt-connect" || r.action == "bt-disconnect") {
            busy_[r.target] = true;
            queue({r.action, r.target});
        } else if (r.action == "disconnect") {
            if (log) log("{\"event\":\"panel\",\"action\":\"disconnect\"}");
            if (disconnect) disconnect();
        } else if (r.action == "reboot" || r.action == "poweroff") {
            if (confirm_ != r.action) {   // a second click within 4 s does it
                confirm_ = r.action;
                confirm_until_ = panel_now_ns() + 4000000000ull;
            } else {
                confirm_.clear();
                toast(r.action == "reboot" ? "Restarting\xe2\x80\xa6" : "Powering off\xe2\x80\xa6", false);
                queue({r.action});
            }
        }
    }
    void set_volume(AudioNode& n, int v) {
        v = std::clamp(v, 0, 100);
        if (v == n.volume) return;
        n.volume = v;
        queue({"volume", std::to_string(n.id), std::to_string(v)});
    }
    void set_mute(AudioNode& n, bool on) {
        n.muted = on;
        queue({"mute", std::to_string(n.id), on ? "1" : "0"});
    }
    void toast(const std::string& text, bool error) {
        toast_ = text;
        toast_error_ = error;
        toast_until_ = panel_now_ns() + 5000000000ull;
    }

    // ---- worker: helper commands in order; a newer volume for the same node replaces a queued one.
    void queue(std::vector<std::string> cmd) {
        if (!have_helper_) return;
        if (cmd[0] == "volume")
            for (auto& q : queue_)
                if (q.size() == 3 && q[0] == "volume" && q[1] == cmd[1]) { q = cmd; cv_.notify_all(); return; }
        queue_.push_back(std::move(cmd));
        cv_.notify_all();
    }
    void work() {
        uint64_t last_status = 0;
        std::unique_lock<std::mutex> l(m_);
        while (!quit_) {
            uint64_t now = panel_now_ns();
            bool due = have_helper_ && open_ && (want_refresh_ || now - last_status > 3000000000ull);
            if (queue_.empty() && !due) {
                cv_.wait_for(l, std::chrono::milliseconds(500));
                continue;
            }
            std::vector<std::string> cmd;
            if (!queue_.empty()) { cmd = queue_.front(); queue_.pop_front(); }
            else { cmd = {"status"}; want_refresh_ = false; }
            l.unlock();
            std::string out, err;
            std::vector<std::string> argv = {helper_};
            argv.insert(argv.end(), cmd.begin(), cmd.end());
            int timeout = cmd[0].rfind("bt-", 0) == 0 ? 25000 : 8000;
            int rc = run_tool(argv, &out, &err, timeout);
            if (cmd[0] != "status" && cmd[0] != "volume" && log)
                log("{\"event\":\"panel\",\"action\":\"" + cmd[0] + "\",\"ok\":" + (rc == 0 ? "true" : "false") + "}");
            l.lock();
            if (cmd[0] == "status") {
                if (rc == 0) apply_status(out);
                last_status = panel_now_ns();
            } else {
                if (cmd.size() > 1) busy_.erase(cmd[1]);
                if (rc != 0) {
                    std::string e = err.substr(0, err.find('\n'));
                    if (cmd[0] == "bt-connect") toast("Couldn't connect: " + e, true);
                    else if (cmd[0] == "bt-disconnect") toast("Couldn't disconnect: " + e, true);
                    else toast(e.empty() ? "That didn't work" : e, true);
                }
                // After a change, read the real state back (unless more changes are queued).
                if (queue_.empty()) want_refresh_ = true;
            }
            if (open_) dirty_locked();
        }
    }
    void apply_status(const std::string& text) {
        std::vector<AudioNode> outs, ins;
        std::vector<BtDevice> bt;
        std::istringstream is(text);
        for (std::string line; std::getline(is, line);) {
            std::vector<std::string> f;
            size_t s = 0;
            while (true) {
                size_t t = line.find('\t', s);
                f.push_back(line.substr(s, t == std::string::npos ? std::string::npos : t - s));
                if (t == std::string::npos) break;
                s = t + 1;
            }
            if ((f[0] == "output" || f[0] == "input") && f.size() >= 6) {
                AudioNode n;
                n.id = std::atoi(f[1].c_str());
                n.is_default = f[2] == "1";
                n.volume = std::clamp(std::atoi(f[3].c_str()), 0, 100);
                n.muted = f[4] == "1";
                n.label = f[5];
                (f[0] == "output" ? outs : ins).push_back(n);
            } else if (f[0] == "bluetooth" && f.size() >= 4) {
                bt.push_back({f[1], f[3], f[2] == "1"});
            }
        }
        // A volume change still queued wins over what was read before it ran.
        for (auto& q : queue_)
            if (q[0] == "volume" || q[0] == "mute")
                for (auto* v : {&outs, &ins})
                    for (auto& n : *v)
                        if (std::to_string(n.id) == q[1]) {
                            if (q[0] == "volume") n.volume = std::atoi(q[2].c_str());
                            else n.muted = q[2] == "1";
                        }
        outputs_ = std::move(outs);
        inputs_ = std::move(ins);
        bt_ = std::move(bt);
        loaded_ = true;
    }

    // ---- drawing
    // Farstation's palette (its FarStation GTK theme and wallpaper): a plum surface, the lilac of its
    // window title bars for the header and selections, warm off-white text.
    static constexpr uint32_t kBg = 0x2b262d, kEdge = 0x4a424d, kHover = 0x3d3640, kText = 0xf4f1eb,
                              kDim = 0xaaa3ac, kAccent = 0xc9a5d0, kTrack = 0x4d4550, kDanger = 0xf08a80,
                              kOk = 0x8fd19e, kPill = 0x3d3640, kLilac = 0xa47dab, kLilacDeep = 0x8a6592,
                              kOnLilac = 0xffffff, kOnLilacDim = 0xf1e4f3;

    void wrap(Font& f, Canvas& c, int x, int y, int max_w, const std::string& text, int px, uint32_t col, int line_h) {
        std::istringstream is(text);
        std::string word, line;
        while (is >> word) {
            std::string t = line.empty() ? word : line + " " + word;
            if (f.width(t, px) > max_w && !line.empty()) {
                f.draw(c, x, y, line, px, col);
                y += line_h;
                line = word;
            } else {
                line = t;
            }
        }
        if (!line.empty()) f.draw(c, x, y, line, px, col);
    }

    void draw(Canvas& c, Font& f) {
        const int shadow = c.w - w_;   // the canvas is the sidebar plus a shadow strip on its left
        // Shadow: transparent to dark over the strip, then the sidebar.
        for (int x = 0; x < shadow; ++x) {
            double t = double(x + 1) / shadow;
            c.set(x, 0, 1, c.h, Canvas::argb(0, unsigned(110 * t * t)));
        }
        c.set(shadow, 0, w_, c.h, 0xff000000u | kBg);
        c.set(shadow, 0, std::max(1, u(1)), c.h, 0xff000000u | kEdge);
        const int X = shadow, pad = u(24), inner = w_ - 2 * pad;
        const int body = u(15), small = u(12.5), title_px = u(22);
        // Header: the title and workstation rows on Farstation's lilac, like its window title bars.
        int band = 0;
        for (const Row& r : rows_) if (r.kind == Row::info) { band = r.y + r.h + u(12) - scroll_; break; }
        for (int y = 0; y < std::min(band, h_); ++y) {
            double t = band > 1 ? double(y) / (band - 1) : 0;
            uint32_t col = 0;
            for (int sh = 0; sh <= 16; sh += 8) {   // kLilac at the top to kLilacDeep at the bottom
                unsigned a = (kLilac >> sh) & 255, b = (kLilacDeep >> sh) & 255;
                col |= uint32_t(std::lround(a + (double(b) - a) * t)) << sh;
            }
            c.set(X, y, w_, 1, 0xff000000u | col);
        }
        for (size_t i = 0; i < rows_.size(); ++i) {
            const Row& r = rows_[i];
            if (r.pinned) continue;
            int y = r.y - scroll_;
            if (y + r.h < 0 || y > h_) continue;
            bool focused = int(i) == focus_;
            if (focused && r.kind != Row::slider)
                c.round_rect(X + u(10), y + u(2), w_ - u(20), r.h - u(4), u(8), kHover);
            int mid = y + r.h / 2 + f.ascent(body) / 2 - u(1);
            switch (r.kind) {
            case Row::title:
                f.draw(c, X + pad, y + f.ascent(title_px) + u(6), r.text, title_px, kOnLilac, true);
                break;
            case Row::info:
                f.draw(c, X + pad, y + f.ascent(body) + u(4), f.fit(r.text, body, inner), body, kOnLilac, true);
                f.draw(c, X + pad, y + f.ascent(body) + u(26), f.fit(r.detail, small, inner), small, kOnLilacDim);
                break;
            case Row::section: {
                std::string up;
                for (char ch : r.text) up += char(std::toupper(static_cast<unsigned char>(ch)));
                f.draw(c, X + pad, y + r.h - u(10), up, small, kAccent, true);
                break;
            }
            case Row::sub:
                f.draw(c, X + pad, y + r.h - u(8), r.text, small, kDim);
                break;
            case Row::radio: {
                double cx = X + pad + u(8), cy = y + r.h / 2.0;
                if (r.on) { c.circle(cx, cy, u(8), kLilac); c.circle(cx, cy, u(3.2), kBg); }
                else c.ring(cx, cy, u(8), std::max(1.5, 1.6 * s_), kDim);
                f.draw(c, X + pad + u(26), mid, f.fit(r.text, body, inner - u(26)), body, r.on ? kText : 0xd5cfd2);
                break;
            }
            case Row::slider: {
                int x0, x1;
                slider_track(x0, x1);
                double ty = y + r.h / 2.0, t = r.value / 100.0;
                uint32_t col = r.on ? kDim : kLilac;
                c.round_rect(X + x0, ty - u(2.5), x1 - x0, u(5), u(2.5), kTrack);
                c.round_rect(X + x0, ty - u(2.5), (x1 - x0) * t, u(5), u(2.5), col);
                double kx = X + x0 + (x1 - x0) * t;
                if (focused) c.circle(kx, ty, u(14), col, 60);
                c.circle(kx, ty, u(8), focused ? 0xffffff : 0xe8e2ea);
                std::string pct = std::to_string(r.value) + "%";
                f.draw(c, X + w_ - pad - f.width(pct, body), int(ty) + f.ascent(body) / 2 - u(1), pct, body,
                       r.on ? kDim : kText);
                break;
            }
            case Row::toggle: {
                f.draw(c, X + pad, mid, r.text, body, kText);
                double tw = u(38), th = u(22), tx = X + w_ - pad - tw, ty = y + (r.h - th) / 2.0;
                c.round_rect(tx, ty, tw, th, th / 2, r.on ? kLilac : kTrack);
                c.circle(r.on ? tx + tw - th / 2 : tx + th / 2, ty + th / 2, th / 2 - u(3), 0xffffff);
                break;
            }
            case Row::device: {
                int pw = f.width(r.pill, small) + u(24), ph = u(26);
                int px = X + w_ - pad - pw, py = y + (r.h - ph) / 2;
                int tw = px - (X + pad) - u(10);
                f.draw(c, X + pad + u(16), y + f.ascent(body) + u(8), f.fit(r.text, body, tw - u(16)), body, kText);
                c.circle(X + pad + u(4), y + u(8) + f.ascent(body) / 2.0, u(4), r.on ? kOk : kTrack);
                f.draw(c, X + pad + u(16), y + f.ascent(body) + u(28), r.detail, small, r.on ? kOk : kDim);
                c.round_rect(px, py, pw, ph, ph / 2.0, r.enabled ? (focused ? kTrack : kPill) : kHover);
                f.draw(c, px + u(12), py + ph / 2 + f.ascent(small) / 2 - u(1), r.pill, small, r.enabled ? kText : kDim);
                break;
            }
            case Row::button: {
                uint32_t col = r.danger ? kDanger : kText;
                if (r.detail.empty()) {
                    f.draw(c, X + pad, mid, r.text, body, col);
                } else {
                    f.draw(c, X + pad, y + f.ascent(body) + u(8), r.text, body, col);
                    f.draw(c, X + pad, y + f.ascent(body) + u(28), r.detail, small, kDim);
                }
                break;
            }
            case Row::note:
                wrap(f, c, X + pad, y + f.ascent(small) + u(4), inner, r.text, small, kDim, u(19));
                break;
            case Row::icon:   // drawn with the bar below
                break;
            }
        }
        // The icon bar, over whatever scrolled beneath it.
        int fh = footer_h(), bar = h_ - fh - bar_h();
        c.set(X + std::max(1, u(1)), bar, w_ - std::max(1, u(1)), bar_h(), 0xff000000u | kBg);
        c.fill(X + pad, bar, inner, std::max(1, u(1)), kEdge);
        const Row* named = nullptr;   // the icon the footer names: one asking to confirm, else the focused one
        for (size_t i = 0; i < rows_.size(); ++i) {
            const Row& r = rows_[i];
            if (!r.pinned) continue;
            bool focused = int(i) == focus_;
            if (r.danger || (focused && !named)) named = &r;
            uint32_t bg = r.danger ? kDanger : focused ? kTrack : kPill;
            uint32_t fg = r.danger ? kBg : focused ? 0xffffff : kText;
            c.round_rect(X + r.x, r.y, r.w, r.h, u(16), bg);
            draw_icon(c, r.action, X + r.x + r.w / 2.0, r.y + r.h / 2.0, r.h * 0.22, std::max(1.6, 2.4 * s_), fg);
        }
        // Footer: the confirmation or latest message, else the focused icon, else how to leave.
        c.set(X + std::max(1, u(1)), h_ - fh, w_ - std::max(1, u(1)), fh, 0xff000000u | kBg);
        std::string hint = "Esc or Ctrl+Alt+Shift+Space closes";
        uint32_t hint_col = kDim;
        if (named && named->danger) { hint = named->text; hint_col = kDanger; }
        else if (!toast_.empty()) { hint = toast_; hint_col = toast_error_ ? kDanger : kText; }
        else if (named) { hint = named->text; hint_col = kText; }
        f.draw(c, X + pad, h_ - fh / 2 + f.ascent(small) / 2, f.fit(hint, small, inner), small, hint_col);
        draw_pointer(c, X + int(pointer_.x), int(pointer_.y));
    }

    // Line icons centred on (cx, cy), r about half their size, t the stroke.
    static void draw_icon(Canvas& c, const std::string& action, double cx, double cy, double r, double t, uint32_t col) {
        const double pi = 3.141592653589793;
        if (action == "disconnect") {        // leaving: an open box and an arrow out of it
            double bx = cx - r * 0.35;
            c.line(bx, cy - r, cx - r * 1.05, cy - r, t, col);
            c.line(cx - r * 1.05, cy - r, cx - r * 1.05, cy + r, t, col);
            c.line(cx - r * 1.05, cy + r, bx, cy + r, t, col);
            c.line(cx - r * 0.45, cy, cx + r * 1.1, cy, t, col);
            c.line(cx + r * 1.1, cy, cx + r * 0.6, cy - r * 0.5, t, col);
            c.line(cx + r * 1.1, cy, cx + r * 0.6, cy + r * 0.5, t, col);
        } else if (action == "reboot") {     // a circular arrow: a ring with a gap, a solid head at its end
            double a0 = -pi / 2 + 0.75, a1 = -pi / 2 - 0.35 + 2 * pi;
            c.arc(cx, cy, r, t, a0, a1, col);
            double ex = cx + r * std::cos(a1), ey = cy + r * std::sin(a1);
            double tx = -std::sin(a1), ty = std::cos(a1);            // the direction of travel at the end
            double nx = std::cos(a1), ny = std::sin(a1);             // outwards
            double len = r * 0.62, half = r * 0.42;                  // the head, centred on the ring
            c.triangle(ex + tx * len, ey + ty * len,
                       ex - tx * len * 0.15 + nx * half, ey - ty * len * 0.15 + ny * half,
                       ex - tx * len * 0.15 - nx * half, ey - ty * len * 0.15 - ny * half, col);
        } else if (action == "poweroff") {   // the power symbol
            c.arc(cx, cy + r * 0.08, r, t, -pi / 2 + 0.7, -pi / 2 - 0.7 + 2 * pi, col);
            c.line(cx, cy - r * 1.15, cx, cy - r * 0.1, t, col);
        }
    }

    // An arrow pointer: 1 = outline, 2 = fill.
    void draw_pointer(Canvas& c, int x0, int y0) {
        static const char* kArrow[] = {
            "1", "11", "121", "1221", "12221", "122221", "1222221", "12222221", "122222221", "1222222221",
            "12222211111", "1221221", "121 1221", "11  1221", "1    1221", "     1221", "      11"};
        double k = std::max(1.0, std::round(s_ * 1.4));   // whole pixels: an even arrow
        int rows = int(sizeof kArrow / sizeof kArrow[0]);
        for (int r = 0; r < int(rows * k); ++r) {
            const char* line = kArrow[int(r / k)];
            int len = int(std::strlen(line));
            for (int q = 0; q < int(len * k); ++q) {
                char ch = line[int(q / k)];
                if (ch == '1') c.blend(x0 + q, y0 + r, 0x101010, 255);
                else if (ch == '2') c.blend(x0 + q, y0 + r, 0xffffff, 255);
            }
        }
    }

    std::mutex m_;
    std::condition_variable cv_;
    std::thread worker_;
    std::atomic<bool> open_{false};
    bool quit_ = false, dirty_ = false, want_refresh_ = false, loaded_ = false, dragging_ = false;
    bool have_helper_ = false;
    std::string helper_;
    std::deque<std::vector<std::string>> queue_;
    std::map<std::string, bool> busy_;    // Bluetooth devices with a connect/disconnect running
    std::vector<AudioNode> outputs_, inputs_;
    std::vector<BtDevice> bt_;
    std::string host_, link_;
    double latency_ = 0, fps_ = 0, mbps_ = 0;
    std::string confirm_, toast_;
    bool toast_error_ = false;
    uint64_t confirm_until_ = 0, toast_until_ = 0;
    std::vector<Row> rows_;
    int focus_ = -1, scroll_ = 0, content_h_ = 0;
    int w_ = 400, h_ = 1080;
    double s_ = 1.0;
    Pt pointer_;
};

}  // namespace fp
