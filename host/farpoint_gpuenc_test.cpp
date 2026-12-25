// farpoint-gpuenc-test: self-test of the M3 GPU frame path without farpoint-drm.
//
// Renders the counter-cell pattern (same layout as farpoint-kmstest) into linear XRGB8888 GBM
// buffers on the GPU's render node, then for each frame: dma-buf -> VAAPI import -> video
// processor RGB->NV12 -> h264_vaapi. Every access unit is decoded again (FFmpeg, CPU) and its
// counter checked, so a wrong colour path, a stale buffer or a dropped frame shows up.
//
//   farpoint-gpuenc-test [--render /dev/dri/renderD128] [--frames N] [--bitrate MBPS] [--key-every N]
//
// Load mode (no verification): the host's per-frame GPU work under session-like timing, to study tails.
//   farpoint-gpuenc-test --load [--size 2560x1440] [--streams 2] [--pace 59.951] [--frames 1200]
//                        [--bitrate 36] [--offset-ms 4]
// Each stream runs on its own thread with its own encoder, like farpoint-host's encoder threads; frames
// are paced at --pace Hz (0 = as fast as possible), stream k offset by k * --offset-ms. With --shared-convert
// all conversions run on one thread, as farpoint-host's frame thread does. Reports convert, encode and
// convert+encode percentiles per stream and how many frames took longer than a refresh. --log-slow MS
// prints each encode slower than MS (stderr), e.g. to see the radeonsi stall pattern (docs/m3-bare-metal.md).
// --source sysmem puts the frames in ordinary memory and wraps them in a new dma-buf per frame (udmabuf),
// as farpoint-drm's shmem dumb buffers arrive; the default is linear GPU (GBM) buffers.
#include "gpu_encode.h"

extern "C" {
#include <libswscale/swscale.h>
}

#include <fcntl.h>
#include <gbm.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <memory>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr int CELL = 48, NCELLS = 36, CELLS_X0 = 40, CELLS_Y0 = 40, CELLS_H = 80;
int cell_width(int w) { int c = (w - 2 * CELLS_X0) / NCELLS; return c < CELL ? c : CELL; }

void draw(uint8_t* px, uint32_t stride, int w, int h, uint64_t counter) {
    for (int y = 0; y < h; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(px + size_t(y) * stride);
        for (int x = 0; x < w; ++x) row[x] = 0x00102040u + uint32_t(((x + int(counter) * 8) & 255) << 8);
    }
    uint64_t bits = counter & 0xFFFFFFFFu;
    int cw = cell_width(w);
    for (int k = 0; k < NCELLS; ++k) {
        uint32_t v = (bits >> (NCELLS - 1 - k)) & 1 ? 0x00FFFFFFu : 0;
        for (int y = CELLS_Y0; y < CELLS_Y0 + CELLS_H; ++y) {
            auto* row = reinterpret_cast<uint32_t*>(px + size_t(y) * stride);
            for (int x = CELLS_X0 + k * cw; x < CELLS_X0 + (k + 1) * cw; ++x) row[x] = v;
        }
    }
}

int64_t decode_cells(const uint8_t* px, int stride, int w) {
    int cw = cell_width(w);
    uint64_t bits = 0;
    int y = CELLS_Y0 + CELLS_H / 2;
    for (int k = 0; k < NCELLS; ++k) {
        const uint8_t* p = px + size_t(y) * size_t(stride) + size_t(CELLS_X0 + k * cw + cw / 2) * 4;
        int lum = p[0] + p[1] + p[2];
        if (lum > 600) bits |= 1ull << (NCELLS - 1 - k);
        else if (lum > 120) return -1;
    }
    return int64_t(bits & 0xFFFFFFFFu);
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))];
}

double now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Busy, changing content: scrolling checkerboard with 1-px chroma detail and a noise band.
void draw_busy(uint8_t* px, uint32_t stride, int w, int h, uint64_t n) {
    uint32_t rng = 0x9e3779b9u * uint32_t(n + 1);
    for (int y = 0; y < h; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(px + size_t(y) * stride);
        for (int x = 0; x < w; ++x) {
            uint32_t v;
            if (y < h / 2) v = (((x + int(n) * 6) / 40 + (y + int(n) * 3) / 40) & 1) ? 0x00ff4020u : 0x002040ffu;
            else if (y < h * 3 / 4) v = (x & 1) ? 0x00ff00ffu : 0x0000ff00u;
            else { rng = rng * 1664525u + 1013904223u; v = rng >> 8; }
            row[x] = v;
        }
    }
}

struct LoadStream {
    int index = 0;
    std::vector<gbm_bo*> bos;
    std::vector<int> memfds;          // --source sysmem: frames in ordinary memory (like farpoint's shmem buffers)
    std::vector<double> import_ms, sync_ms;
    fp::GpuEncoder enc;
    std::vector<double> conv_ms, enc_ms, total_ms;
    uint64_t over_refresh = 0, bytes = 0;
};

// A new dma-buf over the same memory pages each call, as farpoint-drm exports a new one per frame.
bool g_stable_dmabuf = false;   // --source sysmem-stable: one dma-buf per buffer, reused (dup) every frame

fp::DmabufDesc desc_of_mem(int memfd, uint32_t w, uint32_t h) {
    static int dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    static std::vector<std::pair<int, int>> stable;   // (memfd, dma-buf)
    if (g_stable_dmabuf)
        for (auto& [m, b] : stable)
            if (m == memfd) {
                fp::DmabufDesc d;
                d.fd = dup(b);
                d.width = w; d.height = h; d.fourcc = DRM_FORMAT_XRGB8888;
                d.pitch = w * 4; d.offset = 0; d.modifier = DRM_FORMAT_MOD_LINEAR;
                return d;
            }
    udmabuf_create c{};
    c.memfd = uint32_t(memfd);
    c.flags = UDMABUF_FLAGS_CLOEXEC;
    c.offset = 0;
    c.size = (uint64_t(w) * 4 * h + 4095) & ~uint64_t(4095);
    fp::DmabufDesc d;
    d.fd = dev >= 0 ? ioctl(dev, UDMABUF_CREATE, &c) : -1;
    d.width = w; d.height = h; d.fourcc = DRM_FORMAT_XRGB8888;
    d.pitch = w * 4; d.offset = 0; d.modifier = DRM_FORMAT_MOD_LINEAR;
    if (g_stable_dmabuf && d.fd >= 0) {
        stable.push_back({memfd, d.fd});
        d.fd = dup(d.fd);
    }
    return d;
}

int make_memfd_frame(uint32_t w, uint32_t h, uint64_t n) {
    size_t size = (size_t(w) * 4 * h + 4095) & ~size_t(4095);
    int fd = memfd_create("fp-frame", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, off_t(size))) return -1;
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK);
    auto* px = static_cast<uint8_t*>(mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    draw_busy(px, w * 4, int(w), int(h), n);
    munmap(px, size);
    return fd;
}

fp::DmabufDesc desc_of(gbm_bo* bo, uint32_t w, uint32_t h) {
    fp::DmabufDesc d;
    d.fd = gbm_bo_get_fd(bo);
    d.width = w; d.height = h; d.fourcc = DRM_FORMAT_XRGB8888;
    d.pitch = gbm_bo_get_stride(bo);
    d.offset = gbm_bo_get_offset(bo, 0);
    d.modifier = gbm_bo_get_modifier(bo);
    return d;
}

int run_load(const std::string& render, uint32_t W, uint32_t H, int nstreams, double pace_hz, int frames,
             int bitrate, double offset_ms, bool shared_convert, double log_slow_ms, bool sysmem) {
    int rfd = open(render.c_str(), O_RDWR | O_CLOEXEC);
    gbm_device* gbm = rfd >= 0 ? gbm_create_device(rfd) : nullptr;
    if (!gbm) { std::fprintf(stderr, "gbm on %s failed\n", render.c_str()); return 1; }
    std::vector<std::unique_ptr<LoadStream>> ss;
    for (int k = 0; k < nstreams; ++k) {
        auto s = std::make_unique<LoadStream>();
        s->index = k;
        for (int i = 0; sysmem && i < 4; ++i) {
            int fd = make_memfd_frame(W, H, uint64_t(i * 7 + k));
            if (fd < 0) { std::fprintf(stderr, "memfd frame failed\n"); return 1; }
            s->memfds.push_back(fd);
        }
        for (int i = 0; !sysmem && i < 4; ++i) {   // 4 different pre-drawn frames, cycled
            gbm_bo* bo = gbm_bo_create(gbm, W, H, GBM_FORMAT_XRGB8888, GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
            uint32_t stride = 0;
            void* md = nullptr;
            auto* px = static_cast<uint8_t*>(gbm_bo_map(bo, 0, 0, W, H, GBM_BO_TRANSFER_WRITE, &stride, &md));
            draw_busy(px, stride, int(W), int(H), uint64_t(i * 7 + k));
            gbm_bo_unmap(bo, md);
            s->bos.push_back(bo);
        }
        std::string err;
        if (!s->enc.open(render, W, H, bitrate, &err)) { std::fprintf(stderr, "encoder: %s\n", err.c_str()); return 1; }
        ss.push_back(std::move(s));
    }
    const double period_ms = pace_hz > 0 ? 1000.0 / pace_hz : 0;
    const double t_start = now_ms() + 200;
    // Shared-convert mode: one converter thread serves every stream in commit order (like farpoint-host).
    std::mutex qm;
    std::condition_variable qcv;
    std::vector<std::pair<int, int>> queue;          // (stream, frame)
    std::vector<AVFrame*> staged(size_t(nstreams), nullptr);
    std::vector<double> staged_t0(size_t(nstreams), 0), staged_conv(size_t(nstreams), 0);
    std::vector<std::condition_variable> scv{size_t(nstreams)};
    std::atomic<bool> done{false};
    auto encode_one = [&](LoadStream& s, AVFrame* nv, double t0, double conv, int n) {
        double e0 = now_ms();
        s.enc.encode(nv, int64_t(n) * 16, false, [&](const uint8_t*, size_t size, bool) { s.bytes += size; });
        double t1 = now_ms();
        if (log_slow_ms > 0 && t1 - e0 > log_slow_ms)
            std::fprintf(stderr, "slow encode: stream %d frame %d %.2f ms\n", s.index, n, t1 - e0);
        s.conv_ms.push_back(conv);
        s.enc_ms.push_back(t1 - e0);
        s.total_ms.push_back(t1 - t0);
        if (period_ms > 0 && t1 - t0 > period_ms) s.over_refresh++;
        av_frame_free(&nv);
    };
    std::vector<std::thread> th;
    for (int k = 0; k < nstreams; ++k) {
        th.emplace_back([&, k] {
            LoadStream& s = *ss[size_t(k)];
            for (int n = 0; n < frames; ++n) {
                if (period_ms > 0) {
                    double due = t_start + k * offset_ms + n * period_ms;
                    double wait = due - now_ms();
                    if (wait > 0) std::this_thread::sleep_for(std::chrono::microseconds(int64_t(wait * 1000)));
                }
                double t0 = now_ms();   // "commit"
                if (!shared_convert) {
                    fp::DmabufDesc d = sysmem ? desc_of_mem(s.memfds[size_t(n) % s.memfds.size()], W, H)
                                              : desc_of(s.bos[size_t(n) % s.bos.size()], W, H);
                    std::string err;
                    fp::GpuEncoder::ConvertTiming ct;
                    AVFrame* nv = s.enc.convert(d, &err, &ct);
                    close(d.fd);
                    s.import_ms.push_back(ct.import_ms);
                    s.sync_ms.push_back(ct.sync_ms);
                    if (!nv) { std::fprintf(stderr, "convert: %s\n", err.c_str()); return; }
                    encode_one(s, nv, t0, now_ms() - t0, n);
                } else {
                    {
                        std::lock_guard<std::mutex> l(qm);
                        queue.push_back({k, n});
                        staged_t0[size_t(k)] = t0;
                    }
                    qcv.notify_one();
                    AVFrame* nv = nullptr;
                    {
                        std::unique_lock<std::mutex> l(qm);
                        scv[size_t(k)].wait(l, [&] { return staged[size_t(k)] != nullptr; });
                        nv = staged[size_t(k)];
                        staged[size_t(k)] = nullptr;
                    }
                    encode_one(s, nv, t0, staged_conv[size_t(k)], n);
                }
            }
        });
    }
    std::thread conv;
    if (shared_convert)
        conv = std::thread([&] {
            while (true) {
                std::pair<int, int> job;
                {
                    std::unique_lock<std::mutex> l(qm);
                    qcv.wait(l, [&] { return !queue.empty() || done; });
                    if (queue.empty()) return;
                    job = queue.front();
                    queue.erase(queue.begin());
                }
                LoadStream& s = *ss[size_t(job.first)];
                fp::DmabufDesc d = sysmem ? desc_of_mem(s.memfds[size_t(job.second) % s.memfds.size()], W, H)
                                          : desc_of(s.bos[size_t(job.second) % s.bos.size()], W, H);
                std::string err;
                fp::GpuEncoder::ConvertTiming ct;
                AVFrame* nv = s.enc.convert(d, &err, &ct);
                close(d.fd);
                s.import_ms.push_back(ct.import_ms);
                s.sync_ms.push_back(ct.sync_ms);
                {
                    std::lock_guard<std::mutex> l(qm);
                    staged[size_t(job.first)] = nv;
                    staged_conv[size_t(job.first)] = now_ms() - staged_t0[size_t(job.first)];
                }
                scv[size_t(job.first)].notify_all();
            }
        });
    for (auto& t : th) t.join();
    if (shared_convert) {
        { std::lock_guard<std::mutex> l(qm); done = true; }
        qcv.notify_all();
        conv.join();
    }
    for (int k = 0; k < nstreams; ++k) {
        LoadStream& s = *ss[size_t(k)];
        auto drop = [](std::vector<double>& v) { if (v.size() > 30) v.erase(v.begin(), v.begin() + 30); };   // warm-up
        drop(s.conv_ms); drop(s.enc_ms); drop(s.total_ms);
        std::printf("{\"test\":\"gpuenc_load\",\"stream\":%d,\"size\":\"%ux%u\",\"streams\":%d,\"pace_hz\":%.3f,"
                    "\"shared_convert\":%s,\"frames\":%zu,\"mbps\":%.1f,"
                    "\"convert_ms\":[%.2f,%.2f,%.2f,%.2f],\"encode_ms\":[%.2f,%.2f,%.2f,%.2f],"
                    "\"total_ms\":[%.2f,%.2f,%.2f,%.2f],\"over_refresh\":%llu,\"source\":\"%s\","
                    "\"import_ms\":[%.2f,%.2f,%.2f],\"convert_sync_ms\":[%.2f,%.2f,%.2f]}\n",
                    k, W, H, nstreams, pace_hz, shared_convert ? "true" : "false", s.total_ms.size(),
                    double(s.bytes) * 8 / 1e6 / (double(frames) / (pace_hz > 0 ? pace_hz : 60)),
                    pct(s.conv_ms, 0.5), pct(s.conv_ms, 0.95), pct(s.conv_ms, 0.99), pct(s.conv_ms, 1.0),
                    pct(s.enc_ms, 0.5), pct(s.enc_ms, 0.95), pct(s.enc_ms, 0.99), pct(s.enc_ms, 1.0),
                    pct(s.total_ms, 0.5), pct(s.total_ms, 0.95), pct(s.total_ms, 0.99), pct(s.total_ms, 1.0),
                    (unsigned long long)s.over_refresh, sysmem ? "sysmem" : "gpu",
                    pct(s.import_ms, 0.5), pct(s.import_ms, 0.95), pct(s.import_ms, 1.0),
                    pct(s.sync_ms, 0.5), pct(s.sync_ms, 0.95), pct(s.sync_ms, 1.0));
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string render = "/dev/dri/renderD128";
    int frames = 300, bitrate = 20, key_every = 100;
    const uint32_t W = 1920, H = 1080;
    bool load = false, shared_convert = false, sysmem = false;
    uint32_t lw = 2560, lh = 1440;
    int streams = 2, lbitrate = 36, lframes = 1200;
    double pace = 59.951, offset_ms = 4, log_slow_ms = 0;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--load") load = true;
        else if (a == "--shared-convert") shared_convert = true;
        else if (a == "--log-slow" && i + 1 < argc) log_slow_ms = std::atof(argv[++i]);
        else if (a == "--source" && i + 1 < argc) {
            std::string v = argv[++i];
            sysmem = v == "sysmem" || v == "sysmem-stable";
            g_stable_dmabuf = v == "sysmem-stable";
        }
        else if (a == "--size" && i + 1 < argc) std::sscanf(argv[++i], "%ux%u", &lw, &lh);
        else if (a == "--streams" && i + 1 < argc) streams = std::atoi(argv[++i]);
        else if (a == "--pace" && i + 1 < argc) pace = std::atof(argv[++i]);
        else if (a == "--offset-ms" && i + 1 < argc) offset_ms = std::atof(argv[++i]);
        else if (load && a == "--frames" && i + 1 < argc) lframes = std::atoi(argv[++i]);
        else if (load && a == "--bitrate" && i + 1 < argc) lbitrate = std::atoi(argv[++i]);
        else if (a == "--render" && i + 1 < argc) render = argv[++i];
        else if (a == "--frames" && i + 1 < argc) frames = std::atoi(argv[++i]);
        else if (a == "--bitrate" && i + 1 < argc) bitrate = std::atoi(argv[++i]);
        else if (a == "--key-every" && i + 1 < argc) key_every = std::atoi(argv[++i]);
        else { std::fprintf(stderr, "usage: %s [--render PATH] [--frames N] [--bitrate MBPS] [--key-every N]\n"
                                     "       %s --load [--size WxH] [--streams N] [--pace HZ] [--frames N] [--bitrate MBPS]"
                                     " [--offset-ms MS] [--shared-convert] [--log-slow MS] [--source gpu|sysmem]\n", argv[0], argv[0]); return 2; }
    }
    if (load) return run_load(render, lw, lh, streams, pace, lframes, lbitrate, offset_ms, shared_convert, log_slow_ms, sysmem);
    int rfd = open(render.c_str(), O_RDWR | O_CLOEXEC);
    gbm_device* gbm = rfd >= 0 ? gbm_create_device(rfd) : nullptr;
    if (!gbm) { std::fprintf(stderr, "gbm on %s failed\n", render.c_str()); return 1; }
    std::vector<gbm_bo*> bos;
    for (int i = 0; i < 3; ++i) {
        gbm_bo* bo = gbm_bo_create(gbm, W, H, GBM_FORMAT_XRGB8888, GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
        if (!bo) { std::fprintf(stderr, "gbm_bo_create failed\n"); return 1; }
        bos.push_back(bo);
    }

    fp::GpuEncoder enc;
    std::string err;
    if (!enc.open(render, W, H, bitrate, &err)) { std::fprintf(stderr, "encoder: %s\n", err.c_str()); return 1; }

    const AVCodec* dec_codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext* dec = avcodec_alloc_context3(dec_codec);
    dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    avcodec_open2(dec, dec_codec, nullptr);
    AVPacket* dpkt = av_packet_alloc();
    AVFrame* dfr = av_frame_alloc();
    SwsContext* sws = nullptr;
    std::vector<uint8_t> rgb(size_t(W) * H * 4);

    std::vector<double> conv_ms, enc_ms;
    uint64_t bytes = 0, aus = 0, keys = 0, forced = 0, forced_ok = 0, decoded = 0, mismatches = 0, undecodable = 0;
    int64_t expect = 0;
    bool want_key_flag = false;

    for (int n = 0; n < frames; ++n) {
        gbm_bo* bo = bos[size_t(n) % bos.size()];
        uint32_t stride = 0;
        void* map_data = nullptr;
        auto* px = static_cast<uint8_t*>(gbm_bo_map(bo, 0, 0, W, H, GBM_BO_TRANSFER_WRITE, &stride, &map_data));
        if (!px) { std::fprintf(stderr, "gbm_bo_map failed\n"); return 1; }
        draw(px, stride, int(W), int(H), uint64_t(n));
        gbm_bo_unmap(bo, map_data);

        fp::DmabufDesc d;
        d.fd = gbm_bo_get_fd(bo);
        d.width = W; d.height = H; d.fourcc = DRM_FORMAT_XRGB8888;
        d.pitch = gbm_bo_get_stride(bo);
        d.offset = gbm_bo_get_offset(bo, 0);
        d.modifier = gbm_bo_get_modifier(bo);
        double t0 = now_ms();
        AVFrame* nv12 = enc.convert(d, &err);
        double t1 = now_ms();
        close(d.fd);
        if (!nv12) { std::fprintf(stderr, "convert frame %d: %s\n", n, err.c_str()); return 1; }
        conv_ms.push_back(t1 - t0);

        bool key = key_every > 0 && n > 0 && n % key_every == 0;
        if (key) { forced++; want_key_flag = true; }
        double t2 = now_ms();
        enc.encode(nv12, n * 16, key, [&](const uint8_t* data, size_t size, bool is_key) {
            enc_ms.push_back(now_ms() - t2);
            aus++;
            bytes += size;
            keys += is_key;
            if (want_key_flag && is_key) { forced_ok++; want_key_flag = false; }
            dpkt->data = const_cast<uint8_t*>(data);
            dpkt->size = int(size);
            if (avcodec_send_packet(dec, dpkt) == 0)
                while (avcodec_receive_frame(dec, dfr) == 0) {
                    decoded++;
                    sws = sws_getCachedContext(sws, dfr->width, dfr->height, AVPixelFormat(dfr->format), int(W), int(H),
                                               AV_PIX_FMT_BGR0, SWS_POINT, nullptr, nullptr, nullptr);
                    uint8_t* dst[1] = {rgb.data()};
                    int dst_stride[1] = {int(W * 4)};
                    sws_scale(sws, dfr->data, dfr->linesize, 0, dfr->height, dst, dst_stride);
                    int64_t c = decode_cells(rgb.data(), int(W * 4), int(W));
                    if (c < 0) undecodable++;
                    else if (c != expect) mismatches++;
                    expect = (c < 0 ? expect : c) + 1;
                    av_frame_unref(dfr);
                }
        });
        av_frame_free(&nv12);
    }
    std::printf("{\"test\":\"gpuenc\",\"vendor\":\"%s\",\"size\":\"%ux%u\",\"frames\":%d,\"access_units\":%llu,"
                "\"decoded\":%llu,\"counter_mismatches\":%llu,\"undecodable\":%llu,\"keyframes\":%llu,"
                "\"forced_keyframes\":%llu,\"forced_honoured\":%llu,\"avg_kbit_per_frame\":%.1f,"
                "\"convert_ms_p50\":%.2f,\"convert_ms_p95\":%.2f,\"encode_ms_p50\":%.2f,\"encode_ms_p95\":%.2f,"
                "\"cpu_readback\":false}\n",
                enc.vendor().c_str(), W, H, frames, (unsigned long long)aus, (unsigned long long)decoded,
                (unsigned long long)mismatches, (unsigned long long)undecodable, (unsigned long long)keys,
                (unsigned long long)forced, (unsigned long long)forced_ok, aus ? double(bytes) * 8 / 1000 / double(aus) : 0,
                pct(conv_ms, 0.5), pct(conv_ms, 0.95), pct(enc_ms, 0.5), pct(enc_ms, 0.95));
    bool pass = decoded >= uint64_t(frames) - 2 && mismatches == 0 && undecodable == 0 && forced_ok == forced;
    std::printf("%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
