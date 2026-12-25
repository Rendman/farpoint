// farpoint-wlclient: M1 compositor test client (Wayland + EGL/GLES2).
//
// Goes fullscreen on one farpoint output, renders with the GPU every frame and
// moves to the next farpoint output every --switch seconds (xdg_toplevel
// set_fullscreen with an explicit wl_output), so the compositor has to carry a
// hardware-rendered app between outputs.
//
// Each frame draws the same cell row as farpoint-kmstest, so farpoint-capture
// can decode it from the driver side:
//   cells 0-3  farpoint index of the output the surface is on (last
//              wl_surface.enter; before the first enter, the one it asked for)
//   cells 4-35 frame counter (MSB first); white = 1, black = 0
// plus a rotating, shaded triangle below the cells (the "3D" load).
//
// Timing comes from wp_presentation feedback: per output, presented and
// discarded counts, the interval between presentations, and whether the
// compositor reported zero-copy (direct scanout of the client buffer).
// Output: one JSON line per second, then a summary line.
//
//   farpoint-wlclient [--seconds N] [--switch S] [--start INDEX]
// If the output it is on is unplugged, it asks to go fullscreen on the next
// farpoint output (logged as a move with reason "output_removed").
//
// --lock: game-style pointer lock (M2 "game mouse lock" check). Clicking the
// window locks the pointer (zwp_pointer_constraints_v1) and a crosshair moves
// from unaccelerated relative motion (zwp_relative_pointer_v1); the border is
// green while locked, red when not. Esc releases the lock and exits, which
// must give normal desktop navigation back. Logs lock/unlock and per-second
// relative motion totals.
#include <glob.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "presentation-time-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <unistd.h>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <ctime>
#include <vector>

namespace {

constexpr int CELL = 48, NCELLS = 36;
constexpr int CELLS_X0 = 40, CELLS_Y0 = 40, CELLS_H = 80;
inline int cell_width(int w) { int c = (w - 2 * CELLS_X0) / NCELLS; return c < CELL ? c : CELL; }
volatile std::sig_atomic_t g_stop = 0;

struct Output {
    wl_output* wl = nullptr;
    uint32_t global = 0;
    std::string name, description;
    int farpoint_index = -1;  // from the connector's EDID serial 0xFA00000n (n = index + 1)
    int width = 0, height = 0, refresh_mhz = 0;
};

struct Stats {
    uint64_t presented = 0, discarded = 0, zero_copy = 0, vsync = 0;
    std::vector<double> interval_ms;
    uint64_t last_ns = 0;
};

struct App {
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    xdg_wm_base* wm = nullptr;
    wp_presentation* presentation = nullptr;
    std::vector<Output*> outputs;
    wl_surface* surface = nullptr;
    xdg_surface* xsurface = nullptr;
    xdg_toplevel* toplevel = nullptr;
    wl_egl_window* egl_window = nullptr;
    int width = 0, height = 0, pending_w = 0, pending_h = 0;
    bool configured = false, closed = false;
    Output* target = nullptr;
    bool target_removed = false;
    std::vector<std::string> entered;  // outputs the surface is currently on
    std::map<std::string, Stats> window, total;
    uint64_t frames = 0, feedback_pending = 0;
    // --lock
    bool lock_mode = false, locked = false, quit = false;
    wl_seat* seat = nullptr;
    wl_pointer* pointer = nullptr;
    wl_keyboard* keyboard = nullptr;
    zwp_pointer_constraints_v1* constraints = nullptr;
    zwp_relative_pointer_manager_v1* relmgr = nullptr;
    zwp_locked_pointer_v1* lock = nullptr;
    zwp_relative_pointer_v1* relptr = nullptr;
    double cx = 0, cy = 0;                       // crosshair, surface coordinates
    double rel_dx = 0, rel_dy = 0;               // per-second unaccelerated totals
    uint64_t rel_events = 0, buttons = 0, keys = 0;
};

void start_lock(App* a);

// --- seat (lock mode) ---
void ptr_enter(void*, wl_pointer*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t) {}
void ptr_leave(void*, wl_pointer*, uint32_t, wl_surface*) {}
void ptr_motion(void*, wl_pointer*, uint32_t, wl_fixed_t, wl_fixed_t) {}
void ptr_button(void* d, wl_pointer*, uint32_t, uint32_t, uint32_t button, uint32_t state) {
    auto* a = static_cast<App*>(d);
    a->buttons++;
    std::printf("{\"event\":\"button\",\"button\":%u,\"state\":%u,\"locked\":%s}\n", button, state,
                a->locked ? "true" : "false");
    if (state == WL_POINTER_BUTTON_STATE_PRESSED && button == 0x110 && !a->lock) start_lock(a);
}
void ptr_axis(void*, wl_pointer*, uint32_t, uint32_t, wl_fixed_t) {}
const wl_pointer_listener pointer_listener = {ptr_enter, ptr_leave, ptr_motion, ptr_button, ptr_axis,
                                              nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

void kb_keymap(void*, wl_keyboard*, uint32_t, int32_t fd, uint32_t) { close(fd); }
void kb_enter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {}
void kb_leave(void*, wl_keyboard*, uint32_t, wl_surface*) {}
void kb_key(void* d, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
    auto* a = static_cast<App*>(d);
    a->keys++;
    if (key == 1 && state == WL_KEYBOARD_KEY_STATE_PRESSED) {   // KEY_ESC
        std::printf("{\"event\":\"escape\",\"locked\":%s}\n", a->locked ? "true" : "false");
        if (a->lock) { zwp_locked_pointer_v1_destroy(a->lock); a->lock = nullptr; a->locked = false; }
        a->quit = true;
    }
}
void kb_mods(void*, wl_keyboard*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void kb_repeat(void*, wl_keyboard*, int32_t, int32_t) {}
const wl_keyboard_listener keyboard_listener = {kb_keymap, kb_enter, kb_leave, kb_key, kb_mods, kb_repeat};

void seat_caps(void* d, wl_seat* seat, uint32_t caps) {
    auto* a = static_cast<App*>(d);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !a->pointer) {
        a->pointer = wl_seat_get_pointer(seat);
        wl_pointer_add_listener(a->pointer, &pointer_listener, a);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !a->keyboard) {
        a->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(a->keyboard, &keyboard_listener, a);
    }
}
void seat_name(void*, wl_seat*, const char*) {}
const wl_seat_listener seat_listener = {seat_caps, seat_name};

void rel_motion(void* d, zwp_relative_pointer_v1*, uint32_t, uint32_t, wl_fixed_t, wl_fixed_t, wl_fixed_t dx_unaccel,
                wl_fixed_t dy_unaccel) {
    auto* a = static_cast<App*>(d);
    double dx = wl_fixed_to_double(dx_unaccel), dy = wl_fixed_to_double(dy_unaccel);
    a->rel_events++;
    a->rel_dx += dx;
    a->rel_dy += dy;
    if (a->locked && a->width > 0) {
        a->cx = std::fmod(a->cx + dx + a->width, double(a->width));
        a->cy = std::fmod(a->cy + dy + a->height, double(a->height));
    }
}
const zwp_relative_pointer_v1_listener relptr_listener = {rel_motion};

void lock_locked(void* d, zwp_locked_pointer_v1*) {
    auto* a = static_cast<App*>(d);
    a->locked = true;
    std::printf("{\"event\":\"pointer_locked\"}\n");
}
void lock_unlocked(void* d, zwp_locked_pointer_v1*) {
    auto* a = static_cast<App*>(d);
    a->locked = false;
    std::printf("{\"event\":\"pointer_unlocked\"}\n");
    if (a->lock) { zwp_locked_pointer_v1_destroy(a->lock); a->lock = nullptr; }
}
const zwp_locked_pointer_v1_listener lock_listener = {lock_locked, lock_unlocked};

void start_lock(App* a) {
    if (!a->constraints || !a->pointer) return;
    a->lock = zwp_pointer_constraints_v1_lock_pointer(a->constraints, a->surface, a->pointer, nullptr,
                                                      ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(a->lock, &lock_listener, a);
    std::printf("{\"event\":\"lock_requested\"}\n");
}

std::vector<Output*> farpoint_outputs(const App& a) {
    std::vector<Output*> v;
    for (auto* o : a.outputs)
        if (o->farpoint_index >= 0) v.push_back(o);
    std::sort(v.begin(), v.end(), [](Output* x, Output* y) { return x->farpoint_index < y->farpoint_index; });
    return v;
}

std::string json_str(const std::string& in) {  // escaped, without the quotes
    std::string out;
    for (unsigned char c : in) {
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); out += b; }
        else out += char(c);
    }
    return out;
}

Output* find_output(App* a, wl_output* o) {
    for (auto* out : a->outputs) if (out->wl == o) return out;
    return nullptr;
}

// --- wl_output ---
void out_geometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*, int32_t) {}
void out_mode(void* d, wl_output*, uint32_t flags, int32_t w, int32_t h, int32_t r) {
    auto* o = static_cast<Output*>(d);
    if (flags & WL_OUTPUT_MODE_CURRENT) { o->width = w; o->height = h; o->refresh_mhz = r; }
}
void out_done(void*, wl_output*) {}
void out_scale(void*, wl_output*, int32_t) {}
// The wl_output name is the DRM connector name (KWin and Mutter both do this), so the
// connector's EDID in sysfs identifies farpoint outputs whatever the description says.
int farpoint_index_for_connector(const std::string& name) {
    glob_t g{};
    int idx = -1;
    if (glob(("/sys/class/drm/card*-" + name + "/edid").c_str(), 0, nullptr, &g) == 0) {
        for (size_t i = 0; i < g.gl_pathc && idx < 0; ++i) {
            unsigned char e[16] = {};
            FILE* f = std::fopen(g.gl_pathv[i], "rb");
            if (!f) continue;
            size_t n = std::fread(e, 1, sizeof e, f);
            std::fclose(f);
            uint16_t mfg = uint16_t(e[8] << 8 | e[9]);
            char id[4] = {char('@' + ((mfg >> 10) & 31)), char('@' + ((mfg >> 5) & 31)), char('@' + (mfg & 31)), 0};
            uint32_t serial = e[12] | e[13] << 8 | e[14] << 16 | uint32_t(e[15]) << 24;
            if (n == sizeof e && !std::strcmp(id, "FPT") && (serial & 0xFFFFFF00u) == 0xFA000000u)
                idx = int(serial & 0xFF) - 1;
        }
    }
    globfree(&g);
    return idx;
}

void out_name(void* d, wl_output*, const char* name) {
    auto* o = static_cast<Output*>(d);
    o->name = name;
    o->farpoint_index = farpoint_index_for_connector(name);
}
void out_description(void* d, wl_output*, const char* desc) { static_cast<Output*>(d)->description = desc; }
const wl_output_listener output_listener = {out_geometry, out_mode, out_done, out_scale, out_name, out_description};

// --- registry ---
void wm_ping(void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); }
const xdg_wm_base_listener wm_listener = {wm_ping};

void reg_global(void* d, wl_registry* r, uint32_t name, const char* iface, uint32_t version) {
    auto* a = static_cast<App*>(d);
    if (!std::strcmp(iface, wl_compositor_interface.name)) {
        a->compositor = static_cast<wl_compositor*>(wl_registry_bind(r, name, &wl_compositor_interface, 4));
    } else if (!std::strcmp(iface, xdg_wm_base_interface.name)) {
        a->wm = static_cast<xdg_wm_base*>(wl_registry_bind(r, name, &xdg_wm_base_interface, 1));
        xdg_wm_base_add_listener(a->wm, &wm_listener, a);
    } else if (!std::strcmp(iface, wp_presentation_interface.name)) {
        a->presentation = static_cast<wp_presentation*>(wl_registry_bind(r, name, &wp_presentation_interface, 1));
    } else if (!std::strcmp(iface, wl_seat_interface.name) && !a->seat) {
        a->seat = static_cast<wl_seat*>(wl_registry_bind(r, name, &wl_seat_interface, 1));
        wl_seat_add_listener(a->seat, &seat_listener, a);
    } else if (!std::strcmp(iface, zwp_pointer_constraints_v1_interface.name)) {
        a->constraints = static_cast<zwp_pointer_constraints_v1*>(
            wl_registry_bind(r, name, &zwp_pointer_constraints_v1_interface, 1));
    } else if (!std::strcmp(iface, zwp_relative_pointer_manager_v1_interface.name)) {
        a->relmgr = static_cast<zwp_relative_pointer_manager_v1*>(
            wl_registry_bind(r, name, &zwp_relative_pointer_manager_v1_interface, 1));
    } else if (!std::strcmp(iface, wl_output_interface.name) && version >= 4) {
        auto* o = new Output;
        o->global = name;
        o->wl = static_cast<wl_output*>(wl_registry_bind(r, name, &wl_output_interface, 4));
        wl_output_add_listener(o->wl, &output_listener, o);
        a->outputs.push_back(o);
    }
}
void reg_remove(void* d, wl_registry*, uint32_t name) {
    auto* a = static_cast<App*>(d);
    for (auto it = a->outputs.begin(); it != a->outputs.end(); ++it)
        if ((*it)->global == name) {
            std::printf("{\"event\":\"output_removed\",\"output\":\"%s\"}\n", (*it)->name.c_str());
            if (a->target == *it) a->target_removed = true;
            wl_output_release((*it)->wl);
            a->outputs.erase(it);  // the Output itself is kept: feedback in flight may still name it
            break;
        }
}
const wl_registry_listener registry_listener = {reg_global, reg_remove};

// --- surface / xdg ---
void surf_enter(void* d, wl_surface*, wl_output* o) {
    auto* a = static_cast<App*>(d);
    if (auto* out = find_output(a, o)) {
        a->entered.push_back(out->name);
        std::printf("{\"event\":\"enter\",\"output\":\"%s\"}\n", out->name.c_str());
    }
}
void surf_leave(void* d, wl_surface*, wl_output* o) {
    auto* a = static_cast<App*>(d);
    if (auto* out = find_output(a, o)) {
        a->entered.erase(std::remove(a->entered.begin(), a->entered.end(), out->name), a->entered.end());
        std::printf("{\"event\":\"leave\",\"output\":\"%s\"}\n", out->name.c_str());
    }
}
const wl_surface_listener surface_listener = {surf_enter, surf_leave, nullptr, nullptr};

void xsurf_configure(void* d, xdg_surface* s, uint32_t serial) {
    auto* a = static_cast<App*>(d);
    xdg_surface_ack_configure(s, serial);
    if (a->pending_w > 0 && a->pending_h > 0 && (a->pending_w != a->width || a->pending_h != a->height)) {
        a->width = a->pending_w; a->height = a->pending_h;
        if (a->egl_window) wl_egl_window_resize(a->egl_window, a->width, a->height, 0, 0);
    }
    a->configured = true;
}
const xdg_surface_listener xsurface_listener = {xsurf_configure};

void top_configure(void* d, xdg_toplevel*, int32_t w, int32_t h, wl_array*) {
    auto* a = static_cast<App*>(d);
    a->pending_w = w; a->pending_h = h;
}
void top_close(void* d, xdg_toplevel*) { static_cast<App*>(d)->closed = true; }
const xdg_toplevel_listener toplevel_listener = {top_configure, top_close, nullptr, nullptr};

// --- presentation feedback ---
struct Feedback { App* app; std::string output; };
void fb_sync_output(void* d, struct wp_presentation_feedback*, wl_output* o) {
    auto* f = static_cast<Feedback*>(d);
    if (auto* out = find_output(f->app, o)) f->output = out->name;
}
void fb_presented(void* d, struct wp_presentation_feedback* fb, uint32_t hi, uint32_t lo, uint32_t nsec, uint32_t,
                  uint32_t, uint32_t, uint32_t flags) {
    auto* f = static_cast<Feedback*>(d);
    uint64_t ns = ((uint64_t(hi) << 32) | lo) * 1000000000ull + nsec;
    // Without sync_output (KWin 6.3 omits it), attribute to the output the surface is on.
    std::string key = !f->output.empty() ? f->output
                      : f->app->entered.empty() ? "?" : "entered:" + f->app->entered.back();
    for (auto* m : {&f->app->window, &f->app->total}) {
        Stats& s = (*m)[key];
        s.presented++;
        if (flags & WP_PRESENTATION_FEEDBACK_KIND_ZERO_COPY) s.zero_copy++;
        if (flags & WP_PRESENTATION_FEEDBACK_KIND_VSYNC) s.vsync++;
        if (s.last_ns && ns > s.last_ns) s.interval_ms.push_back((ns - s.last_ns) / 1e6);
        s.last_ns = ns;
    }
    f->app->feedback_pending--;
    wp_presentation_feedback_destroy(fb);
    delete f;
}
void fb_discarded(void* d, struct wp_presentation_feedback* fb) {
    auto* f = static_cast<Feedback*>(d);
    f->app->window["discarded"].discarded++;
    f->app->total["discarded"].discarded++;
    f->app->feedback_pending--;
    wp_presentation_feedback_destroy(fb);
    delete f;
}
const wp_presentation_feedback_listener feedback_listener = {fb_sync_output, fb_presented, fb_discarded};

// --- GL ---
GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[512]; glGetShaderInfoLog(s, sizeof log, nullptr, log); std::fprintf(stderr, "shader: %s\n", log); std::exit(1); }
    return s;
}

const char* VS = R"(attribute vec2 pos; attribute vec3 col; uniform float angle; uniform vec2 scale; varying vec3 v;
void main() { float c = cos(angle), s = sin(angle);
  gl_Position = vec4(scale * vec2(c * pos.x - s * pos.y, s * pos.x + c * pos.y) + vec2(0.0, -0.25), 0.0, 1.0); v = col; })";
const char* FS = R"(precision mediump float; varying vec3 v; void main() { gl_FragColor = vec4(v, 1.0); })";

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * (v.size() - 1) + 0.5))];
}

void print_stats(const char* kind, double t, const std::map<std::string, Stats>& m, const App& a) {
    std::printf("{\"kind\":\"%s\",\"t\":%.2f,\"frames\":%llu,\"target\":\"%s\",\"outputs\":{", kind, t,
                (unsigned long long)a.frames, a.target ? a.target->name.c_str() : "");
    bool first = true;
    for (auto& [name, s] : m) {
        if (name == "discarded") continue;
        double maxv = s.interval_ms.empty() ? 0 : *std::max_element(s.interval_ms.begin(), s.interval_ms.end());
        std::printf("%s\"%s\":{\"presented\":%llu,\"zero_copy\":%llu,\"vsync\":%llu,\"interval_ms\":{\"p50\":%.2f,"
                    "\"p99\":%.2f,\"max\":%.2f}}", first ? "" : ",", name.c_str(), (unsigned long long)s.presented,
                    (unsigned long long)s.zero_copy, (unsigned long long)s.vsync, pct(s.interval_ms, 0.5),
                    pct(s.interval_ms, 0.99), maxv);
        first = false;
    }
    auto d = m.find("discarded");
    std::printf("},\"discarded\":%llu}\n", (unsigned long long)(d == m.end() ? 0 : d->second.discarded));
    std::fflush(stdout);
}

uint64_t mono_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + ts.tv_nsec;
}

}  // namespace

int main(int argc, char** argv) {
    double seconds = 20, switch_s = 5;
    int start_index = 0;
    App a;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (k == "--switch" && i + 1 < argc) switch_s = std::atof(argv[++i]);
        else if (k == "--start" && i + 1 < argc) start_index = std::atoi(argv[++i]);
        else if (k == "--lock") { a.lock_mode = true; switch_s = 0; }
        else { std::fprintf(stderr, "usage: %s [--seconds N] [--switch S (0 = stay)] [--start INDEX] [--lock]\n", argv[0]); return 2; }
    }
    std::signal(SIGINT, [](int) { g_stop = 1; });
    std::signal(SIGTERM, [](int) { g_stop = 1; });

    a.display = wl_display_connect(nullptr);
    if (!a.display) { std::fprintf(stderr, "no Wayland display\n"); return 1; }
    a.registry = wl_display_get_registry(a.display);
    wl_registry_add_listener(a.registry, &registry_listener, &a);
    wl_display_roundtrip(a.display);
    wl_display_roundtrip(a.display);
    if (!a.compositor || !a.wm) { std::fprintf(stderr, "compositor lacks wl_compositor/xdg_wm_base\n"); return 1; }

    for (auto* o : a.outputs) {
        std::printf("{\"event\":\"output\",\"name\":\"%s\",\"description\":\"%s\",\"farpoint_index\":%d,"
                    "\"mode\":\"%dx%d@%.3f\"}\n", json_str(o->name).c_str(), json_str(o->description).c_str(), o->farpoint_index,
                    o->width, o->height, o->refresh_mhz / 1000.0);
    }
    if (a.lock_mode) {
        wl_display_roundtrip(a.display);   // seat capabilities -> wl_pointer
        if (!a.constraints || !a.relmgr || !a.pointer) {
            std::fprintf(stderr, "--lock needs pointer-constraints, relative-pointer and a pointer\n");
            return 1;
        }
        a.relptr = zwp_relative_pointer_manager_v1_get_relative_pointer(a.relmgr, a.pointer);
        zwp_relative_pointer_v1_add_listener(a.relptr, &relptr_listener, &a);
    }
    auto targets = farpoint_outputs(a);
    if (targets.empty()) { std::fprintf(stderr, "no farpoint outputs advertised\n"); return 1; }
    if (!a.presentation) std::fprintf(stderr, "warning: no wp_presentation; no timing\n");

    a.surface = wl_compositor_create_surface(a.compositor);
    wl_surface_add_listener(a.surface, &surface_listener, &a);
    a.xsurface = xdg_wm_base_get_xdg_surface(a.wm, a.surface);
    xdg_surface_add_listener(a.xsurface, &xsurface_listener, &a);
    a.toplevel = xdg_surface_get_toplevel(a.xsurface);
    xdg_toplevel_add_listener(a.toplevel, &toplevel_listener, &a);
    xdg_toplevel_set_title(a.toplevel, "farpoint-wlclient");
    xdg_toplevel_set_app_id(a.toplevel, "farpoint-wlclient");
    a.target = targets[0];
    for (auto* o : targets) if (o->farpoint_index == start_index) a.target = o;
    xdg_toplevel_set_fullscreen(a.toplevel, a.target->wl);
    wl_surface_commit(a.surface);
    std::printf("{\"event\":\"start\",\"mono_ns\":%llu,\"to\":\"%s\",\"farpoint_index\":%d}\n",
                (unsigned long long)mono_ns(), a.target->name.c_str(), a.target->farpoint_index);
    while (!a.configured && wl_display_dispatch(a.display) >= 0) {}
    if (a.width <= 0) { a.width = a.target->width; a.height = a.target->height; }

    EGLDisplay egl = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, a.display, nullptr);
    EGLint major, minor;
    if (!eglInitialize(egl, &major, &minor)) { std::fprintf(stderr, "eglInitialize failed\n"); return 1; }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attr[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                               EGL_ALPHA_SIZE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig cfg; EGLint n = 0;
    if (!eglChooseConfig(egl, cfg_attr, &cfg, 1, &n) || n < 1) { std::fprintf(stderr, "no EGL config\n"); return 1; }
    const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx = eglCreateContext(egl, cfg, EGL_NO_CONTEXT, ctx_attr);
    a.egl_window = wl_egl_window_create(a.surface, a.width, a.height);
    EGLSurface esurf = eglCreateWindowSurface(egl, cfg, reinterpret_cast<EGLNativeWindowType>(a.egl_window), nullptr);
    eglMakeCurrent(egl, esurf, esurf, ctx);
    eglSwapInterval(egl, 1);
    std::printf("{\"event\":\"gl\",\"vendor\":\"%s\",\"renderer\":\"%s\",\"version\":\"%s\"}\n",
                glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));

    GLuint prog = glCreateProgram();
    glAttachShader(prog, compile(GL_VERTEX_SHADER, VS));
    glAttachShader(prog, compile(GL_FRAGMENT_SHADER, FS));
    glBindAttribLocation(prog, 0, "pos");
    glBindAttribLocation(prog, 1, "col");
    glLinkProgram(prog);
    GLint u_angle = glGetUniformLocation(prog, "angle"), u_scale = glGetUniformLocation(prog, "scale");
    const GLfloat tri[] = {0.0f, 0.5f, 1, 0.2f, 0.2f, -0.45f, -0.3f, 0.2f, 1, 0.2f, 0.45f, -0.3f, 0.2f, 0.4f, 1};

    using Clock = std::chrono::steady_clock;
    auto t0 = Clock::now(), tick = t0, last_switch = t0;
    auto secs = [](Clock::time_point a0, Clock::time_point b) { return std::chrono::duration<double>(b - a0).count(); };
    static const GLfloat bg[][3] = {{0.25f, 0.13f, 0.06f}, {0.06f, 0.25f, 0.06f}, {0.06f, 0.06f, 0.25f}, {0.2f, 0.06f, 0.2f}};

    while (!g_stop && !a.closed) {
        auto now = Clock::now();
        if (secs(t0, now) >= seconds) break;
        auto fp = farpoint_outputs(a);
        const char* reason = nullptr;
        if (a.target_removed) reason = "output_removed";
        else if (switch_s > 0 && fp.size() > 1 && secs(last_switch, now) >= switch_s) reason = "switch";
        if (reason) {
            if (fp.empty()) { std::fprintf(stderr, "no farpoint outputs left\n"); break; }
            // next farpoint output after the current one, by index
            Output* next = fp[0];
            for (auto* o : fp) if (o->farpoint_index > a.target->farpoint_index && o != a.target) { next = o; break; }
            a.target = next;
            a.target_removed = false;
            xdg_toplevel_unset_fullscreen(a.toplevel);  // some compositors ignore a new output while already fullscreen
            xdg_toplevel_set_fullscreen(a.toplevel, a.target->wl);
            std::printf("{\"event\":\"move\",\"reason\":\"%s\",\"t\":%.2f,\"mono_ns\":%llu,\"frame\":%llu,"
                        "\"to\":\"%s\",\"farpoint_index\":%d}\n", reason, secs(t0, now),
                        (unsigned long long)mono_ns(), (unsigned long long)a.frames, a.target->name.c_str(),
                        a.target->farpoint_index);
            last_switch = now;
        }
        if (wl_display_dispatch_pending(a.display) < 0) break;

        // Encode the output the compositor says the surface is on (last enter), so a frame
        // that shows up on another connector is a real misroute, not a move in transit.
        int idx = a.target->farpoint_index;
        if (!a.entered.empty())
            for (auto* o : a.outputs)
                if (o->name == a.entered.back() && o->farpoint_index >= 0) idx = o->farpoint_index;
        int w = a.width, h = a.height;
        glViewport(0, 0, w, h);
        glDisable(GL_SCISSOR_TEST);
        glClearColor(bg[idx % 4][0], bg[idx % 4][1], bg[idx % 4][2], 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        uint64_t bits = (uint64_t(idx & 0xF) << 32) | (a.frames & 0xFFFFFFFFu);
        int cw = cell_width(w);
        for (int k = 0; k < NCELLS; ++k) {
            float v = (bits >> (NCELLS - 1 - k)) & 1 ? 1.0f : 0.0f;
            glScissor(CELLS_X0 + k * cw, h - CELLS_Y0 - CELLS_H, cw, CELLS_H);  // GL origin is bottom-left
            glClearColor(v, v, v, 1);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        glDisable(GL_SCISSOR_TEST);
        glUseProgram(prog);
        glUniform1f(u_angle, float(a.frames) * 0.05f);
        glUniform2f(u_scale, 0.6f * float(h) / float(w), 0.6f);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), tri);
        glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(GLfloat), tri + 2);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (a.lock_mode) {
            glEnable(GL_SCISSOR_TEST);
            float br = a.locked ? 0.1f : 0.9f, bg2 = a.locked ? 0.9f : 0.1f;   // border: green locked, red not
            int bw = 12;
            int rects[4][4] = {{0, 0, w, bw}, {0, h - bw, w, bw}, {0, 0, bw, h}, {w - bw, 0, bw, h}};
            for (auto& r : rects) { glScissor(r[0], r[1], r[2], r[3]); glClearColor(br, bg2, 0.1f, 1); glClear(GL_COLOR_BUFFER_BIT); }
            int x = int(a.cx), y = h - int(a.cy);                                // crosshair (GL origin bottom-left)
            glClearColor(1, 1, 0, 1);
            glScissor(x - 20, y - 2, 40, 4); glClear(GL_COLOR_BUFFER_BIT);
            glScissor(x - 2, y - 20, 4, 40); glClear(GL_COLOR_BUFFER_BIT);
            glDisable(GL_SCISSOR_TEST);
        }

        if (a.presentation) {
            auto* f = new Feedback{&a, {}};
            struct wp_presentation_feedback* fb = wp_presentation_feedback(a.presentation, a.surface);
            wp_presentation_feedback_add_listener(fb, &feedback_listener, f);
            a.feedback_pending++;
        }
        if (!eglSwapBuffers(egl, esurf)) { std::fprintf(stderr, "eglSwapBuffers failed\n"); break; }
        a.frames++;

        if (a.quit) break;
        if (secs(tick, Clock::now()) >= 1.0) {
            tick = Clock::now();
            if (a.lock_mode) {
                std::printf("{\"kind\":\"lock\",\"t\":%.2f,\"locked\":%s,\"rel_events\":%llu,\"rel_dx\":%.1f,"
                            "\"rel_dy\":%.1f,\"buttons\":%llu,\"keys\":%llu}\n", secs(t0, tick),
                            a.locked ? "true" : "false", (unsigned long long)a.rel_events, a.rel_dx, a.rel_dy,
                            (unsigned long long)a.buttons, (unsigned long long)a.keys);
                a.rel_events = a.buttons = a.keys = 0;
                a.rel_dx = a.rel_dy = 0;
            }
            print_stats("window", secs(t0, tick), a.window, a);
            a.window.clear();
        }
    }
    wl_display_roundtrip(a.display);  // collect outstanding feedback
    print_stats("summary", secs(t0, Clock::now()), a.total, a);
    eglMakeCurrent(egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(egl, esurf);
    wl_egl_window_destroy(a.egl_window);
    eglTerminate(egl);
    wl_display_disconnect(a.display);
    return 0;
}
