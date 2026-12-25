// Phase lock of the Windows host's virtual monitors: the decisions, apart from Windows (portable: the
// host and tools/phase-replay, which replays recorded sessions through it). The host gives it the
// client's reports (phase_on_report, phase_on_stats) and calls phase_step about every 10 ms; PhaseEnv is
// everything it needs from the outside: the clock, the QPC, a fullscreen game in front, the refresh rate
// (read and set), saving a client's drift, and the log.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace fp {

// rate_through: the rate (num / den Hz) whose grid passes QPC tick T, with a period as close to P ticks as T
// allows. qpf: QPC ticks per second. The closest fraction within the bounds (continued fraction of
// qpf * k / T, k = T / P refreshes). (Windows' grid: see idd_client.h.)
inline void rate_through(int64_t qpf, double P, int64_t T, uint32_t& num, uint32_t& den, uint64_t max_num = 0xFFFFFFFFu,
                         uint64_t max_den = 0xFFFFFFFFu) {
    int64_t k = std::llround(double(T) / P);
    if (k < 1) k = 1;
    // hz = qpf * k / T exactly: the convergents of p / q.
    unsigned __int128 p = (unsigned __int128)qpf * (unsigned __int128)k, q = (unsigned __int128)T;
    uint64_t h0 = 0, h1 = 1, k0 = 1, k1 = 0;   // convergents h/k
    while (q) {
        unsigned __int128 a = p / q, r = p % q;
        unsigned __int128 h2 = a * h1 + h0, k2 = a * k1 + k0;
        if (h2 > max_num || k2 > max_den) {
            // the largest semiconvergent that still fits
            unsigned __int128 am = h1 ? (max_num - h0) / h1 : a, bk = k1 ? (max_den - k0) / k1 : a;
            unsigned __int128 t = std::min(std::min(am, bk), a);
            if (t * 2 >= a && t > 0) { h1 = uint64_t(t * h1 + h0); k1 = uint64_t(t * k1 + k0); }
            break;
        }
        h0 = h1; h1 = uint64_t(h2); k0 = k1; k1 = uint64_t(k2);
        p = q; q = r;
    }
    num = uint32_t(h1);
    den = uint32_t(k1);
}
// The largest numerator that keeps Windows' grid arithmetic exact for a day from now (and beyond 2^32: none).
inline uint64_t safe_max_num(int64_t qpc_now, int64_t qpf) {
    uint64_t m = (1ull << 62) / uint64_t(qpc_now + 86400ll * qpf);
    return std::min<uint64_t>(m, 0xFFFFFFFFu);
}

}  // namespace fp

// What the phase lock needs from the host (or a replay).
struct PhaseEnv {
    virtual ~PhaseEnv() = default;
    virtual uint64_t now_ns() = 0;                               // monotonic
    virtual int64_t qpc() = 0;                                   // the grid's clock (PhaseLock::qpf ticks a second)
    virtual bool fullscreen() = 0;                               // a fullscreen game or presentation in front
    virtual bool fullscreen_drift() = 0;                         // moves allowed during one (--no-fullscreen-drift)
    virtual bool committed_rate(uint32_t& num, uint32_t& den) = 0;   // the first stream's rate as Windows set it
    virtual bool set_rate(uint32_t num, uint32_t den) = 0;       // every stream's monitor (a mode change)
    virtual void save_drift(double ppm) = 0;                     // this client's drift, for its next session
    virtual int game_stream() = 0;                               // the stream showing the fullscreen game (-1: unknown)
    virtual void log(const std::string& json) = 0;               // one event line
};

inline void plog(PhaseEnv& env, const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    env.log(buf);
}

// Phase lock (virtual monitors): the Windows counterpart of the Linux host's FARPOINT_IOC_ADJUST_PHASE. The
// client asks each second (PHASE adjust_us, 0.7 of its median error) to move a stream's frames so they reach
// it a set margin before its monitor's refresh. Windows composes the virtual monitors on a grid fixed by
// their refresh rate (see fp::rate_through), all on one grid: the host moves it by giving every monitor a
// new rate whose grid passes the corrected point (a mode change), aligned to the first stream. How far the
// grid drifted between two corrections is the rate difference between this PC's clock and the client
// monitor's: the rate estimate takes it in, so corrections grow rare.
// A mode change cancels whatever the user is dragging (the window snaps back) and can upset a fullscreen
// game, so the grid moves freely only in the session's first kAlignNs (while its monitors are being set up
// anyway). The clocks still drift apart afterwards (a test PC: 73 ppm, the grid swept a whole refresh every
// 3.8 minutes; while it passed the client's deadline frames came a refresh late or were dropped: the
// pointer lagged in waves, 2026-12-07). So after the window the grid moves again when the error passes
// a threshold ("late"/"spare": the grid only, see below), or once the drift is measured ("drift": the rate
// too, so the next move is far off), at least kMoveGapNs after the last move, never while a mouse button is held (a drag) or
// a fullscreen game or presentation runs. Its 73 ppm moves 4.4 ms a minute: a phase move or two comes
// before the measurement (kDriftMinSpanS) is ready. The drift comes from the client's phase (time from a frame's arrival
// to its monitor's next refresh, STATS phase_ms_p50), not from its error: the error is measured against a
// margin the client keeps adapting (4 -> 8 ms within seconds), which read as drift made the first try
// (rate from error / time) correct every minute with estimates from -56 to +93 ppm (dev laptop, Wi-Fi,
// 2026-12-07). The slope is Theil-Sen (median of pairwise slopes, robust against the jitter's outliers)
// over the unwrapped phase; a track too short or too scattered corrects no rate.
// After the window the grid moves only for lateness, not for a falling margin: with no late frames the
// client lowers its margin 0.25 ms every 10 s (to its 2 ms floor), and chasing it moved the grid every 2-3
// minutes, once onto a margin too thin for the link (2-3 late frames a second for 30 s, 2026-12-08).
// So a move comes when a stream's error is under -kLateUs (frames about to come late), or over kSpareUs for
// every stream (that much latency to spare), and it leaves kCushionUs over the margin. The client's second
// monitor sends frames only when its picture changes: its last error (moved along with each move) is kept
// kKnownNs, so a move for the first monitor doesn't push it into lateness (a -4.6 then +5.6 ms ping-pong,
// 2026-12-08). A "late" move needs frames the client counted late (kLateEvidenceFrames in kLateEvidenceNs),
// whatever the frame rate: a margin that merely rose after one stray late frame moved the grid three times
// in 15 minutes of desktop work with nothing late, and a 30 fps floor (meant to keep a quiet monitor's noisy
// error from moving the grid, 2026-12-08) left a 17 fps monitor missing 1.7 refreshes a second untouched
// (2026-12-12). The grid is placed for the leading stream only (the first not quiet, below); the others'
// last errors (kKnownNs) still bound a spare move. Placing every reporting stream on or past its target
// (2026-12-12) made a third more moves over five recorded sessions with no less waiting (tools/phase-replay,
// 2026-12-24).
// A fullscreen game took the screen before the drift was measured (then 90 s) and kept it for hours: no rate
// correction all evening, a stutter wave every 7 minutes (Fallout 76, 38 ppm, 2026-12-11). So:
// each client's drift is kept (<state>\drift, by key fingerprint, after every drift correction) and the
// next session starts at that rate; and while a fullscreen game runs a drift correction may still come
// (no phase-only move; but see below), at most every kFullscreenGapNs, unless --no-fullscreen-drift. The same pair
// measured 59-68 ppm on 2026-12-08 and 38 ppm on 2026-12-11: the kept rate starts close, the fit finishes.
// A residual too small for a drift correction still walks the grid into the deadline: 2 ppm left after two
// fullscreen corrections moved the phase 0.65 ms every 5 minutes, 8.8 -> 2.2 ms in 50 minutes, toward a
// slow wave of late frames once every ~2 hours, with lateness moves barred (2026-12-12). So during a
// fullscreen game a "late" move may come too (same gap), and it takes along any drift the fit has measured
// tightly (scatter at most kDriftTightMs), however small, so the same wave doesn't come back.
// The errors are modulo a refresh: averaged on the circle, and one well under 0 counts as late only when the
// client counted late frames (else it is spare time, a refresh over; see kSpareWrapUs). In a fullscreen game a "late" move
// needs late frames too, and a "spare" move (latency to win back) is allowed, under the same gap.
// A late move put the first monitor 1.5 ms over its margin to rescue the second: the game's frame
// times jitter more than that, about 10 frames a second came late, latency swung 11-27 ms, and the
// gap kept it so; the user gave up on the session two minutes later (Fallout 76, 2026-12-16). So a late
// move leaves the same cushion as a spare one; a move after which the client counts clearly more late
// frames (kUndoFrames in the kLateEvidenceNs after it settles, over twice as many as before it) is
// undone at once, whatever the gap, and then nothing but a drift correction moves the grid for
// kFullscreenGapNs. And the late evidence must span kLateEvidenceSecs seconds: one hitch of the game
// (its server connection dropping) sends a burst in one or two.
constexpr uint64_t kFullscreenGapNs = 600000000000ull;
constexpr uint64_t kLateEvidenceNs = 10000000000ull;   // late frames counted over this long...
constexpr uint64_t kLateEvidenceFrames = 3;            // ...at least this many: frames really came late
constexpr uint64_t kLateEvidenceSecs = 3;              // ...in at least this many different seconds
constexpr uint64_t kUndoSettleNs = 3000000000ull;      // after a move: the mode change's own hiccup passes
constexpr uint64_t kUndoFrames = 20;
// A game hitch (Fallout 76 halving its frame rate for a few seconds while loading) skews the client's
// error for those seconds: it read 4.9 ms late with the frames on time, the late move it caused put the
// game's monitor right on its refresh (about 18 late frames a second), the undo's window fell inside the
// same hitch and saw nothing worse, and the gap held it for 10 minutes (2026-12-18). So a stream's
// reports and late frames don't count while its frame rate is under kHitchRatio of its usual (median of
// the last kHitchWindow seconds, if that is at least kHitchMinFps) and for kHitchHoldNs after; and a
// stream at kHitchMinFps or more with frames late in kRescueSecs of the last kLateEvidenceNs seconds, at
// least kRescueFrames, may move the grid ("rescue") past every gap but the settling after a move, at most
// every kRescueGapNs. A rescue that leaves that stream's error as late as before (by kLateUs) shows the
// lateness isn't the grid's: Fallout 76 read 6 ms late through six rescues in 12 minutes, each a correct
// move and each a mode change for nothing (2026-12-19). Then no move for lateness ("late" or rescue) for
// kFullscreenGapNs while a stream reads late (logs phase_rescue_futile); spare moves go on.
// One grid serves both of a client's monitors, and the client's two monitors refresh up to 13 ms apart
// (random per power-on): no grid position suits both. Keeping the second monitor (a still desktop, a few
// frames a second) from ever being late made the game's frames wait 9-14 ms for a 2 ms target, 7-12 ms of
// input lag most of an afternoon (a test PC, 2026-12-19). So a stream whose usual frame rate (median of
// its last kHitchWindow STATS seconds) is under kQuietRatio of the busiest stream's, when that one shows
// at least kHitchMinFps, is "quiet": the grid is placed for the others only, and its late frames count
// for nothing (no "late" move, rescue or undo for it). A late frame on a still desktop doesn't show; a
// window moved there lags a frame. Logs phase_priority when the set changes.
// The busiest stream's rate here is its highest usual rate in the last kQuietRefNs: judged against the
// game's rate of the moment, the second monitor counted again 74 times in 7 hours, mostly when the game
// itself dropped (loading, a busy scene: under kHitchMinFps, or down near the second monitor's 20-30 fps),
// and while it counted, its lateness moved the grid for it (a test PC, 2026-12-20). Both monitors dipping
// together on a loading screen once swapped the lead and sent a "late" move to the second monitor
// (2026-12-21); a slow second moves nothing now (kSteadyRatio).
constexpr double kQuietRatio = 0.5;
constexpr double kBusyRatio = 0.75;   // a quiet stream counts again over this (no flapping at kQuietRatio)
constexpr uint64_t kQuietRefNs = 300000000000ull;
// With the game's monitor alone setting the grid, its client's own margin (2-8 ms, rising after late
// frames and decaying after) became the thing the grid followed: spare, late, spare in two minutes on a
// desktop, a move (and maybe a hitch) each time (2026-12-19). So a "spare" move needs the spare time in
// every report for kSpareHoldNs, and none comes within kFullscreenGapNs of a move for lateness.
constexpr uint64_t kSpareHoldNs = 120000000000ull;
constexpr double kHitchRatio = 0.8;
constexpr size_t kHitchWindow = 30;
constexpr double kHitchMinFps = 30;
constexpr uint64_t kHitchHoldNs = 3000000000ull;
constexpr uint64_t kRescueFrames = 50;
constexpr uint64_t kRescueSecs = 8;
constexpr uint64_t kRescueGapNs = 60000000000ull;
// Without late frames, an error under -kSpareWrapUs is spare time, a refresh over: the frames come after
// a refresh, not before it, and wait for the next. A late frame needs the arrival within the client's margin
// (2 ms or more) of its refresh; -6 ms read "late" with nothing late counted for 15 minutes, while the
// game's frames waited 12.7 ms (5 ms more latency; only -6.34 and below counted as spare then; a test PC,
// 2026-12-23).
constexpr double kSpareWrapUs = 3500;
// A fullscreen game under kSteadyRatio of its own usual rate lately (kQuietRefNs; loading screens and
// menus at 15-25 fps in a 60 fps game) shows its frames off their usual time: the error reads a few ms
// either way (Fallout 76: -2.5 ms steady at 21 fps, +4 at 60 the moment after; a test PC, 2026-12-23) and
// says nothing about the grid. So during a fullscreen game a series with such a second moves nothing, and
// the drift track skips it. Its own rate: a game capped at 30 fps is no slower than usual. A desktop's few
// frames do land on the grid.
constexpr double kSteadyRatio = 0.6;
constexpr double kTwoPi = 6.283185307179586;
constexpr double kDriftMinSpanS = 300;
constexpr double kRateStepPpm = 2;                     // a move changing the rate more starts a new drift track
constexpr double kDriftKeepMaxPpm = 300;
constexpr uint64_t kAlignNs = 20000000000ull;
constexpr double kDriftTightMs = 0.5;
constexpr double kLateUs = 1500;
constexpr double kSpareUs = 7000;
// A move leaves this over the client's margin: at 1.5 ms over its lowest margin (2 ms) a game's frame-time
// spikes came late 0.7 times a second, and the next "late" move took the latency back 10 minutes later
// (Fallout 76: 16 -> 11 -> 16 ms, a blip each way, 2026-12-12); for late moves too since 2026-12-16 (above).
constexpr double kCushionUs = 3000;
// A spare move leaves more: the game's phase wanders a few ms over 20 minutes, and spare moves down to
// kCushionUs were given back by a rescue or "late" move 20 minutes later (twice in an afternoon; one made
// 319 frames late and was undone, a test PC, 2026-12-20). kSpareUs keeps a spare move at least 2.5 ms.
constexpr double kSpareCushionUs = 4500;
constexpr uint64_t kKnownNs = 300000000000ull;
constexpr uint64_t kMoveGapNs = 30000000000ull;
constexpr double kDriftMinPpm = 15;
constexpr double kDriftMaxScatterMs = 1.5;

struct PhaseLock {
    bool on = false;
    int64_t qpf = 0;
    double P = 0;                  // the client monitor's refresh period estimate, QPC ticks
    double P_set = 0;              // the grid's period now
    double P_nom = 0;              // the client monitor's nominal period (its modeline), QPC ticks
    uint64_t fullscreen_ns = 0;    // the last drift correction during a fullscreen game (mono)
    uint64_t changed_ns = 0;       // last rate change (mono): reports from before it (+ settling) are stale
    int64_t aligned_qpc = 0;       // when the grid was last put on target
    int corrections = 0;
    struct Series {
        std::vector<double> errs_us;   // a stream's consecutive errors (its PHASE reports) since the last change settled
        uint64_t last_ns = 0;          // the latest report's arrival (a gap over 3 s starts the series again)
        bool unsteady = false;         // a second of it was a game's slow frames (see kSteadyRatio): no move by it
    };
    std::map<int, Series> series;  // by stream
    struct Known { double err_us; uint64_t ns; };
    std::map<int, Known> known;    // each stream's last mean error (less the moves since), by stream
    std::map<int, double> fps;     // each stream's frames presented in its last STATS second
    struct LateSec { uint64_t ns; uint64_t n; };
    std::map<int, std::vector<LateSec>> late_secs;   // each stream's late frames per STATS second (last kLateEvidenceNs)
    struct Pt { double t_s, ph_ms; };
    std::vector<Pt> track;         // the first stream's phase each second (STATS) since the last rate change
    double track_shift_ms = 0;     // the phase moves since then (added to new points: the track stays continuous)
    uint64_t start_ns = 0;         // when the session's streams started (the alignment window)
    uint64_t logged_ns = 0;        // last phase_error log line
    // Undoing a move that made things worse (see kUndoFrames)
    double last_move_us = 0;       // the last move (its error), to move back by
    uint64_t watch_until_ns = 0;   // late frames counted after the last move until then (0: not watching)
    uint64_t late_before = 0;      // late frames (all streams) in the kLateEvidenceNs before it
    uint64_t late_after = 0;       // late frames (all streams) since it settled
    uint64_t undone_ns = 0;        // the last undo (mono): only drift corrections for kFullscreenGapNs
    std::map<int, std::vector<double>> pres_hist;   // each stream's frames presented per STATS second (kHitchWindow)
    std::map<int, uint64_t> hitch_until;            // each stream's hitch (mono): its reports don't count till then
    uint64_t hitch_logged_ns = 0;
    uint64_t rescue_ns = 0;        // the last rescue move (mono)
    double rescue_err_us = 0;      // the late stream's error that rescue moved for
    uint64_t futile_until_ns = 0;  // a rescue changed nothing: no move for lateness until then (now_ns clock)
    std::set<int> quiet;           // streams the grid isn't placed for (see kQuietRatio)
    std::map<int, std::vector<std::pair<uint64_t, double>>> usual_hist;   // each stream's usual fps (mono), last kQuietRefNs
    std::vector<std::pair<uint64_t, double>> top_hist;   // the busiest stream's usual frame rate (mono, fps), last kQuietRefNs
    int track_stream = -1;         // the stream the drift track follows (the first not quiet)
    uint64_t spare_since_ns = 0;   // spare time in every report since then (see kSpareHoldNs; 0: not now)
    uint64_t late_move_ns = 0;     // the last move for lateness ("late" or rescue)
    std::vector<int> order;        // the session's streams in order (the first not quiet leads)
    uint64_t fs_checked_ns = 0;    // a fullscreen game and its stream, looked at each second
    bool fs_on = false;
    int game = -1;
};

// A PHASE report: the client asks to move stream id's frames by adjust_us (0.7 of its median error).
inline void phase_on_report(PhaseLock& pl, PhaseEnv& env, int id, double adjust_us) {
    // (the client asks for 0.7 of its error; reports from before a change has settled are stale)
    if (pl.on && env.now_ns() >= pl.changed_ns + 2500000000ull) {
        uint64_t now = env.now_ns();
        PhaseLock::Series& ser = pl.series[id];
        if (now < pl.hitch_until[id]) { ser.errs_us.clear(); ser.unsteady = false; return; }   // a hitch skews it (see kHitchRatio)
        if (now - ser.last_ns > 3000000000ull) { ser.errs_us.clear(); ser.unsteady = false; }
        ser.last_ns = now;
        ser.errs_us.push_back(adjust_us / 0.7);
    }
}

// A STATS report's fields the phase lock reads (each second, each stream).
struct PhaseStats {
    bool has_presented = false;
    double presented = 0;       // frames shown this second
    bool has_late = false;
    uint64_t late = 0;          // flips_missed + late_drops
    bool has_phase = false;
    double phase_ms_p50 = 0;    // arrival to the next refresh
};

// The stream the grid is placed for: a fullscreen game's, unless quiet; else the first not quiet.
inline int lead_stream(const PhaseLock& pl, const std::set<int>& quiet) {
    if (pl.fs_on && pl.game >= 0 && !quiet.count(pl.game) &&
        std::find(pl.order.begin(), pl.order.end(), pl.game) != pl.order.end())
        return pl.game;
    for (int id : pl.order)
        if (!quiet.count(id)) return id;
    return -1;
}

inline void phase_on_stats(PhaseLock& pl, PhaseEnv& env, int sid, const PhaseStats& m) {
    // The first stream's phase for the drift estimate (seconds with enough frames, after a change settled).
    uint64_t now = env.now_ns();
    if (m.has_presented) {
        double pres = m.presented;
        pl.fps[sid] = pres;
        auto& h = pl.pres_hist[sid];   // a hitch: well under the usual frame rate (see kHitchRatio)
        if (h.size() >= kHitchWindow / 2) {
            std::vector<double> sorted_h = h;
            std::nth_element(sorted_h.begin(), sorted_h.begin() + sorted_h.size() / 2, sorted_h.end());
            double usual = sorted_h[sorted_h.size() / 2];
            auto& uh = pl.usual_hist[sid];
            uh.push_back({now, usual});
            while (!uh.empty() && now - uh.front().first > kQuietRefNs) uh.erase(uh.begin());
            if (usual >= kHitchMinFps && pres < kHitchRatio * usual) {
                if (now >= pl.hitch_until[sid] && now - pl.hitch_logged_ns >= 10000000000ull) {
                    pl.hitch_logged_ns = now;
                    plog(env, "{\"event\":\"phase_hitch\",\"stream\":%d,\"fps\":%.0f,\"usual\":%.0f}", sid, pres, usual);
                }
                pl.hitch_until[sid] = now + kHitchHoldNs;
            }
        }
        h.push_back(pres);
        if (h.size() > kHitchWindow) h.erase(h.begin());
    }
    bool hitch = now < pl.hitch_until[sid];
    // A fullscreen game's slow second: its phase says nothing about the grid (see kSteadyRatio). This
    // second's PHASE report came just before this line: its series moves nothing; no drift track either.
    double own = 0;   // this stream's highest usual rate lately
    for (auto& [t, f] : pl.usual_hist[sid]) own = std::max(own, f);
    bool slow = m.has_presented && pl.fs_on && own >= kHitchMinFps && m.presented < kSteadyRatio * own;
    if (slow) {
        auto it = pl.series.find(sid);
        if (it != pl.series.end()) it->second.unsteady = true;
    }
    if (m.has_late) {   // frames that came late: the evidence a "late" move needs
        auto& v = pl.late_secs[sid];
        uint64_t n = m.late;
        v.push_back({now, hitch ? 0 : n});   // (a hitch's are the game's own)
        while (!v.empty() && now - v.front().ns > kLateEvidenceNs) v.erase(v.begin());
        // after a move: is it worse? (see kUndoFrames)
        if (pl.watch_until_ns && now >= pl.changed_ns + kUndoSettleNs && now <= pl.watch_until_ns && !pl.quiet.count(sid))
            pl.late_after += n;
    }
    int lead = lead_stream(pl, pl.quiet);   // the drift track follows the stream the grid is placed for
    if (lead != pl.track_stream) {   // another stream's phase: another offset, a fresh track
        pl.track_stream = lead;
        pl.track.clear();
        pl.track_shift_ms = 0;
    }
    if (pl.on && lead >= 0 && sid == lead &&
        m.presented >= 20 && !hitch && !slow && now >= pl.changed_ns + 2500000000ull && m.has_phase)
    {
        pl.track.push_back({double(now) / 1e9, m.phase_ms_p50 + pl.track_shift_ms});
        if (pl.track.size() > 600) pl.track.erase(pl.track.begin());   // the last 10 minutes
    }
}

// One phase-lock step (control loop). The client's per-second error is noisy (network jitter, its margin
// adapting), and each move is a mode change: the grid moves only when the first stream has three reports
// since the last change and the move they ask for is over 1.5 ms (the client stops reporting under 0.4 ms).
// The client's monitors don't refresh in step, but Windows composes every virtual monitor on one grid: the
// move is chosen so that no stream misses its refresh (a miss costs a whole refresh), the one with the
// least time to spare landing on its target and the others with some to spare, as little as can be.
// The drift since the last change: slope of the first stream's phase (ppm; positive: frames arrive ever
// earlier, the grid's period is short of the client's). False if the track is under 60 points or
// kDriftMinSpanS, or scattered (median distance from the line) over kDriftMaxScatterMs. A game's phase
// steps when its load changes (Fallout 76 at 20 fps for 20 s, then 5 ms later at 60 fps): over a 90 s
// track that read as 74 and 77 ppm, with the true drift 58 and 0 (2026-12-12), hence the longer span.
inline bool drift_fit(const PhaseLock& pl, double P_ms, double& ppm, double& scatter_ms) {
    const auto& tr = pl.track;
    if (tr.size() < 60 || tr.back().t_s - tr.front().t_s < kDriftMinSpanS) return false;
    std::vector<double> t, y;
    double off = 0;
    for (size_t i = 0; i < tr.size(); ++i) {   // unwrap: a frame that falls into the next refresh jumps by P
        if (i) {
            double d = tr[i].ph_ms + off - y.back();
            if (d > P_ms / 2) off -= P_ms;
            else if (d < -P_ms / 2) off += P_ms;
        }
        t.push_back(tr[i].t_s);
        y.push_back(tr[i].ph_ms + off);
    }
    std::vector<double> sl;
    for (size_t i = 0; i < t.size(); i += 2)
        for (size_t j = i + 1; j < t.size(); j += 2)
            if (t[j] - t[i] >= 30) sl.push_back((y[j] - y[i]) / (t[j] - t[i]));
    if (sl.size() < 50) return false;
    std::nth_element(sl.begin(), sl.begin() + sl.size() / 2, sl.end());
    double slope = sl[sl.size() / 2];   // ms per s
    std::vector<double> r;
    for (size_t i = 0; i < t.size(); ++i) r.push_back(y[i] - slope * t[i]);
    std::nth_element(r.begin(), r.begin() + r.size() / 2, r.end());
    double c = r[r.size() / 2];
    for (size_t i = 0; i < t.size(); ++i) r[i] = std::fabs(y[i] - slope * t[i] - c);
    std::nth_element(r.begin(), r.begin() + r.size() / 2, r.end());
    scatter_ms = r[r.size() / 2];
    ppm = slope * 1000;
    return scatter_ms <= kDriftMaxScatterMs;
}

// Late frames a stream's client counted (missed flips + late drops) over the last kLateEvidenceNs.
inline uint64_t late_frames(const PhaseLock& pl, int id, uint64_t now_ns, uint64_t* secs = nullptr) {
    auto it = pl.late_secs.find(id);
    if (secs) *secs = 0;
    if (it == pl.late_secs.end()) return 0;
    uint64_t n = 0;
    for (auto& x : it->second)
        if (now_ns - x.ns <= kLateEvidenceNs && x.n) { n += x.n; if (secs) ++*secs; }
    return n;
}

// The client counted frames late, spread over the last kLateEvidenceNs (not a single hitch's burst).
inline bool late_evidence(const PhaseLock& pl, int id, uint64_t now_ns) {
    uint64_t secs = 0;
    return late_frames(pl, id, now_ns, &secs) >= kLateEvidenceFrames && secs >= kLateEvidenceSecs;
}

// Most seconds late, at a real frame rate: a rescue's evidence (see kHitchRatio).
inline bool heavy_late(const PhaseLock& pl, int id, uint64_t now_ns) {
    uint64_t secs = 0, n = late_frames(pl, id, now_ns, &secs);
    auto f = pl.fps.find(id);
    return f != pl.fps.end() && f->second >= kHitchMinFps && n >= kRescueFrames && secs >= kRescueSecs;
}

// Late frames over all streams but the quiet ones in the last kLateEvidenceNs.
inline uint64_t late_all(const PhaseLock& pl, uint64_t now_ns) {
    uint64_t n = 0;
    for (auto& [id, v] : pl.late_secs)
        if (!pl.quiet.count(id)) n += late_frames(pl, id, now_ns);
    return n;
}

// The streams the grid isn't placed for: well under the busiest stream's usual frame rate (see kQuietRatio).
// *rates gets each stream's usual frame rate and the reference (for the log).
inline std::set<int> quiet_streams(PhaseLock& pl, uint64_t now_ns, std::string* rates = nullptr) {
    std::map<int, double> usual;
    double top = 0;
    for (auto& [id, h] : pl.pres_hist) {
        if (h.size() < kHitchWindow / 2) continue;
        std::vector<double> v = h;
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        usual[id] = v[v.size() / 2];
        top = std::max(top, usual[id]);
    }
    if (!usual.empty()) pl.top_hist.push_back({now_ns, top});
    while (!pl.top_hist.empty() && now_ns - pl.top_hist.front().first > kQuietRefNs) pl.top_hist.erase(pl.top_hist.begin());
    double ref = top;   // the busiest stream's highest usual rate lately (see kQuietRefNs)
    for (auto& [t, f] : pl.top_hist) ref = std::max(ref, f);
    if (rates) {
        for (auto& [id, u] : usual) *rates += (rates->empty() ? "" : ",") + ("\"" + std::to_string(id) + "\":" + std::to_string(std::lround(u)));
        *rates += (rates->empty() ? "" : ",") + ("\"ref\":" + std::to_string(std::lround(ref)));
    }
    std::set<int> q;
    if (ref < kHitchMinFps) return q;
    for (auto& [id, u] : usual)
        if (u < (pl.quiet.count(id) ? kBusyRatio : kQuietRatio) * ref) q.insert(id);
    return q;
}

// Moves the grid by err_us (its error: positive, frames early) and, with fit, sets the measured rate.
inline void phase_move(PhaseLock& pl, PhaseEnv& env, double err_us, const char* why,
                       bool fit, double fit_ppm, double scatter_ms, const std::string& per) {
    const int64_t qpc = env.qpc();
    double err_t = err_us * 1e-6 * double(pl.qpf);
    // The grid Windows uses now: the first stream's mode as committed (a reused monitor keeps its rate).
    uint32_t cn = 0, cd = 0;
    if (env.committed_rate(cn, cd))
        pl.P_set = double(cd) / double(cn) * double(pl.qpf);
    // Drift since the last correction: the period was off by that much (positive error: frames early, the
    // grid's period short of the client's).
    double drift_ppm = 0;
    if (fit) {   // measured since the last change (see drift_fit)
        pl.P = pl.P_set * (1 + fit_ppm * 1e-6);
        drift_ppm = fit_ppm;
    } else if (*why == 'a' && pl.corrections > 0 && qpc - pl.aligned_qpc > 20 * pl.qpf) {
        double rel = err_t / double(qpc - pl.aligned_qpc);
        pl.P = pl.P_set * (1 + rel);
        drift_ppm = rel * 1e6;
    }
    // The grid point three refreshes ahead, moved by the error: the new grid passes there.
    int64_t T = int64_t((std::floor(double(qpc) / pl.P_set) + 3) * pl.P_set + err_t);
    uint32_t num = 0, den = 0;
    fp::rate_through(pl.qpf, pl.P, T, num, den, fp::safe_max_num(qpc, pl.qpf));
    if (!num || !den) return;
    bool ok = env.set_rate(num, den);
    double P_before = pl.P_set;
    pl.P_set = double(den) / double(num) * double(pl.qpf);
    pl.changed_ns = env.now_ns();
    // The grid passes a QPC tick, so how close its rate comes to P depends on the uptime (P / 2T: 140 ppm a
    // minute after boot, 2 ppm after an hour). A move that changed the rate that much starts the drift track
    // afresh: a track across two rates fits neither (59.953-59.963 Hz after a reboot, 2026-12-12).
    bool rate_step = std::fabs(pl.P_set / P_before - 1) * 1e6 > kRateStepPpm;
    if (fit || rate_step) {   // a new rate: measure afresh, and keep it for this client's next session
        pl.track.clear();
        pl.track_shift_ms = 0;
        if (fit && pl.P_nom > 0) env.save_drift((pl.P / pl.P_nom - 1) * 1e6);
    } else {     // the move lowers the phase by its size (frames err later, onto the target)
        pl.track_shift_ms += err_us / 1000;
    }
    // Every stream moves with the grid, modulo a refresh: read as spare under kSpareWrapUs, as a new
    // reading would be (a move of +8 ms is one of -8.7, a refresh apart; unwrapped, a remembered stream
    // then read a refresh late).
    const double P_us = P_before / double(pl.qpf) * 1e6;
    for (auto& [id, k] : pl.known) {
        k.err_us -= err_us;
        k.err_us -= P_us * std::floor((k.err_us + kSpareWrapUs) / P_us);   // [-kSpareWrapUs, P - kSpareWrapUs)
    }
    pl.spare_since_ns = 0;
    pl.aligned_qpc = qpc;
    pl.corrections++;
    if (*why == 'a') {
        pl.watch_until_ns = 0;
    } else if (std::strncmp(why, "undo", 4) == 0) {
        pl.watch_until_ns = 0;
        pl.undone_ns = pl.changed_ns;
    } else {   // watch it (see kUndoFrames)
        pl.last_move_us = err_us;
        pl.late_before = late_all(pl, pl.changed_ns);
        pl.late_after = 0;
        pl.watch_until_ns = pl.changed_ns + kUndoSettleNs + kLateEvidenceNs;
    }
    plog(env, "{\"event\":\"phase_lock\",\"why\":\"%s\",\"fit\":%s,\"scatter_ms\":%.2f,\"move_ms\":%.2f,\"stream_errors_us\":[%s],\"rate\":\"%u/%u\",\"hz\":%.6f,"
         "\"drift_ppm\":%.2f,\"correction\":%d,\"ok\":%s}", why, fit ? "true" : "false", scatter_ms, err_us / 1000, per.c_str(), num, den, double(num) / den,
         drift_ppm, pl.corrections, ok ? "true" : "false");
}

// The control rules (see kLateUs and the notes after it); phase_step calls it.
inline void phase_control(PhaseLock& pl, PhaseEnv& env, bool buttons_held) {
    if (!pl.on || pl.order.empty()) return;
    // The last move made things clearly worse: back at once, whatever the gaps (see kUndoFrames).
    if (pl.watch_until_ns && env.now_ns() > pl.watch_until_ns && !buttons_held) {
        bool worse = pl.late_after >= kUndoFrames && pl.late_after > 2 * pl.late_before;
        pl.watch_until_ns = 0;
        if (worse) {
            bool fullscreen = env.fullscreen();
            if (fullscreen) pl.fullscreen_ns = env.now_ns();
            plog(env, "{\"event\":\"phase_undo\",\"late_before\":%llu,\"late_after\":%llu,\"move_ms\":%.2f}",
                 (unsigned long long)pl.late_before, (unsigned long long)pl.late_after, pl.last_move_us / 1000);
            pl.series.clear();
            phase_move(pl, env, -pl.last_move_us, fullscreen ? "undo_fullscreen" : "undo", false, 0, 0, "");
            return;
        }
    }
    std::string rates;
    std::set<int> quiet = quiet_streams(pl, env.now_ns(), &rates);
    if (quiet != pl.quiet) {
        std::string q;
        for (int id : quiet) q += (q.empty() ? "" : ",") + std::to_string(id);
        plog(env, "{\"event\":\"phase_priority\",\"quiet_streams\":[%s],\"usual_fps\":{%s}}", q.c_str(), rates.c_str());
        pl.quiet = quiet;
        for (int id : quiet) pl.known.erase(id);
    }
    // The first stream the grid is placed for leads, and only it places the grid (three reports since the last change).
    int lead = lead_stream(pl, quiet);
    auto first = lead >= 0 ? pl.series.find(lead) : pl.series.end();
    uint64_t now_ns = env.now_ns();
    if (first == pl.series.end() || first->second.errs_us.size() < 3) return;
    const int id = first->first;
    double P_us = pl.P_set / double(pl.qpf) * 1e6;
    // A stream's error from its reports. The mean on the circle: errors are modulo a refresh, so near half a
    // refresh one report says +8 ms and the next -8 ms; their plain mean (about 0, or -2.6 with more of one)
    // moved the grid the wrong way, 4 ms more latency with nothing late (2026-12-12). Well under 0 "late" and
    // "spare" are the same reading: late only if the client counted late frames.
    auto error_of = [&](int sid, const PhaseLock::Series& s) {
        double sn = 0, cs = 0;
        for (double x : s.errs_us) { sn += std::sin(x / P_us * kTwoPi); cs += std::cos(x / P_us * kTwoPi); }
        double v = std::atan2(sn, cs) / kTwoPi * P_us;   // (-P/2, P/2]
        if (v < -kSpareWrapUs && !late_evidence(pl, sid, now_ns)) v += P_us;
        return v;
    };
    // The other streams the grid isn't placed for but that aren't quiet (a video beside the game) are only
    // remembered: their error bounds a spare or drift move (spare_all), so none makes them late.
    for (auto& [sid, s] : pl.series)
        if (sid != id && !quiet.count(sid) && !s.unsteady && s.errs_us.size() >= 2 && now_ns - s.last_ns <= 3000000000ull)
            pl.known[sid] = {error_of(sid, s), now_ns};
    const PhaseLock::Series ser = first->second;
    pl.series.clear();
    if (ser.unsteady || now_ns - ser.last_ns > 3000000000ull) return;   // a game's slow frames say nothing (kSteadyRatio)
    double e = error_of(id, ser);
    pl.known[id] = {e, now_ns};
    for (auto it = pl.known.begin(); it != pl.known.end();)
        it = now_ns - it->second.ns > kKnownNs ? pl.known.erase(it) : std::next(it);
    double err_us = e > P_us / 2 ? e - P_us : e;   // (the alignment: the shorter way round)
    const char* why = "align";
    bool fit = false;
    double fit_ppm = 0, scatter_ms = 0;
    if (env.now_ns() - pl.start_ns > kAlignNs) {   // past the alignment window: only for drift and lateness (see kLateUs)
        fit = drift_fit(pl, pl.P_set / double(pl.qpf) * 1e3, fit_ppm, scatter_ms);
        if (env.now_ns() - pl.logged_ns >= 30000000000ull) {
            pl.logged_ns = env.now_ns();
            plog(env, "{\"event\":\"phase_error\",\"error_ms\":%.2f,\"since_start_s\":%.0f,\"drift_ppm\":%.1f,"
                 "\"scatter_ms\":%.2f,\"points\":%zu}", err_us / 1000, double(env.now_ns() - pl.start_ns) / 1e9,
                 fit_ppm, scatter_ms, pl.track.size());
        }
        // a smaller drift is not worth a mode change, unless measured tightly
        bool fit_any = fit && scatter_ms <= kDriftTightMs;   // measured tightly, however small (fullscreen "late")
        fit = fit && std::fabs(fit_ppm) >= kDriftMinPpm;
        bool urgent = e < -kLateUs && late_evidence(pl, id, now_ns);   // frames late now, counted by the client
        double spare_all = 1e18;   // least error of all known
        for (auto& [kid, k] : pl.known) spare_all = std::min(spare_all, k.err_us);
        // A rescue: frames late most seconds at a real frame rate, the error saying late too (else the
        // lateness is the game's own); past the gaps, once the last move has settled (see kHitchRatio).
        bool rescue = urgent && now_ns - pl.changed_ns >= kUndoSettleNs + kLateEvidenceNs &&
                      (!pl.rescue_ns || now_ns - pl.rescue_ns >= kRescueGapNs) && heavy_late(pl, id, now_ns);
        double rescue_err = e;
        if (rescue && now_ns < pl.futile_until_ns) rescue = false;   // (already found futile: logged once)
        if (rescue && pl.rescue_ns && env.now_ns() - pl.rescue_ns < kFullscreenGapNs &&
            rescue_err <= pl.rescue_err_us + kLateUs) {   // the last rescue changed nothing (see kRescueGapNs)
            rescue = false;
            pl.futile_until_ns = now_ns + kFullscreenGapNs;
            plog(env, "{\"event\":\"phase_rescue_futile\",\"error_ms\":%.2f,\"before_ms\":%.2f}", rescue_err / 1000,
                 pl.rescue_err_us / 1000);
        }
        if (urgent && now_ns < pl.futile_until_ns) return;   // (a drift move would place by the late error too)
        if (spare_all <= kSpareUs) pl.spare_since_ns = 0;
        else if (!pl.spare_since_ns) pl.spare_since_ns = now_ns;
        // A spare move: only once the spare time has lasted, and not soon after a move for lateness.
        bool spare_ok = pl.spare_since_ns && now_ns - pl.spare_since_ns >= kSpareHoldNs &&
                        (!pl.late_move_ns || now_ns - pl.late_move_ns >= kFullscreenGapNs);
        if (!urgent && !fit && !spare_ok) return;
        if (!rescue) {
            if (!fit && pl.undone_ns && env.now_ns() - pl.undone_ns < kFullscreenGapNs) return;   // just undone
            if (env.now_ns() - pl.changed_ns < kMoveGapNs) return;
        }
        if (buttons_held) return;
        bool fullscreen = env.fullscreen();
        if (fullscreen && fit && scatter_ms > kDriftTightMs) {   // in a game only a clean fit (a step scatters it)
            fit = false;
            if (!urgent && !spare_ok) return;
        }
        // A fullscreen game: any move at most every kFullscreenGapNs.
        if (fullscreen && (!env.fullscreen_drift() ||
                           (!rescue && pl.fullscreen_ns && env.now_ns() - pl.fullscreen_ns < kFullscreenGapNs)))
            return;
        if (rescue) { pl.rescue_ns = env.now_ns(); pl.rescue_err_us = rescue_err; }
        if (urgent) pl.late_move_ns = now_ns;
        bool drift_move = fit;
        if (fullscreen) {
            pl.fullscreen_ns = env.now_ns();
            if (!fit && fit_any) fit = true;   // a "late" move here corrects the small drift behind it too
        }
        if (urgent) {   // (-P/2, P/2]: the shorter way round to the same grid
            err_us = e - kCushionUs;
            err_us -= P_us * std::round(err_us / P_us);
        } else {
            err_us = spare_all - kSpareCushionUs;   // earlier by the spare time all streams have, less the cushion
        }
        why = rescue ? (fullscreen ? "rescue_fullscreen" : "rescue")
            : fullscreen ? (drift_move ? "drift_fullscreen" : urgent ? "late_fullscreen" : "spare_fullscreen")
                         : fit ? "drift" : urgent ? "late" : "spare";
    } else if (std::fabs(err_us) < 1500) {
        return;
    }
    phase_move(pl, env, err_us, why, fit, fit_ppm, scatter_ms, std::to_string(std::lround(e)));
}

// One step: about every 10 ms from the session loop. A fullscreen game and its monitor are looked at each
// second (logged when they change: phase_fullscreen, which tools/phase-replay reads).
inline void phase_step(PhaseLock& pl, PhaseEnv& env, bool buttons_held) {
    if (!pl.on || pl.order.empty()) return;
    uint64_t now = env.now_ns();
    if (now - pl.fs_checked_ns >= 1000000000ull) {
        pl.fs_checked_ns = now;
        bool fs = env.fullscreen();
        int g = fs ? env.game_stream() : -1;
        if (fs != pl.fs_on || g != pl.game) {
            pl.fs_on = fs;
            pl.game = g;
            plog(env, "{\"event\":\"phase_fullscreen\",\"on\":%s,\"stream\":%d}", fs ? "true" : "false", g);
        }
    }
    phase_control(pl, env, buttons_held);
}
