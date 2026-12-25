// Host webcam on Windows: "Farpoint camera (Farstation)", a Windows 11 virtual camera fed by Farstation's
// camera (common/farpoint_cam.h; the camera itself: camera/windows, farpoint_cam.dll next to the host).
// The Windows counterpart of host/cam_sink.h.
//
// create(): the shared state (camera/windows/farpoint_cam_uapi.h), the media source registered, the camera
// created for the session (MFCreateVirtualCamera through the DLL). Applications see it at once (dark grey
// until Farstation's camera runs). While an application keeps taking pictures (the media source stamps each
// one) on_use(true): the host sends CAM on=1 and Farstation streams its camera's MJPEG frames on a
// connection of their own (add_stream), decoded here into the shared picture (NV12). Two seconds without a
// picture taken: on_use(false), CAM on=0.
#pragma once

#include "../../common/farpoint_cam.h"
#include "../../common/farpoint_platform.h"
#include "../../common/farpoint_tls.h"
#include "../../camera/windows/farpoint_cam_uapi.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
}

#include <sddl.h>

#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace fp {

class CamSinkWin {
public:
    using OnUse = std::function<void(bool on)>;
    using Log = std::function<void(const std::string& json)>;

    ~CamSinkWin() { destroy(); }

    bool create(OnUse on_use, Log log, std::string* why) {
        on_use_ = std::move(on_use);
        log_ = std::move(log);
        // The shared state: SYSTEM, Administrators, LOCAL SERVICE (Frame Server, which hosts the media source).
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, FALSE};
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)", SDDL_REVISION_1, &sd, nullptr))
            sa.lpSecurityDescriptor = sd;
        map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, FP_CAM_MAP_SIZE, FP_CAM_STATE_NAME);
        event_ = CreateEventW(&sa, FALSE, FALSE, FP_CAM_EVENT_NAME);
        if (sd) LocalFree(sd);
        if (map_) st_ = static_cast<fp_cam_state*>(MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, FP_CAM_MAP_SIZE));
        if (!st_ || !event_) { *why = "shared state: error " + std::to_string(GetLastError()); destroy(); return false; }
        std::memset(st_, 0, sizeof *st_);
        st_->width = FP_CAM_W;
        st_->height = FP_CAM_H;
        st_->version = FP_CAM_VERSION;
        // The media source, next to this exe: registered (its CLSID points at it), then the camera created.
        char exe[MAX_PATH];
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string dll = exe;
        dll = dll.substr(0, dll.find_last_of('\\') + 1) + "farpoint_cam.dll";
        dll_ = LoadLibraryA(dll.c_str());
        if (!dll_) { *why = "farpoint_cam.dll: error " + std::to_string(GetLastError()); destroy(); return false; }
        auto reg = reinterpret_cast<HRESULT(__stdcall*)()>(reinterpret_cast<void*>(GetProcAddress(dll_, "DllRegisterServer")));
        auto mk = reinterpret_cast<fp_cam_create_fn>(reinterpret_cast<void*>(GetProcAddress(dll_, "FpCamCreate")));
        remove_ = reinterpret_cast<fp_cam_remove_fn>(reinterpret_cast<void*>(GetProcAddress(dll_, "FpCamRemove")));
        if (!reg || !mk || !remove_) { *why = "farpoint_cam.dll: exports missing"; destroy(); return false; }
        HRESULT hr = reg();
        if (FAILED(hr)) { *why = "registering the media source: " + hex(hr); destroy(); return false; }
        long chr = 0;
        cam_ = mk(&chr);
        if (!cam_) { *why = "MFCreateVirtualCamera: " + hex(HRESULT(chr)); destroy(); return false; }
        stop_ = false;
        watch_ = std::thread([this] { watch(); });
        if (log_) log_("{\"event\":\"camera\",\"virtual\":\"Farpoint camera (Farstation)\",\"w\":" + std::to_string(FP_CAM_W) +
                       ",\"h\":" + std::to_string(FP_CAM_H) + ",\"fps\":" + std::to_string(FP_CAM_FPS) + "}");
        return true;
    }

    // A camera connection from Farstation (its CAM line read): decode its frames into the shared picture.
    void add_stream(std::unique_ptr<TlsConn> conn) {
        end_stream();
        stream_stop_ = false;
        stream_ = std::thread([this, c = std::shared_ptr<TlsConn>(std::move(conn))] { read_loop(*c); c->close(); });
    }

    void destroy() {
        end_stream();
        stop_ = true;
        if (watch_.joinable()) watch_.join();
        if (cam_ && remove_) {
            remove_(cam_);
            if (log_) log_("{\"event\":\"camera\",\"removed\":true}");
        }
        cam_ = nullptr;
        if (st_) UnmapViewOfFile(st_);
        if (map_) CloseHandle(map_);
        if (event_) CloseHandle(event_);
        st_ = nullptr;
        map_ = nullptr;
        event_ = nullptr;
        // (farpoint_cam.dll stays loaded: the camera object's code lives there until the process exits)
    }

private:
    static std::string hex(HRESULT hr) { char b[16]; std::snprintf(b, sizeof b, "0x%08lx", static_cast<unsigned long>(hr)); return b; }

    void end_stream() {
        stream_stop_ = true;
        if (stream_.joinable()) stream_.join();
    }

    // In use while applications keep taking pictures: on after 1 s of it, off after 2 s without.
    void watch() {
        int64_t last_req = 0;
        uint64_t using_since = 0, idle_since = 0;
        bool on = false;
        while (!stop_) {
            Sleep(200);
            int64_t r = st_->requests;
            uint64_t now = mono_ns();
            if (r != last_req) {
                last_req = r;
                idle_since = 0;
                if (!using_since) using_since = now;
                if (!on && now - using_since >= 1000000000ull) { on = true; on_use_(true); }
            } else {
                using_since = 0;
                if (!idle_since) idle_since = now;
                if (on && now - idle_since >= 2000000000ull) { on = false; on_use_(false); }
            }
        }
        if (on) on_use_(false);
    }

    // Exactly n bytes (what came with the CAM line first).
    bool read_exact(TlsConn& c, std::string& pending, void* p, size_t n) {
        char* d = static_cast<char*>(p);
        size_t k = std::min(pending.size(), n);
        std::memcpy(d, pending.data(), k);
        pending.erase(0, k);
        d += k;
        n -= k;
        while (n && !stream_stop_ && !stop_) {
            long long r = c.read(d, n);
            if (r == -2) { wait_socket(c.fd, false, 200); continue; }
            if (r <= 0) return false;
            d += r;
            n -= size_t(r);
        }
        return n == 0;
    }

    // Farstation's frames: CamFrame header, JPEG; each decoded and scaled into the shared picture.
    void read_loop(TlsConn& c) {
        const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
        AVCodecContext* ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!ctx || avcodec_open2(ctx, codec, nullptr) < 0) {
            if (log_) log_("{\"event\":\"error\",\"what\":\"MJPEG decoder\"}");
            avcodec_free_context(&ctx);
            return;
        }
        AVPacket* pkt = av_packet_alloc();
        AVFrame* fr = av_frame_alloc();
        SwsContext* sws = nullptr;
        std::string jpeg, pending = c.take_buffered();
        uint64_t frames = 0, bad = 0, tick = mono_ns();
        uint8_t* pic = reinterpret_cast<uint8_t*>(st_) + FP_CAM_PICTURE_OFFSET;
        while (!stream_stop_ && !stop_) {
            CamFrame h{};
            if (!read_exact(c, pending, &h, sizeof h) || h.magic != CAM_MAGIC || h.bytes == 0 || h.bytes > CAM_MAX_FRAME) break;
            jpeg.resize(h.bytes);
            if (!read_exact(c, pending, jpeg.data(), h.bytes)) break;
            pkt->data = reinterpret_cast<uint8_t*>(jpeg.data());
            pkt->size = int(h.bytes);
            if (avcodec_send_packet(ctx, pkt) < 0 || avcodec_receive_frame(ctx, fr) < 0) { bad++; continue; }
            sws = sws_getCachedContext(sws, fr->width, fr->height, AVPixelFormat(fr->format), FP_CAM_W, FP_CAM_H, AV_PIX_FMT_NV12,
                                       SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!sws) { bad++; continue; }
            uint8_t* dst[2] = {pic, pic + FP_CAM_W * FP_CAM_H};
            int stride[2] = {FP_CAM_W, FP_CAM_W};
            InterlockedIncrement64(const_cast<LONG64*>(reinterpret_cast<volatile LONG64*>(&st_->seq)));   // odd: writing
            sws_scale(sws, fr->data, fr->linesize, 0, fr->height, dst, stride);
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            st_->picture_qpc = q.QuadPart;
            st_->has_picture = 1;
            InterlockedIncrement64(const_cast<LONG64*>(reinterpret_cast<volatile LONG64*>(&st_->seq)));   // even: done
            SetEvent(event_);   // the media source hands it out now
            frames++;
            uint64_t now = mono_ns();
            if (now - tick >= 5000000000ull) {
                if (log_) log_("{\"kind\":\"host_camera\",\"fps\":" + std::to_string(double(frames) * 1e9 / double(now - tick)) +
                               ",\"bad\":" + std::to_string(bad) + ",\"src\":\"" + std::to_string(fr->width) + "x" +
                               std::to_string(fr->height) + "\"}");
                frames = bad = 0;
                tick = now;
            }
        }
        st_->has_picture = 0;   // (back to grey until the camera runs again)
        sws_freeContext(sws);
        av_frame_free(&fr);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
    }

    OnUse on_use_;
    Log log_;
    HANDLE map_ = nullptr, event_ = nullptr;
    fp_cam_state* st_ = nullptr;
    HMODULE dll_ = nullptr;
    void* cam_ = nullptr;
    fp_cam_remove_fn remove_ = nullptr;
    std::atomic<bool> stop_{true}, stream_stop_{true};
    std::thread watch_, stream_;
};

}  // namespace fp
