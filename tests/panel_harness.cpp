// The panel header is tested from the inside: standard headers first, then its private parts opened.
#include <sstream>
#include <fstream>
#include <functional>
#include <thread>
#include <map>
#include <deque>
#include <mutex>
#include <vector>
#include <string>
#define private public
#include "panel.h"
#undef private
#include <cstdio>
using fp::Panel;
static const char* g_dir = nullptr;   // write PPM screenshots here if given
static void save(fp::Canvas& c, const char* name) {
    if (!g_dir) return;
    FILE* f = std::fopen((std::string(g_dir) + "/" + name).c_str(), "wb");
    if (!f) return;
    std::fprintf(f, "P6 %d %d 255\n", c.w, c.h);
    for (uint32_t p : c.px) { unsigned char b[3] = {uint8_t(p >> 16), uint8_t(p >> 8), uint8_t(p)}; std::fwrite(b, 1, 3, f); }
    std::fclose(f);
}
int fails = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); ++fails; } } while (0)
// Sidebar icon bar: layout, pointer and keyboard handling, the click-again confirmation.
// Usage: panel_harness REGULAR.ttf BOLD.ttf [SCREENSHOT_DIR]
int main(int, char** argv) {
    const char* reg = argv[1]; const char* bold = argv[2]; if (argv[3]) g_dir = argv[3];
    fp::Font font; std::string why;
    if (!font.load({reg}, {bold}, &why)) { std::printf("font: %s\n", why.c_str()); return 1; }
    int mh = 1440, sw = Panel::width_for(mh), shadow = std::max(8, sw / 24);
    auto setup = [&](Panel& p, bool helper, int nbt) {
        p.layout(sw, mh, mh / 1080.0);
        p.have_helper_ = helper; p.loaded_ = true; p.open_ = true;
        p.host_ = "workstation"; p.link_ = "running"; p.latency_ = 9; p.fps_ = 60; p.mbps_ = 42;
        p.outputs_ = {{1, true, false, 70, "Dell monitor speakers"}, {2, false, false, 100, "Headset"}};
        p.inputs_ = {{3, true, false, 80, "Headset microphone"}};
        for (int i = 0; i < nbt; ++i) p.bt_.push_back({"00:11:22:33:44:5" + std::to_string(i), "Device " + std::to_string(i), i == 0});
    };
    fp::Canvas c; c.resize(sw + shadow, mh);
    {   // idle
        Panel p; setup(p, true, 2); p.render(c, font); save(c, "idle.ppm");
        // icons exist and sit in the bar
        int n = 0; for (auto& r : p.rows_) if (r.kind == Panel::Row::icon) { ++n; CHECK(r.pinned); CHECK(r.y + r.h <= mh - p.footer_h()); }
        CHECK(n == 3);
        // hover the middle icon: restart, by x as well as y
        auto icon = [&](const char* a) { for (auto& r : p.rows_) if (r.action == a) return r; return Panel::Row{}; };
        auto rr = icon("reboot");
        p.pointer_ = {double(rr.x + rr.w / 2), double(rr.y + rr.h / 2)};
        p.hover(p.pointer_.x, p.pointer_.y);
        CHECK(p.focus_ >= 0 && p.rows_[size_t(p.focus_)].action == "reboot");
        p.render(c, font); save(c, "hover.ppm");
        // the gap between icons hits nothing
        p.hover(rr.x - p.u(10), p.pointer_.y);
        CHECK(p.focus_ == -1);
        // one click asks, a second does it
        p.press_at(rr.x + rr.w / 2, rr.y + rr.h / 2);
        CHECK(p.confirm_ == "reboot" && p.queue_.empty());
        p.render(c, font); save(c, "confirm.ppm");
        p.press_at(rr.x + rr.w / 2, rr.y + rr.h / 2);
        CHECK(p.confirm_.empty() && p.queue_.size() == 1 && p.queue_[0][0] == "reboot");
        // keyboard: End of the list via Tab reaches the icons, left/right walk the bar
        p.focus_ = -1; for (int i = 0; i < 40; ++i) p.move_focus(+1);
        CHECK(p.rows_[size_t(p.focus_)].action == "poweroff");
        p.adjust_focus(-5); CHECK(p.rows_[size_t(p.focus_)].action == "reboot");
        p.adjust_focus(-5); CHECK(p.rows_[size_t(p.focus_)].action == "disconnect");
        p.adjust_focus(-5); CHECK(p.rows_[size_t(p.focus_)].action == "disconnect");
        bool gone = false; p.disconnect = [&] { gone = true; };
        p.activate_focus(); CHECK(gone);
    }
    {   // many devices: the list scrolls under the bar, the bar stays
        Panel p; setup(p, true, 14); p.render(c, font);
        CHECK(p.content_h_ > mh);
        p.scroll_ = 1 << 20; p.render(c, font); save(c, "scrolled.ppm");
        // the last list row ends above the bar when scrolled to the end
        int last = 0; for (auto& r : p.rows_) if (!r.pinned) last = std::max(last, r.y + r.h);
        CHECK(last - p.scroll_ <= mh - p.footer_h() - p.bar_h());
        // a click in the bar band never reaches a list row beneath it
        int i = p.row_at(p.u(30), mh - p.footer_h() - p.bar_h() + p.u(4));
        CHECK(i == -1);
    }
    {   // old firmware: only disconnect, centred
        Panel p; setup(p, false, 0); p.render(c, font); save(c, "nohelper.ppm");
        int n = 0; for (auto& r : p.rows_) if (r.kind == Panel::Row::icon) { ++n; CHECK(r.action == "disconnect"); CHECK(std::abs(r.x + r.w / 2 - sw / 2) <= 1); }
        CHECK(n == 1);
    }
    std::printf("%s (%d failures)\n", fails ? "FAILED" : "ok", fails);
    return fails ? 1 : 0;
}
