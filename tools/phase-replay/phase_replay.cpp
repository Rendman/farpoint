// phase-replay: replays a recorded Windows host session log (host-*.jsonl, zstd -d first) through the
// phase lock (host/win/phase_lock.h), offline. The log has every input the phase lock reads: each client
// STATS line (client_stream: presented, late frames, phase), the PHASE request (phase_adjust_us, sent just
// before the STATS line when non-zero), and the host's own moves (phase_lock events).
//
// While the replayed phase lock moves the grid as the recorded one did, it gets the recorded inputs as they
// were. Once it moves differently, the frames' timing differs by the moves (and rate changes) between the
// two: the phase and error are shifted by that much, and the late frames are estimated from the shifted
// phase (kLateCurve, measured on recorded sessions). The client's own margin (it adapts to late frames) is
// taken as recorded. So a replay is exact up to the first different move and an estimate after it.
//
// A fullscreen game isn't in older logs: --fullscreen HH:MM-HH:MM[,...] gives its times (local, the log's
// days); newer logs have phase_fullscreen events (given times win over them).
//
// Build: make -C tools/phase-replay   (a variant: make -C tools/phase-replay PHASE_LOCK=path/to/phase_lock.h)
// Run:   build/phase-replay/phase-replay [--fullscreen 17:13-22:57] [--moves] host-....jsonl

#include PHASE_LOCK_H

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <string>
#include <vector>

namespace {

// ------------------------------------------------------------------ a flat JSON line

// The value of "key" in a flat JSON line (numbers and strings; arrays and objects come back raw).
bool jget(const std::string& line, const char* key, std::string& out) {
    std::string k = std::string("\"") + key + "\":";
    size_t p = line.find(k);
    if (p == std::string::npos) return false;
    p += k.size();
    if (p < line.size() && line[p] == '"') {
        size_t e = line.find('"', p + 1);
        if (e == std::string::npos) return false;
        out = line.substr(p + 1, e - p - 1);
        return true;
    }
    size_t e = p;
    int depth = 0;
    while (e < line.size()) {
        char c = line[e];
        if (c == '[' || c == '{') ++depth;
        else if ((c == ']' || c == '}') && depth) --depth;
        else if ((c == ',' || c == '}') && !depth) break;
        ++e;
    }
    out = line.substr(p, e - p);
    return true;
}
bool jnum(const std::string& line, const char* key, double& v) {
    std::string s;
    if (!jget(line, key, s) || s.empty()) return false;
    char* end = nullptr;
    v = std::strtod(s.c_str(), &end);
    return end != s.c_str();
}
std::string jstr(const std::string& line, const char* key) {
    std::string s;
    return jget(line, key, s) ? s : "";
}

// "2026-12-21T04:16:12.990-06:00" -> ns (local time, days from civil; the offset is ignored).
int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = unsigned(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return int64_t(era) * 146097 + int64_t(doe) - 719468;
}
bool parse_ts(const std::string& ts, uint64_t& ns, int& minute_of_day) {
    int y, mo, d, h, mi, s, ms;
    if (std::sscanf(ts.c_str(), "%d-%d-%dT%d:%d:%d.%d", &y, &mo, &d, &h, &mi, &s, &ms) != 7) return false;
    int64_t sec = days_from_civil(y, unsigned(mo), unsigned(d)) * 86400 + h * 3600 + mi * 60 + s;
    ns = uint64_t(sec) * 1000000000ull + uint64_t(ms) * 1000000ull;
    minute_of_day = h * 60 + mi;
    return true;
}

// ------------------------------------------------------------------ the late-frame model

// Late frames per frame by the median time a frame has before its refresh deadline (phase error + the
// client's margin, mod the refresh period), 1 ms steps from 0: measured on 2 recorded sessions (about
// 31 hours of a test PC's two monitors, Fallout 76 and a desktop, 2026-12-19/20).
const double kLateCurve[] = {0.059, 0.566, 0.061, 0.0126, 0.0063, 0.0031, 0.0021, 0.0009, 0.0005,
                             0.0003, 0.0006, 0.0016, 0.0020, 0.0019, 0.0016, 0.0056, 0.0035};
double late_frac(double x_ms, double P_ms) {
    x_ms = std::fmod(x_ms, P_ms);
    if (x_ms < 0) x_ms += P_ms;
    const int n = int(sizeof kLateCurve / sizeof kLateCurve[0]);
    double f = x_ms;
    int i = int(f);
    if (i >= n - 1) {   // the last step wraps to 0 (the deadline itself)
        double t = (f - (n - 1)) / std::max(1e-9, P_ms - (n - 1));
        return kLateCurve[n - 1] + (kLateCurve[0] - kLateCurve[n - 1]) * std::min(1.0, t);
    }
    return kLateCurve[i] + (kLateCurve[i + 1] - kLateCurve[i]) * (f - i);
}

// ------------------------------------------------------------------ the replay

struct Range { int from, to; };   // minutes of the day

struct Totals {
    std::map<std::string, int> moves;   // by why
    double game_secs = 0, slack_ms = 0, late = 0;   // the busiest stream during a fullscreen game
};

struct Replay : PhaseEnv {
    // options
    std::vector<Range> fullscreen_ranges;
    bool print_moves = false;
    bool have_fullscreen_events = false;
    // clock
    uint64_t now = 0;
    uint64_t t0 = 0;          // the log's first line (the QPC counts from two days before it)
    int minute = 0;
    bool fs_event = false;
    int fs_stream = -1;       // the game's stream, as phase_fullscreen logged it (-1: not logged)
    // session
    bool in_session = false;
    PhaseLock pl;
    uint32_t cur_num = 0, cur_den = 0;
    double kept_ppm = 0;
    double kept_hz = 0;       // the rate the host started the grid at (phase_drift_kept): exact
    double D_us = 0;          // the replayed frames' timing minus the recorded ones' (positive: earlier)
    double rec_P_s = 0;       // the recorded grid's period
    uint64_t last_drift_ns = 0;
    std::map<int, double> late_carry, last_presented;
    std::string session_label;
    Totals rec, sim;

    // PhaseEnv
    uint64_t now_ns() override { return now; }
    int64_t qpc() override { return int64_t((now - t0) / 100) + 2 * 86400ll * 10000000ll; }   // 10 MHz, two days up
    bool fullscreen() override {
        if (have_fullscreen_events && fullscreen_ranges.empty()) return fs_event;   // (given times win: the
        for (auto& r : fullscreen_ranges)                                              //  screensaver logged "on")
            if (minute >= r.from && minute < r.to) return true;
        return false;
    }
    bool fullscreen_drift() override { return true; }
    bool committed_rate(uint32_t& num, uint32_t& den) override {
        if (!cur_num) return false;
        num = cur_num;
        den = cur_den;
        return true;
    }
    bool set_rate(uint32_t num, uint32_t den) override {
        cur_num = num;
        cur_den = den;
        return true;
    }
    void save_drift(double) override {}
    // The game's stream: as logged; older logs: the busiest stream (by its usual frame rate)
    int game_stream() override {
        if (have_fullscreen_events && fs_stream >= 0) return fs_stream;
        int best = -1;
        double top = -1;
        for (int id : pl.order) {
            auto it = pl.pres_hist.find(id);
            if (it == pl.pres_hist.end() || it->second.empty()) continue;
            std::vector<double> v = it->second;
            std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
            if (v[v.size() / 2] > top) { top = v[v.size() / 2]; best = id; }
        }
        return best;
    }
    void log(const std::string& json) override {
        std::string ev = jstr(json, "event");
        if (ev == "phase_lock") {
            double mv = 0;
            jnum(json, "move_ms", mv);
            D_us -= mv * 1000;
            sim.moves[jstr(json, "why")]++;
        }
        if (print_moves && ev != "phase_error" && ev != "phase_hitch")
            std::printf("  %s  sim %s\n", clock_str().c_str(), json.c_str());
    }

    std::string clock_str() const {
        char b[16];
        uint64_t s = now / 1000000000ull % 86400;
        std::snprintf(b, sizeof b, "%02llu:%02llu:%02llu", (unsigned long long)(s / 3600), (unsigned long long)(s / 60 % 60),
                      (unsigned long long)(s % 60));
        return b;
    }

    void start_session(const std::string& label) {
        end_session();
        pl = PhaseLock{};
        cur_num = cur_den = 0;
        kept_ppm = 0;
        kept_hz = 0;
        D_us = 0;
        rec_P_s = 0;
        last_drift_ns = 0;
        late_carry.clear();
        last_presented.clear();
        rec = sim = Totals{};
        session_label = label;
        in_session = true;
    }

    void add_stream(int id, double mode_hz) {
        pl.order.push_back(id);
        if (pl.on || mode_hz <= 0) return;
        // as run_session: the kept drift, a rate whose grid passes now
        pl.qpf = 10000000;
        pl.aligned_qpc = qpc();
        double P0 = double(pl.qpf) / mode_hz * (1 + kept_ppm * 1e-6);
        uint32_t num = 0, den = 0;
        fp::rate_through(pl.qpf, P0, pl.aligned_qpc, num, den, fp::safe_max_num(pl.aligned_qpc, pl.qpf));
        if (!num || !den) return;
        pl.on = true;
        pl.P_nom = double(pl.qpf) / mode_hz;
        pl.P = P0;
        pl.P_set = double(den) / double(num) * double(pl.qpf);
        cur_num = num;
        cur_den = den;
        rec_P_s = double(den) / double(num);
        pl.start_ns = now;
        last_drift_ns = now;
    }

    // The two grids' rates differ: the replayed frames drift against the recorded ones.
    void advance_drift() {
        if (!pl.on || !rec_P_s || !last_drift_ns) return;
        double sim_P_s = pl.P_set / double(pl.qpf);
        double dt = double(now - last_drift_ns) / 1e9;
        D_us += (rec_P_s - sim_P_s) / sim_P_s * dt * 1e6;
        last_drift_ns = now;
    }

    void recorded_move(const std::string& line) {
        double mv = 0;
        jnum(line, "move_ms", mv);
        D_us += mv * 1000;
        std::string rate = jstr(line, "rate");
        unsigned long long n = 0, d = 0;
        if (std::sscanf(rate.c_str(), "%llu/%llu", &n, &d) == 2 && n) rec_P_s = double(d) / double(n);
        rec.moves[jstr(line, "why")]++;
        if (print_moves) std::printf("  %s  rec %s\n", clock_str().c_str(), line.c_str());
    }

    void client_stats(const std::string& line) {
        double sid_d = 0;
        if (!jnum(line, "stream", sid_d)) return;   // (audio: "stream":"audio")
        int sid = int(sid_d);
        double presented = 0, err = 0, target = 0, phase = 0, adjust = 0, missed = 0, drops = 0;
        bool has_pres = jnum(line, "presented", presented);
        bool has_err = jnum(line, "phase_err_ms_p50", err);
        jnum(line, "phase_target_ms", target);
        bool has_phase = jnum(line, "phase_ms_p50", phase);
        jnum(line, "phase_adjust_us", adjust);
        bool has_late = jnum(line, "flips_missed", missed);
        jnum(line, "late_drops", drops);
        double P_ms = pl.P_set > 0 ? pl.P_set / double(pl.qpf) * 1e3 : 16.68;
        double late_rec = missed + drops;
        // the same frames, D later or earlier
        bool same = std::fabs(D_us) < 1;
        double d_ms = D_us / 1000;
        auto wrap_err = [&](double e) { e = std::fmod(e + P_ms / 2, P_ms); if (e < 0) e += P_ms; return e - P_ms / 2; };
        double err_sim = same ? err : wrap_err(err + d_ms);
        double phase_sim = same ? phase : std::fmod(std::fmod(phase + d_ms, P_ms) + P_ms, P_ms);
        double late_sim = late_rec;
        if (!same && has_late && presented > 0) {
            double est = late_rec + presented * (late_frac(err_sim + target, P_ms) - late_frac(err + target, P_ms));
            est = std::max(0.0, std::min(presented, est)) + late_carry[sid];
            late_sim = std::floor(est);
            late_carry[sid] = est - late_sim;
        }
        if (has_err) {
            double adj = same ? adjust : (presented >= 10 && std::fabs(err_sim) > 0.4 ? std::lround(err_sim * 0.7 * 1000) : 0);
            if (adj != 0) phase_on_report(pl, *this, sid, adj);
        }
        PhaseStats ps;
        ps.has_presented = has_pres;
        ps.presented = presented;
        ps.has_late = has_late;
        ps.late = uint64_t(late_sim);
        ps.has_phase = has_phase;
        ps.phase_ms_p50 = phase_sim;
        phase_on_stats(pl, *this, sid, ps);
        // the game's stream: the busiest this second, during a fullscreen game
        last_presented[sid] = presented;
        bool busiest = true;
        for (auto& [id, p] : last_presented)
            if (id != sid && (p > presented || (p == presented && id < sid))) busiest = false;   // (a tie: the first)
        if (fullscreen() && busiest && presented >= 20 && has_err) {
            auto spare = [&](double e) { double x = std::fmod(e + target, P_ms); return x < 0 ? x + P_ms : x; };
            rec.game_secs++; sim.game_secs++;
            rec.slack_ms += spare(err); sim.slack_ms += spare(err_sim);
            rec.late += late_rec; sim.late += late_sim;
        }
    }

    void end_session() {
        if (!in_session) return;
        in_session = false;
        auto line = [](const char* who, const Totals& t) {
            int n = 0;
            std::string kinds;
            for (auto& [k, v] : t.moves) { n += v; kinds += " " + k + "=" + std::to_string(v); }
            std::printf("  %s: %d moves (%s )", who, n, kinds.c_str());
            if (t.game_secs > 0)
                std::printf("; in game %.0f min: game monitor waits %.2f ms for its refresh on average, %.2f late frames/s",
                            t.game_secs / 60, t.slack_ms / t.game_secs, t.late / t.game_secs);
            std::printf("\n");
        };
        std::printf("session %s\n", session_label.c_str());
        line("recorded", rec);
        line("replayed", sim);
    }

    void feed(const std::string& l) {
        std::string ts = jstr(l, "ts");
        if (ts.empty() || !parse_ts(ts, now, minute)) return;
        if (!t0) t0 = now;
        std::string ev = jstr(l, "event");
        std::string kind = jstr(l, "kind");
        if (ev == "connect") { start_session(ts.substr(0, 19) + " " + jstr(l, "session")); return; }
        if (!in_session) return;
        if (ev == "session_end") { end_session(); return; }
        if (ev == "phase_fullscreen") {
            have_fullscreen_events = true;
            fs_event = jstr(l, "on") == "true";
            double g = -1;
            fs_stream = jnum(l, "stream", g) ? int(g) : -1;
        }
        advance_drift();
        if (ev == "phase_drift_kept") { jnum(l, "drift_ppm", kept_ppm); jnum(l, "hz", kept_hz); }
        else if (ev == "stream") {
            double id = 0;
            jnum(l, "stream", id);
            std::string cm = jstr(l, "client_mode");   // "2560x1440@59951" (mHz)
            size_t at = cm.find('@');
            // the monitor's exact rate: the kept drift's starting rate tells it (the log's modes are rounded)
            double hz = kept_hz > 0 ? kept_hz * (1 + kept_ppm * 1e-6) : at == std::string::npos ? 0 : std::atof(cm.c_str() + at + 1) / 1000;
            add_stream(int(id), hz);
        } else if (ev == "phase_lock") recorded_move(l);
        else if (kind == "client_stream") client_stats(l);
        if (pl.on) phase_step(pl, *this, false);
    }
};

std::vector<Range> parse_ranges(const std::string& s) {
    std::vector<Range> v;
    size_t p = 0;
    while (p < s.size()) {
        size_t e = s.find(',', p);
        std::string r = s.substr(p, e == std::string::npos ? std::string::npos : e - p);
        int h1, m1, h2, m2;
        if (std::sscanf(r.c_str(), "%d:%d-%d:%d", &h1, &m1, &h2, &m2) == 4) v.push_back({h1 * 60 + m1, h2 * 60 + m2});
        if (e == std::string::npos) break;
        p = e + 1;
    }
    return v;
}

}  // namespace

int main(int argc, char** argv) {
    Replay r;
    std::vector<std::string> files;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--fullscreen" && i + 1 < argc) r.fullscreen_ranges = parse_ranges(argv[++i]);
        else if (a == "--moves") r.print_moves = true;
        else if (a == "-h" || a == "--help") {
            std::printf("usage: phase-replay [--fullscreen HH:MM-HH:MM,...] [--moves] host-....jsonl...\n");
            return 0;
        } else files.push_back(a);
    }
    if (files.empty()) { std::fprintf(stderr, "phase-replay: no log given (--help)\n"); return 2; }
    for (auto& f : files) {
        std::ifstream in(f);
        if (!in) { std::fprintf(stderr, "phase-replay: can't read %s\n", f.c_str()); return 1; }
        for (std::string l; std::getline(in, l);) r.feed(l);
    }
    r.end_session();
    return 0;
}
