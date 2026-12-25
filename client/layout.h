// Monitor order from the FarStation desktop's own layout: MATE's Displays tool saves it to
// ~/.config/monitors.xml (version 1, the GNOME 2 format). The client streams the workstation's
// monitors left to right, so it follows the x (then y) positions saved there.
//
// A file holds one <configuration> per set of monitors seen; the one whose switched-on outputs are
// exactly the connected connectors is used. X names HDMI connectors "HDMI-1" where KMS says
// "HDMI-A-1"; DisplayPort, eDP, VGA and DVI names are the same in both.
#pragma once

#include <algorithm>
#include <cstdlib>
#include <string>
#include <tuple>
#include <vector>

namespace fp {

inline std::string x_output_name(const std::string& kms) {
    if (kms.compare(0, 7, "HDMI-A-") == 0) return "HDMI-" + kms.substr(7);
    return kms;
}

// Text between <tag> and </tag> inside s, or "" if absent.
inline std::string xml_tag(const std::string& s, const std::string& tag) {
    size_t a = s.find("<" + tag + ">");
    if (a == std::string::npos) return "";
    a += tag.size() + 2;
    size_t b = s.find("</" + tag + ">", a);
    return b == std::string::npos ? "" : s.substr(a, b - a);
}

// The connected connectors (KMS names) left to right, or empty with *why saying why not.
inline std::vector<std::string> layout_order(const std::string& xml, const std::vector<std::string>& connected,
                                             std::string* why) {
    auto fail = [&](const char* w) { if (why) *why = w; return std::vector<std::string>{}; };
    if (xml.find("<monitors version=\"1\"") == std::string::npos) return fail("not a version 1 monitors.xml");
    std::vector<std::string> want;
    for (const auto& c : connected) want.push_back(x_output_name(c));
    std::sort(want.begin(), want.end());

    size_t pos = 0;
    while ((pos = xml.find("<configuration>", pos)) != std::string::npos) {
        size_t end = xml.find("</configuration>", pos);
        if (end == std::string::npos) break;
        std::string conf = xml.substr(pos, end - pos);
        pos = end;
        struct On { std::string name; long x, y; };
        std::vector<On> on;
        size_t o = 0;
        bool bad = false;
        while ((o = conf.find("<output name=\"", o)) != std::string::npos) {
            o += 14;
            size_t q = conf.find('"', o), oe = conf.find("</output>", o);
            if (q == std::string::npos || oe == std::string::npos) { bad = true; break; }
            std::string name = conf.substr(o, q - o), body = conf.substr(q, oe - q);
            o = oe;
            if (xml_tag(body, "width").empty()) continue;   // an output saved as off
            std::string x = xml_tag(body, "x"), y = xml_tag(body, "y");
            if (x.empty() || y.empty()) { bad = true; break; }
            on.push_back({name, std::atol(x.c_str()), std::atol(y.c_str())});
        }
        if (bad) continue;
        std::vector<std::string> names;
        for (const auto& m : on) names.push_back(m.name);
        std::sort(names.begin(), names.end());
        if (names != want) continue;
        std::stable_sort(on.begin(), on.end(), [](const On& a, const On& b) { return std::tie(a.x, a.y) < std::tie(b.x, b.y); });
        std::vector<std::string> order;
        for (const auto& m : on)
            for (const auto& c : connected)
                if (x_output_name(c) == m.name) order.push_back(c);
        if (why) why->clear();
        return order;
    }
    return fail("no saved layout for these monitors");
}

}  // namespace fp
