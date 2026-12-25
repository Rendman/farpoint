// The host's log (Linux and Windows hosts). With a log directory, every line goes to a zstd-compressed
// file there, stamped with the time, and only the events (lines with "event": connects, errors, warnings,
// session ends) go to stdout too: the journal on Linux, host.log on Windows. The per-second stats ("kind"
// lines) and the client's phase-lock steps go only to the file, which keeps them at full detail for weeks:
//   <dir>/host-2026-12-04T05-33-01.jsonl.zst    one file per day and per host start; zstdcat / zstdgrep read it
// Files older than the kept days are deleted. A stream's stats line without any activity (no frames, no
// packets, no losses or errors) is written once, with "idle":true; that stream's next idle lines are left out
// and its next active line says how many with "idle_skipped". Without a directory every line goes to stdout,
// unchanged (a host run by hand or by the bench scripts).
#pragma once

#include "farpoint_time.h"

#include <zstd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#ifndef _WIN32
#include <grp.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fp {

class HostLog {
public:
    static constexpr int kDefaultDays = 30;

    // Starts writing to dir (created if missing). False (why set) leaves every line on stdout.
    bool open(const std::string& dir, int keep_days, std::string* why) {
        std::lock_guard<std::mutex> l(m_);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) { if (why) *why = "cannot create " + dir + ": " + ec.message(); return false; }
        cctx_ = ZSTD_createCCtx();
        if (!cctx_) { if (why) *why = "zstd"; return false; }
        ZSTD_CCtx_setParameter(cctx_, ZSTD_c_compressionLevel, 9);
        dir_ = dir;
        keep_days_ = keep_days > 0 ? keep_days : kDefaultDays;
        if (!open_file(std::time(nullptr), why)) { ZSTD_freeCCtx(cctx_); cctx_ = nullptr; return false; }
        return true;
    }

    // Stamp stdout's lines with the time too (Windows' host.log; the journal has its own).
    void stamp_stdout(bool on) { std::lock_guard<std::mutex> l(m_); stamp_stdout_ = on; }

    std::string path() { std::lock_guard<std::mutex> l(m_); return path_; }

    // One JSON object, without the newline.
    void line(const std::string& json) {
        std::lock_guard<std::mutex> l(m_);
        auto now = std::chrono::system_clock::now();
        std::string ts = stamp(now);
        if (!f_) { to_stdout(json, ts); return; }
        bool stats = json.rfind("{\"kind\":", 0) == 0;
        bool phase = json.rfind("{\"event\":\"phase_adjust\"", 0) == 0;
        if (!stats && !phase) to_stdout(json, ts);
        if (json.rfind("{\"event\":\"connect\"", 0) == 0) idle_.clear();   // a new session's streams
        std::string body = json;
        if (stats) {
            int idle = idle_line(json);
            if (idle >= 0) {
                Idle& s = idle_[field(json, "kind") + "/" + field(json, "stream") + "/" + field(json, "output")];
                if (idle == 1) {
                    if (s.idle) { s.skipped++; return; }
                    s.idle = true;
                    s.skipped = 0;
                    body = add(json, "\"idle\":true");
                } else {
                    if (s.idle && s.skipped) body = add(json, "\"idle_skipped\":" + std::to_string(s.skipped));
                    s.idle = false;
                    s.skipped = 0;
                }
            }
        }
        std::time_t t = std::chrono::system_clock::to_time_t(now);
        if (day(t) != day_) {   // midnight: a new file
            finish();
            open_file(t, nullptr);
            if (!f_) { to_stdout(json, ts); return; }
        }
        std::string out = stamped(body, ts) + "\n";
        compress(out.data(), out.size(), ZSTD_e_continue);
        // Events reach the disk at once; stats every few seconds (a crash loses at most those).
        auto mono = std::chrono::steady_clock::now();
        if (!stats || mono - last_flush_ >= std::chrono::seconds(5)) {
            compress(nullptr, 0, ZSTD_e_flush);
            last_flush_ = mono;
        }
    }

    // Ends the file (a complete zstd frame). Lines after this go to stdout.
    void close() {
        std::lock_guard<std::mutex> l(m_);
        finish();
        if (cctx_) { ZSTD_freeCCtx(cctx_); cctx_ = nullptr; }
    }

    // ---- for tests
    // 1: no activity, 0: activity, -1: not a stream's stats line.
    static int idle_line(const std::string& json) {
        std::string kind = field(json, "kind");
        std::vector<const char*> counters;
        if (kind == "\"host_stream\"") counters = {"frames_in", "encoded", "packets", "send_errors"};
        else if (kind == "\"client_stream\"" && field(json, "stream") == "\"audio\"")
            counters = {"received", "lost", "decode_errors", "late_dropped", "overflow", "jumps", "resyncs"};
        else if (kind == "\"client_stream\"")
            counters = {"rx_frames", "decoded", "presented", "lost", "incomplete", "late_drops", "decode_errors",
                        "auth_fail", "plain_dropped", "queue_overflow", "keyreqs", "flips_missed"};
        else return -1;
        bool any = false;
        for (const char* c : counters) {
            std::string v = field(json, c);
            if (v.empty()) continue;
            any = true;
            if (std::strtod(v.c_str(), nullptr) != 0) return 0;
        }
        return any ? 1 : -1;
    }

    // A field's raw value ("abc" with its quotes, 12.5), "" if absent. Values without commas only.
    static std::string field(const std::string& json, const std::string& name) {
        std::string key = "\"" + name + "\":";
        size_t p = json.find(key);
        if (p == std::string::npos) return "";
        p += key.size();
        size_t e = json.find_first_of(",}", p);
        return json.substr(p, e == std::string::npos ? std::string::npos : e - p);
    }

private:
    struct Idle { bool idle = false; unsigned long long skipped = 0; };

    static std::string add(const std::string& json, const std::string& kv) {
        return json.substr(0, json.size() - 1) + "," + kv + "}";
    }

    static std::string day(std::time_t t) {
        std::tm tm = local_tm(t);
        char b[16];
        std::strftime(b, sizeof b, "%Y-%m-%d", &tm);
        return b;
    }

    static std::string stamp(std::chrono::system_clock::time_point now) { return wall_stamp(now); }

    void to_stdout(const std::string& json, const std::string& ts) {
        std::fprintf(stdout, "%s\n", (stamp_stdout_ ? stamped(json, ts) : json).c_str());
        std::fflush(stdout);
    }

    bool open_file(std::time_t t, std::string* why) {
        std::tm tm = local_tm(t);
        char b[32];
        std::strftime(b, sizeof b, "%Y-%m-%dT%H-%M-%S", &tm);
        std::string base = (std::filesystem::path(dir_) / ("host-" + std::string(b))).string();
        std::string p = base + ".jsonl.zst";
        std::error_code ec;
        for (int n = 2; std::filesystem::exists(p, ec); n++) p = base + "-" + std::to_string(n) + ".jsonl.zst";
        f_ = std::fopen(p.c_str(), "wb");
        if (!f_) { if (why) *why = "cannot write " + p; return false; }
        readable_by_admins(p);
        path_ = p;
        day_ = day(t);
        ZSTD_CCtx_reset(cctx_, ZSTD_reset_session_only);
        last_flush_ = std::chrono::steady_clock::now();
        prune();
        return true;
    }

    void finish() {
        if (!f_) return;
        compress(nullptr, 0, ZSTD_e_end);
        std::fclose(f_);
        f_ = nullptr;
    }

    void compress(const void* data, size_t size, ZSTD_EndDirective mode) {
        ZSTD_inBuffer in{data, size, 0};
        char buf[16384];
        for (;;) {
            ZSTD_outBuffer out{buf, sizeof buf, 0};
            size_t left = ZSTD_compressStream2(cctx_, &out, &in, mode);
            if (ZSTD_isError(left)) return;
            if (out.pos) std::fwrite(buf, 1, out.pos, f_);
            if (mode == ZSTD_e_continue ? in.pos == in.size : left == 0) break;
        }
        if (mode != ZSTD_e_continue) std::fflush(f_);
    }

    // Linux: mode 0640, group wheel (Arch, Fedora) or adm (Debian, Ubuntu), the groups that read the
    // system logs: the machine's admins read them without sudo, other local users don't (peers' addresses
    // and names). Windows: the state folder's own permissions (SYSTEM and Administrators).
    static void readable_by_admins(const std::string& path) {
#ifndef _WIN32
        static const gid_t gid = [] {
            for (const char* name : {"wheel", "adm"})
                if (const group* g = getgrnam(name)) return g->gr_gid;
            return gid_t(-1);
        }();
        if (gid != gid_t(-1) && chown(path.c_str(), uid_t(-1), gid) != 0) { /* keep root's group */ }
        chmod(path.c_str(), 0640);
#else
        (void)path;
#endif
    }

    // Deletes host-*.jsonl.zst files last written more than keep_days ago.
    void prune() {
        namespace fs = std::filesystem;
        std::error_code ec;
        auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24) * keep_days_;
        for (const auto& e : fs::directory_iterator(dir_, ec)) {
            std::string name = e.path().filename().string();
            if (name.rfind("host-", 0) != 0 || name.size() < 10 || name.substr(name.size() - 10) != ".jsonl.zst") continue;
            if (e.path().string() == path_) continue;
            std::error_code e2;
            auto when = fs::last_write_time(e.path(), e2);
            if (!e2 && when < cutoff) fs::remove(e.path(), e2);
            else readable_by_admins(e.path().string());   // files from a host that made them root-only
        }
    }

    std::mutex m_;
    ZSTD_CCtx* cctx_ = nullptr;
    FILE* f_ = nullptr;
    std::string dir_, path_, day_;
    int keep_days_ = kDefaultDays;
    bool stamp_stdout_ = false;
    std::chrono::steady_clock::time_point last_flush_;
    std::map<std::string, Idle> idle_;
};

// The process's log (never destroyed: threads may still log while the process exits).
inline HostLog& host_log() {
    static HostLog* l = new HostLog;
    return *l;
}

}  // namespace fp
