// farpoint-audio-test: self-test of the host audio path without a session.
//
// Creates the "Farpoint (Farstation)" virtual sink in this user's PipeWire (as farpoint-host does for
// the desktop user), plays a 1 kHz test tone into it with pw-play, and checks what comes out of the
// capture: 5 ms chunks, their timestamps against the system clock, and the signal after an Opus
// encode/decode round trip (the codec farpoint-host sends).
//
//   farpoint-audio-test [--seconds N]
//   farpoint-audio-test --loopback [--seconds N]
// --loopback also runs the client's playback scheduler (client/audio_out.h) on the packets, into a
// temporary null sink (silent), with a fixed 20 ms "video delay" on one clock, and reports its sync
// error each second: the client side of audio/video sync, without Farstation.
#include "audio_capture.h"
#define seat_user_runtime_dir client_seat_user_runtime_dir   // both headers define it
#include "../client/audio_out.h"
#undef seat_user_runtime_dir

#include <opus/opus.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <memory>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

extern char** environ;

int main(int argc, char** argv) {
    int seconds = 6;
    bool loopback = false;
    int stall_ms = 0, stall_every_s = 3;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc) seconds = std::atoi(argv[++i]);
        else if (a == "--loopback") loopback = true;
        else if (a == "--stall" && i + 1 < argc) stall_ms = std::atoi(argv[++i]);
        else if (a == "--stall-every" && i + 1 < argc) stall_every_s = std::atoi(argv[++i]);
        else { std::fprintf(stderr, "usage: %s [--loopback [--stall MS [--stall-every S]]] [--seconds N]\n", argv[0]); return 2; }
    }
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    std::string runtime = xdg ? xdg : fp::seat_user_runtime_dir();

    int err = 0;
    OpusEncoder* enc = opus_encoder_create(fp::AUDIO_RATE, fp::AUDIO_CHANNELS, OPUS_APPLICATION_RESTRICTED_LOWDELAY, &err);
    OpusDecoder* dec = opus_decoder_create(fp::AUDIO_RATE, fp::AUDIO_CHANNELS, &err);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(128000));

    // Loopback: the client's scheduler on the packets, into a silent null sink.
    std::unique_ptr<fp::AudioOut> out;
    std::string null_module;
    if (loopback) {
        FILE* pa = popen("pactl load-module module-null-sink sink_name=farpoint-test-null "
                         "sink_properties=node.description=farpoint-test-null 2>/dev/null", "r");
        char idbuf[32] = {};
        if (pa && std::fgets(idbuf, sizeof idbuf, pa)) null_module = idbuf;
        if (pa) pclose(pa);
        while (!null_module.empty() && (null_module.back() == '\n')) null_module.pop_back();
        if (null_module.empty()) { std::fprintf(stderr, "pactl load-module module-null-sink failed\n"); return 1; }
        fp::AudioOut::Config oc;
        oc.runtime_dir = runtime;
        oc.target = "farpoint-test-null";
        oc.test_stall_ms = stall_ms;           // the playback callback late by this much every few seconds
        oc.test_stall_every_ms = stall_every_s * 1000;
        out = std::make_unique<fp::AudioOut>();
        std::string e;
        // A "video delay" swinging +-3 ms keeps the rate correction busy (up to its +-0.2 % limit).
        uint64_t t0 = fp::mono_ns();
        if (!out->start(oc, [] { return int64_t(0); },
                        [t0] { return 20.0 + 3.0 * std::sin(double(fp::mono_ns() - t0) / 1e9 * 2 * M_PI / 4.0); }, &e)) {
            std::fprintf(stderr, "playback: %s\n", e.c_str());
            return 1;
        }
    }
    uint32_t seq = 0;

    std::mutex m;
    std::vector<uint64_t> ts;            // chunk timestamps
    std::vector<double> lag_ms;          // wall time at callback minus chunk timestamp
    std::vector<int> bytes;
    double peak_in = 0, peak_out = 0;
    uint64_t disc = 0;
    fp::AudioCapture cap;
    cap.node_name = "farpoint-test";   // a running farpoint-host has "farpoint"
    std::string why;
    bool ok = cap.start(runtime, [&](const float* pcm, uint64_t t, bool d) {
        uint64_t now = fp::mono_ns();
        unsigned char pkt[1500];
        int n = opus_encode_float(enc, pcm, fp::AUDIO_FRAME, pkt, sizeof pkt);
        float out_pcm[fp::AUDIO_FRAME * fp::AUDIO_CHANNELS];
        int got = n > 0 ? opus_decode_float(dec, pkt, n, out_pcm, fp::AUDIO_FRAME, 0) : 0;
        if (out && n > 0) {
            fp::AudioHeader h{};
            h.magic = fp::AUDIO_MAGIC; h.version = uint8_t(fp::PROTO_VERSION); h.channels = 2;
            h.samples = uint16_t(fp::AUDIO_FRAME); h.seq = seq++; h.flags = d ? fp::AF_DISCONTINUITY : 0u; h.host_ts_ns = t;
            out->packet(h, pkt, size_t(n));
        }
        std::lock_guard<std::mutex> l(m);
        ts.push_back(t);
        lag_ms.push_back(double(int64_t(now - t)) / 1e6);
        bytes.push_back(n);
        disc += d;
        for (int i = 0; i < fp::AUDIO_FRAME * fp::AUDIO_CHANNELS; ++i) peak_in = std::max(peak_in, double(std::fabs(pcm[i])));
        for (int i = 0; i < got * fp::AUDIO_CHANNELS; ++i) peak_out = std::max(peak_out, double(std::fabs(out_pcm[i])));
    }, &why);
    if (!ok) { std::fprintf(stderr, "sink: %s\n", why.c_str()); return 1; }
    std::this_thread::sleep_for(std::chrono::milliseconds(800));   // let the sink appear

    // A quiet 1 kHz tone into the sink, by name, for most of the run.
    std::string tone = "/tmp/farpoint-audio-test-" + std::to_string(getpid()) + ".wav";
    {
        FILE* f = std::fopen(tone.c_str(), "wb");
        int n = fp::AUDIO_RATE * (seconds - 2);
        uint32_t data = uint32_t(n) * 4, riff = 36 + data, fmt = 16, rate = fp::AUDIO_RATE, brate = rate * 4;
        uint16_t pcm = 1, ch = 2, align = 4, bits = 16;
        std::fwrite("RIFF", 1, 4, f); std::fwrite(&riff, 4, 1, f); std::fwrite("WAVEfmt ", 1, 8, f);
        std::fwrite(&fmt, 4, 1, f); std::fwrite(&pcm, 2, 1, f); std::fwrite(&ch, 2, 1, f); std::fwrite(&rate, 4, 1, f);
        std::fwrite(&brate, 4, 1, f); std::fwrite(&align, 2, 1, f); std::fwrite(&bits, 2, 1, f);
        std::fwrite("data", 1, 4, f); std::fwrite(&data, 4, 1, f);
        for (int i = 0; i < n; ++i) {
            int16_t v = int16_t(3000 * std::sin(2 * M_PI * 1000 * i / fp::AUDIO_RATE));
            std::fwrite(&v, 2, 1, f); std::fwrite(&v, 2, 1, f);
        }
        std::fclose(f);
    }
    // Loopback: record what the client scheduler plays (the null sink's monitor), to look for clicks.
    std::string rec = "/tmp/farpoint-audio-test-rec-" + std::to_string(getpid()) + ".wav";
    pid_t rec_pid = 0;
    if (out) {
        char* rargs[] = {const_cast<char*>("pw-record"), const_cast<char*>("-P"), const_cast<char*>("{ stream.capture.sink=true }"),
                         const_cast<char*>("--target=farpoint-test-null"), const_cast<char*>("--format=f32"),
                         const_cast<char*>("--rate=48000"), const_cast<char*>("--channels=2"), const_cast<char*>(rec.c_str()), nullptr};
        posix_spawnp(&rec_pid, "pw-record", nullptr, nullptr, rargs, environ);
    }
    pid_t pid = 0;
    std::string target = "--target=farpoint-test";
    char* args[] = {const_cast<char*>("pw-play"), const_cast<char*>(target.c_str()), const_cast<char*>(tone.c_str()), nullptr};
    posix_spawnp(&pid, "pw-play", nullptr, nullptr, args, environ);
    int status = 0;
    if (out) {   // per-second scheduler stats while the tone plays
        std::vector<std::string> lines;
        for (int s = 0; s < seconds - 2; ++s) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            std::printf("loopback %ds: %s\n", s + 1, out->stats().c_str());
        }
    }
    waitpid(pid, &status, 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    if (rec_pid) { kill(rec_pid, SIGINT); waitpid(rec_pid, &status, 0); }
    cap.stop();
    int clicks = -1;
    double worst_d2 = 0, rec_peak = 0;
    if (out) {
        // A clean 1 kHz tone of amplitude a has |second difference| <= a * (2 pi 1000/48000)^2.
        FILE* f = std::fopen(rec.c_str(), "rb");
        std::vector<float> wav;
        if (f) {
            std::vector<uint8_t> all;
            uint8_t chunk[65536];
            for (size_t got; (got = std::fread(chunk, 1, sizeof chunk, f)) > 0;) all.insert(all.end(), chunk, chunk + got);
            std::fclose(f);
            // walk the RIFF chunks to "data" (float WAV headers are longer than 44 bytes)
            size_t at = 12;
            while (at + 8 <= all.size()) {
                uint32_t len;
                std::memcpy(&len, &all[at + 4], 4);
                if (std::memcmp(&all[at], "data", 4) == 0) {
                    size_t end = std::min(all.size(), at + 8 + size_t(len));
                    wav.resize((end - at - 8) / sizeof(float));
                    std::memcpy(wav.data(), &all[at + 8], wav.size() * sizeof(float));
                    break;
                }
                at += 8 + len + (len & 1);
            }
        }
        std::vector<float> left;
        for (size_t i = 0; i + 1 < wav.size(); i += 2) left.push_back(wav[i]);
        for (float v : left) rec_peak = std::max(rec_peak, double(std::fabs(v)));
        // Only the steady part of the tone (its envelope starts and ends abruptly).
        size_t lo = 0, hi = left.size();
        while (lo < hi && std::fabs(left[lo]) < 0.5 * rec_peak) lo++;
        while (hi > lo && std::fabs(left[hi - 1]) < 0.5 * rec_peak) hi--;
        lo += 4800; hi = hi > 4800 ? hi - 4800 : 0;
        double bound = rec_peak * std::pow(2 * M_PI * 1000 / 48000, 2);
        clicks = 0;
        for (size_t i = lo + 1; i + 1 < hi; ++i) {
            double d2 = std::fabs(left[i + 1] - 2 * left[i] + left[i - 1]);
            worst_d2 = std::max(worst_d2, d2);
            if (d2 > 3 * bound) clicks++;
        }
        std::printf("loopback recording: %zu samples analysed, peak %.3f, second-difference max %.5f (clean tone <= %.5f), "
                    "clicks %d\n", hi > lo ? hi - lo : 0, rec_peak, worst_d2, bound, clicks);
        std::remove(rec.c_str());
    }
    if (out) {
        out->stop();
        std::system(("pactl unload-module " + null_module + " 2>/dev/null").c_str());
    }
    std::remove(tone.c_str());

    std::lock_guard<std::mutex> l(m);
    if (ts.size() < 2) { std::printf("FAIL: %zu chunks\n", ts.size()); return 1; }
    std::vector<double> step;
    for (size_t i = 1; i < ts.size(); ++i) step.push_back(double(int64_t(ts[i] - ts[i - 1])) / 1e6);
    auto pct = [](std::vector<double> v, double p) { std::sort(v.begin(), v.end()); return v[size_t(p * double(v.size() - 1) + 0.5)]; };
    std::vector<double> b(bytes.begin(), bytes.end());
    double span_s = double(ts.back() - ts.front()) / 1e9;
    std::printf("{\"test\":\"audio\",\"chunks\":%zu,\"span_s\":%.2f,\"chunks_per_s\":%.1f,\"discontinuities\":%llu,"
                "\"step_ms\":[%.3f,%.3f,%.3f],\"callback_lag_ms\":[%.2f,%.2f,%.2f],\"quantum\":%u,"
                "\"opus_bytes_p50\":%.0f,\"peak_in\":%.3f,\"peak_out\":%.3f}\n",
                ts.size(), span_s, double(ts.size() - 1) / span_s, (unsigned long long)disc, pct(step, 0.0), pct(step, 0.5),
                pct(step, 1.0), pct(lag_ms, 0.05), pct(lag_ms, 0.5), pct(lag_ms, 0.95), cap.last_quantum.load(), pct(b, 0.5),
                peak_in, peak_out);
    bool pass = std::fabs(pct(step, 0.5) - 5.0) < 0.05 && peak_in > 0.05 && peak_out > 0.05 &&
                std::fabs(double(ts.size() - 1) / span_s - 200.0) < 2.0 && (!loopback || (clicks == 0 && rec_peak > 0.05));
    std::printf("%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
