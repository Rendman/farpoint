// The Windows host's Farstation audio devices: a speaker and a microphone that are always present and are
// Windows' defaults, so applications (games, Discord) never see an audio device come or go; Farstation
// switches its own output and microphone in its sidebar. (Fallout 76 loses its audio for good when the
// devices change under it.)
//
// Two ways to have them:
//   farpoint-audio        driver/windows-audio: "Speakers (Farstation)" and "Microphone (Farstation)". A kernel
//                         driver: needs Microsoft's signature (attestation) or test mode, and games with
//                         anti-cheat (Fallout 76) refuse to run in test mode.
//   Virtual Audio Cable   (VAC, Muzychenko; signed, installed by the user) with two cables:
//                           cable 1 playback  -> "Farstation", the default output (the host's loopback takes it);
//                                                its recording side is hidden
//                           cable 2 playback  -> "Farpoint microphone feed": the host plays Farstation's microphone
//                                                into it
//                           cable 2 recording -> "Farstation", the default input (what applications record)
//                         The host names the endpoints itself ("Line 1" / "Line 2" as VAC installs them).
// farpoint-audio wins when both are there.
//
//   FarstationAudio::find()          which endpoints (VAC: named, hidden and set to 48 kHz on the way)
//   FarstationAudio::make_default()  both made the default for every role (console, multimedia, communications)
//   MicOut                           Farstation's microphone into the microphone device, through a jitter buffer;
//                                    whether an application records
// What plays on the speakers is taken by the host's WASAPI loopback (they are the default output device).
#pragma once

#include "../../common/farpoint_proto.h"
#include "../../driver/windows-audio/farpoint_audio_uapi.h"

#include <mmreg.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fp {

// IPolicyConfig (undocumented, stable since Windows 7; what every "set default device" tool uses).
// {f8679f50-850a-41cf-9c72-430f290290c8}, coclass CPolicyConfigClient {870af99c-171d-4f9e-af0d-e63df40c2bc9}.
struct IPolicyConfigFp : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, BOOL fx_store, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, BOOL fx_store, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR id, ERole role) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};

inline std::string audio_hex(HRESULT hr) { char b[16]; std::snprintf(b, sizeof b, "0x%08lx", static_cast<unsigned long>(hr)); return b; }

struct AudioEndpoints {
    std::string backend;      // "farpoint-audio", "vac", "" (none)
    std::wstring speakers;    // render endpoint: the default output
    std::wstring mic;         // capture endpoint: the default input
    std::wstring mic_feed;    // VAC: the render endpoint the host plays the microphone into
};

class FarstationAudio {
public:
    static constexpr const wchar_t* kName = L"Farstation";
    static constexpr const wchar_t* kFeedName = L"Farpoint microphone feed";

    // The Farstation endpoints. VAC's are named (and cable 1's recording side hidden, the formats set to
    // 48 kHz) the first time; what that did goes to *setup.
    static AudioEndpoints find(std::string* setup = nullptr) {
        AudioEndpoints r;
        std::vector<Ep> eps = list();
        for (auto& e : eps) {
            if (e.iface != kName) continue;
            (e.flow == eRender ? r.speakers : r.mic) = e.id;
        }
        if (!r.speakers.empty() || !r.mic.empty()) { r.backend = "farpoint-audio"; return r; }
        // VAC: ours by the names given here, or cable 1 / 2 as installed.
        std::wstring line1_rec;
        bool spk_named = false, mic_named = false, feed_named = false;
        for (auto& e : eps) {
            if (e.iface.find(L"Virtual Audio Cable") == std::wstring::npos) continue;
            if (e.flow == eRender && e.desc == kName) { r.speakers = e.id; spk_named = true; }
            else if (e.flow == eRender && e.desc == L"Line 1" && !spk_named) r.speakers = e.id;
            else if (e.flow == eCapture && e.desc == kName) { r.mic = e.id; mic_named = true; }
            else if (e.flow == eCapture && e.desc == L"Line 2" && !mic_named) r.mic = e.id;
            else if (e.flow == eRender && e.desc == kFeedName) { r.mic_feed = e.id; feed_named = true; }
            else if (e.flow == eRender && e.desc == L"Line 2" && !feed_named) r.mic_feed = e.id;
            else if (e.flow == eCapture && e.desc == L"Line 1") line1_rec = e.id;
        }
        if (r.mic.empty() || r.mic_feed.empty()) r.mic.clear(), r.mic_feed.clear();   // a microphone needs both sides
        if (r.speakers.empty() && r.mic.empty()) return r;
        r.backend = "vac";
        std::string done;
        auto note = [&](const std::string& s) { done += (done.empty() ? "" : ", ") + s; };
        if (!r.speakers.empty() && !spk_named) note("cable 1 playback named: " + set_desc(r.speakers, kName));
        if (!r.mic.empty() && !mic_named) note("cable 2 recording named: " + set_desc(r.mic, kName));
        if (!r.mic_feed.empty() && !feed_named) note("cable 2 playback named: " + set_desc(r.mic_feed, kFeedName));
        if (!line1_rec.empty() && !r.speakers.empty()) note("cable 1 recording hidden: " + hide(line1_rec));
        for (auto* id : {&r.speakers, &r.mic, &r.mic_feed})
            if (!id->empty()) { std::string f = ensure_48k(*id); if (!f.empty()) note(f); }
        if (setup) *setup = done;
        return r;
    }
    // The Farstation endpoint (render: the speakers, capture: the microphone): its id, or "".
    static std::wstring endpoint(EDataFlow flow) {
        AudioEndpoints e = find();
        return flow == eRender ? e.speakers : e.mic;
    }
    // Whether the endpoint is the default for that role now.
    static bool is_default(EDataFlow flow, ERole role, const std::wstring& id) {
        using Microsoft::WRL::ComPtr;
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> d;
        LPWSTR cur = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
            FAILED(en->GetDefaultAudioEndpoint(flow, role, &d)) || FAILED(d->GetId(&cur)))
            return false;
        bool same = id == cur;
        CoTaskMemFree(cur);
        return same;
    }
    // Both Farstation endpoints the default for every role (only what isn't already). What it did, for the log.
    static std::string make_default() {
        AudioEndpoints e = find();
        if (e.backend.empty()) return "no Farstation audio devices (farpoint-audio or Virtual Audio Cable)";
        Microsoft::WRL::ComPtr<IPolicyConfigFp> pc;
        HRESULT hr = policy(pc);
        if (FAILED(hr)) return "policy config: " + audio_hex(hr);
        std::string done;
        for (auto [flow, id] : {std::pair<EDataFlow, std::wstring>{eRender, e.speakers}, {eCapture, e.mic}}) {
            if (id.empty()) continue;
            for (ERole role : {eConsole, eMultimedia, eCommunications}) {
                if (is_default(flow, role, id)) continue;
                hr = pc->SetDefaultEndpoint(id.c_str(), role);
                done += std::string(done.empty() ? "" : ", ") + (flow == eRender ? "speakers" : "microphone") + "/" +
                        (role == eConsole ? "console" : role == eMultimedia ? "multimedia" : "communications") +
                        (SUCCEEDED(hr) ? "" : " failed " + audio_hex(hr));
            }
        }
        return done.empty() ? "already the defaults" : "made default: " + done;
    }

private:
    struct Ep { std::wstring id, desc, iface; EDataFlow flow; };
    static std::vector<Ep> list() {
        using Microsoft::WRL::ComPtr;
        std::vector<Ep> out;
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDeviceCollection> col;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
            FAILED(en->EnumAudioEndpoints(eAll, DEVICE_STATE_ACTIVE, &col)))
            return out;
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            ComPtr<IMMDevice> d;
            ComPtr<IMMEndpoint> ep;
            ComPtr<IPropertyStore> ps;
            if (FAILED(col->Item(i, &d)) || FAILED(d.As(&ep)) || FAILED(d->OpenPropertyStore(STGM_READ, &ps))) continue;
            Ep e;
            if (FAILED(ep->GetDataFlow(&e.flow))) continue;
            e.desc = prop(ps.Get(), PKEY_Device_DeviceDesc);
            e.iface = prop(ps.Get(), PKEY_DeviceInterface_FriendlyName);
            LPWSTR id = nullptr;
            if (FAILED(d->GetId(&id))) continue;
            e.id = id;
            CoTaskMemFree(id);
            out.push_back(std::move(e));
        }
        return out;
    }
    static std::wstring prop(IPropertyStore* ps, const PROPERTYKEY& k) {
        PROPVARIANT v;
        PropVariantInit(&v);
        std::wstring s;
        if (SUCCEEDED(ps->GetValue(k, &v)) && v.vt == VT_LPWSTR && v.pwszVal) s = v.pwszVal;
        PropVariantClear(&v);
        return s;
    }
    static HRESULT policy(Microsoft::WRL::ComPtr<IPolicyConfigFp>& pc) {
        static const CLSID kPolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};
        static const IID kIPolicyConfig = {0xf8679f50, 0x850a, 0x41cf, {0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8}};
        return CoCreateInstance(kPolicyConfigClient, nullptr, CLSCTX_ALL, kIPolicyConfig, reinterpret_cast<void**>(pc.GetAddressOf()));
    }
    // The endpoint's name (what Sound settings' rename sets): shown as "<name> (Virtual Audio Cable)".
    static std::string set_desc(const std::wstring& id, const wchar_t* name) {
        Microsoft::WRL::ComPtr<IPolicyConfigFp> pc;
        HRESULT hr = policy(pc);
        if (SUCCEEDED(hr)) {
            PROPVARIANT v;
            PropVariantInit(&v);
            v.vt = VT_LPWSTR;
            v.pwszVal = const_cast<wchar_t*>(name);
            hr = pc->SetPropertyValue(id.c_str(), FALSE, PKEY_Device_DeviceDesc, &v);   // (v not cleared: not ours)
        }
        return SUCCEEDED(hr) ? "ok" : "failed " + audio_hex(hr);
    }
    static std::string hide(const std::wstring& id) {
        Microsoft::WRL::ComPtr<IPolicyConfigFp> pc;
        HRESULT hr = policy(pc);
        if (SUCCEEDED(hr)) hr = pc->SetEndpointVisibility(id.c_str(), 0);
        return SUCCEEDED(hr) ? "ok" : "failed " + audio_hex(hr);
    }
    // The host's loopback and microphone want 48 kHz (Farpoint's rate): the endpoint's format, if it isn't.
    static std::string ensure_48k(const std::wstring& id) {
        Microsoft::WRL::ComPtr<IPolicyConfigFp> pc;
        if (FAILED(policy(pc))) return "";
        WAVEFORMATEX* cur = nullptr;
        if (FAILED(pc->GetDeviceFormat(id.c_str(), 0, &cur)) || !cur) return "";
        bool ok = cur->nSamplesPerSec == unsigned(AUDIO_RATE);
        CoTaskMemFree(cur);
        if (ok) return "";
        WAVEFORMATEXTENSIBLE dev{}, mix{};
        auto fill = [](WAVEFORMATEXTENSIBLE& f, WORD bits, const GUID& sub) {
            f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            f.Format.nChannels = 2;
            f.Format.nSamplesPerSec = AUDIO_RATE;
            f.Format.wBitsPerSample = bits;
            f.Format.nBlockAlign = WORD(2 * bits / 8);
            f.Format.nAvgBytesPerSec = f.Format.nSamplesPerSec * f.Format.nBlockAlign;
            f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            f.Samples.wValidBitsPerSample = bits;
            f.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
            f.SubFormat = sub;
        };
        fill(dev, 16, KSDATAFORMAT_SUBTYPE_PCM);          // (VAC has no float formats)
        fill(mix, 32, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        HRESULT hr = pc->SetDeviceFormat(id.c_str(), &dev.Format, &mix.Format);
        return "48 kHz format: " + std::string(SUCCEEDED(hr) ? "set" : "failed " + audio_hex(hr));
    }
};

// Farstation's microphone (mono float, 48 kHz) into the microphone device, through a jitter buffer: when the
// device has run dry (silence filled in since the last write: the network held packets back), target_ms of
// silence goes in first, and the target grows (to kMaxMs) so the same jitter doesn't run it dry again; it
// shrinks back 1 ms per 10 s without a dry-out (to kMinMs).
class MicOut {
public:
    virtual ~MicOut() = default;
    virtual bool recording() const = 0;          // an application has the microphone open
    virtual std::string format() const = 0;      // for the log
    virtual std::string device() const = 0;      // for the log

    void write(const float* mono, size_t frames) {
        int64_t dropped = silence_frames();
        uint64_t now = mono_ns();
        bool dry = dropped != last_dropped_ || queued_frames() <= 0;
        last_dropped_ = dropped;
        if (dry) {
            // (a capture's first 1.5 s don't count: Farstation's capture starts unevenly)
            if (started_ && now - started_ns_ > 1500000000ull) { dryouts_++; target_ms_ = std::min(kMaxMs, target_ms_ + 10); }
            if (!started_) started_ns_ = now;
            started_ = true;
            push(nullptr, size_t(AUDIO_RATE / 1000 * target_ms_));
            last_dry_ns_ = now;
        } else if (now - last_dry_ns_ > 10000000000ull && target_ms_ > kMinMs) {
            target_ms_--;
            last_dry_ns_ = now;
        }
        fill_ms_sum_ += double(queued_frames()) / (AUDIO_RATE / 1000.0);
        fill_n_++;
        push(mono, frames);
    }
    virtual int64_t silence_frames() const = 0;   // frames of silence filled in by the device side, ever
    // For the log, since the last call: dry-outs, the mean queued ms, the jitter target.
    std::string stats() {
        char b[128];
        std::snprintf(b, sizeof b, "\"dryouts\":%u,\"queued_ms\":%.1f,\"target_ms\":%d", dryouts_, fill_n_ ? fill_ms_sum_ / fill_n_ : 0.0,
                      target_ms_);
        dryouts_ = 0;
        fill_ms_sum_ = 0;
        fill_n_ = 0;
        return b;
    }
    void reset() { started_ = false; target_ms_ = kMinMs; }   // a new capture: its start-up isn't jitter

protected:
    static constexpr int kMinMs = 30, kMaxMs = 60;
    virtual int64_t queued_frames() const = 0;               // written, not yet taken by the device side
    virtual void push(const float* mono, size_t frames) = 0;   // nullptr: silence

private:
    int target_ms_ = kMinMs;
    int64_t last_dropped_ = 0;
    uint64_t last_dry_ns_ = 0, started_ns_ = 0;
    bool started_ = false;
    unsigned dryouts_ = 0;
    double fill_ms_sum_ = 0;
    unsigned fill_n_ = 0;
};

// farpoint-audio: the driver's shared region, mapped for the host's lifetime (a pending IOCTL_FP_AUDIO_MAP
// holds it); the driver reads the capture ring in real time (and skips ahead past FP_AUDIO_CAPTURE_MAX_MS).
class DriverMic : public MicOut {
public:
    ~DriverMic() override { close(); }
    bool open(std::string* why) {
        close();
        h_ = CreateFileW(FP_AUDIO_DEVICE_PATH, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) { *why = "farpoint-audio control device: error " + std::to_string(GetLastError()); return false; }
        mem_ = VirtualAlloc(nullptr, FP_AUDIO_MAP_SIZE, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        ov_.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!mem_ || !ov_.hEvent) { *why = "memory"; close(); return false; }
        if (DeviceIoControl(h_, IOCTL_FP_AUDIO_MAP, nullptr, 0, mem_, FP_AUDIO_MAP_SIZE, nullptr, &ov_) || GetLastError() != ERROR_IO_PENDING) {
            *why = "map: error " + std::to_string(GetLastError()) + " (another host has it?)";
            close();
            return false;
        }
        pending_ = true;
        sh_ = static_cast<fp_audio_shared*>(mem_);
        for (int i = 0; i < 50 && sh_->version != FP_AUDIO_VERSION; ++i) Sleep(10);   // (the driver fills it in at once)
        if (sh_->version != FP_AUDIO_VERSION) { *why = "driver version " + std::to_string(sh_->version); close(); return false; }
        return true;
    }
    void close() {
        if (pending_) {
            CancelIoEx(h_, &ov_);
            DWORD n;
            GetOverlappedResult(h_, &ov_, &n, TRUE);   // (the driver has let go of the memory)
            pending_ = false;
        }
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
        if (ov_.hEvent) CloseHandle(ov_.hEvent);
        ov_.hEvent = nullptr;
        if (mem_) VirtualFree(mem_, 0, MEM_RELEASE);
        mem_ = nullptr;
        sh_ = nullptr;
    }
    bool recording() const override { return sh_ && sh_->capture_running; }
    std::string device() const override { return "Microphone (Farstation)"; }
    std::string format() const override {
        if (!sh_) return "";
        return std::to_string(sh_->capture.rate) + " Hz, " + std::to_string(sh_->capture.channels) + " ch, " +
               std::to_string(sh_->capture.bits) + (sh_->capture.is_float ? "-bit float" : "-bit");
    }
    int64_t silence_frames() const override { unsigned f = frame(); return sh_ && f ? sh_->capture.dropped / f : 0; }

protected:
    int64_t queued_frames() const override { unsigned f = frame(); return sh_ && f ? (sh_->capture.write - sh_->capture.read) / f : 0; }
    void push(const float* mono, size_t frames) override {
        if (!sh_) return;
        const fp_audio_ring& r = sh_->capture;
        unsigned ch = r.channels ? r.channels : 2, bytes = r.bits / 8, fr = ch * bytes;
        if (!fr || r.rate != uint32_t(AUDIO_RATE)) return;   // (the driver offers 48 kHz only)
        tmp_.assign(frames * fr, 0);
        if (mono) {
            uint8_t* o = tmp_.data();
            for (size_t i = 0; i < frames; ++i) {
                float v = std::clamp(mono[i], -1.0f, 1.0f);
                for (unsigned c = 0; c < ch; ++c, o += bytes) {
                    if (r.is_float && bytes == 4) std::memcpy(o, &v, 4);
                    else if (bytes == 4) { int32_t s = int32_t(std::lround(double(v) * 2147483647.0)); std::memcpy(o, &s, 4); }
                    else if (bytes == 2) { int16_t s = int16_t(std::lround(v * 32767.0f)); std::memcpy(o, &s, 2); }
                }
            }
        }
        put(tmp_.data(), tmp_.size());
    }

private:
    unsigned frame() const { return sh_ ? (sh_->capture.channels ? sh_->capture.channels : 2) * (sh_->capture.bits / 8) : 0; }
    void put(const uint8_t* p, size_t n) {
        uint8_t* ring = FP_AUDIO_CAPTURE_DATA(sh_);
        int64_t w = sh_->capture.write;
        while (n) {
            size_t off = size_t(w % FP_AUDIO_RING_BYTES), run = std::min<size_t>(n, FP_AUDIO_RING_BYTES - off);
            std::memcpy(ring + off, p, run);
            p += run;
            n -= run;
            w += int64_t(run);
        }
        MemoryBarrier();
        sh_->capture.write = w;   // (the driver reads up to here)
    }
    HANDLE h_ = INVALID_HANDLE_VALUE;
    OVERLAPPED ov_{};
    void* mem_ = nullptr;
    fp_audio_shared* sh_ = nullptr;
    bool pending_ = false;
    std::vector<uint8_t> tmp_;
};

// Virtual Audio Cable: the host plays the microphone into cable 2's playback side (shared mode, event driven,
// kept ~1.5 engine periods ahead); applications record it from cable 2's recording side. The playback runs
// for the host's lifetime (silence when there's nothing), so the cable never starts or stops under them.
// Whether an application records: an active audio session on the recording side (checked twice a second).
class VacMic : public MicOut {
public:
    ~VacMic() override { stop(); }
    bool open(const std::wstring& feed, const std::wstring& mic, std::string* why) {
        stop();
        std::promise<std::string> ready;
        auto f = ready.get_future();
        run_ = true;
        th_ = std::thread([this, feed, mic, p = std::move(ready)]() mutable { loop(feed, mic, p); });
        *why = f.get();
        if (!why->empty()) { stop(); return false; }
        return true;
    }
    void stop() {
        run_ = false;
        if (th_.joinable()) th_.join();
    }
    bool recording() const override { return rec_.load(); }
    std::string device() const override { return "Farstation (Virtual Audio Cable)"; }
    std::string format() const override { return fmt_; }
    int64_t silence_frames() const override { return silence_.load(); }

protected:
    int64_t queued_frames() const override {
        std::lock_guard<std::mutex> l(m_);
        return int64_t(w_ - r_);
    }
    void push(const float* mono, size_t frames) override {
        std::lock_guard<std::mutex> l(m_);
        for (size_t i = 0; i < frames; ++i) ring_[(w_ + i) % kRing] = mono ? std::clamp(mono[i], -1.0f, 1.0f) : 0.0f;
        w_ += frames;
        // More than FP_AUDIO_CAPTURE_MAX_MS waiting (Farstation's clock ahead, or a burst): skip ahead.
        uint64_t max = uint64_t(AUDIO_RATE / 1000 * FP_AUDIO_CAPTURE_MAX_MS);
        if (w_ - r_ > max) r_ = w_ - max;
    }

private:
    static constexpr size_t kRing = size_t(AUDIO_RATE);   // 1 s
    void loop(const std::wstring& feed, const std::wstring& mic, std::promise<std::string>& ready) {
        using Microsoft::WRL::ComPtr;
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::string err;
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> fd, md;
        ComPtr<IAudioClient> ac;
        ComPtr<IAudioRenderClient> rc;
        ComPtr<IAudioSessionManager2> sm;
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        WAVEFORMATEX* fmt = nullptr;
        UINT32 buf = 0;
        REFERENCE_TIME period = 0;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        if (FAILED(hr)) err = "device enumerator " + audio_hex(hr);
        else if (FAILED(hr = en->GetDevice(feed.c_str(), &fd))) err = "microphone feed endpoint " + audio_hex(hr);
        else if (FAILED(hr = en->GetDevice(mic.c_str(), &md))) err = "microphone endpoint " + audio_hex(hr);
        else if (FAILED(hr = md->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(sm.GetAddressOf()))))
            err = "microphone sessions " + audio_hex(hr);
        else if (FAILED(hr = fd->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(ac.GetAddressOf()))))
            err = "feed audio client " + audio_hex(hr);
        else if (FAILED(hr = ac->GetMixFormat(&fmt))) err = "feed mix format " + audio_hex(hr);
        bool is_float = false;
        if (err.empty()) {
            is_float = fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                       (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                        reinterpret_cast<WAVEFORMATEXTENSIBLE*>(fmt)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
            if (fmt->nSamplesPerSec != unsigned(AUDIO_RATE) || !(is_float || fmt->wBitsPerSample == 16) || !fmt->nChannels)
                err = "feed format " + std::to_string(fmt->nSamplesPerSec) + " Hz " + std::to_string(fmt->wBitsPerSample) + " bit: needs 48000 Hz";
            else if (FAILED(hr = ac->GetDevicePeriod(&period, nullptr))) err = "feed period " + audio_hex(hr);
            else if (FAILED(hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 4 * period, 0, fmt, nullptr)))
                err = "feed initialize " + audio_hex(hr);
            else if (FAILED(hr = ac->SetEventHandle(ev)) || FAILED(hr = ac->GetBufferSize(&buf)) ||
                     FAILED(hr = ac->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(rc.GetAddressOf()))))
                err = "feed render client " + audio_hex(hr);
        }
        unsigned ch = fmt ? fmt->nChannels : 2;
        if (fmt) fmt_ = std::to_string(fmt->nSamplesPerSec) + " Hz, " + std::to_string(ch) + " ch, " + (is_float ? "float" : "16-bit") +
                        ", period " + std::to_string(period / 10000.0).substr(0, 4) + " ms";
        if (fmt) CoTaskMemFree(fmt);
        if (err.empty() && FAILED(hr = ac->Start())) err = "feed start " + audio_hex(hr);
        ready.set_value(err);
        if (!err.empty()) { CloseHandle(ev); CoUninitialize(); return; }
        UINT32 target = std::min<UINT32>(buf, UINT32(period * AUDIO_RATE / 10000000 * 3 / 2));
        uint64_t last_check = 0;
        std::vector<float> tmp;
        while (run_) {
            WaitForSingleObject(ev, 100);
            UINT32 pad = 0;
            if (FAILED(ac->GetCurrentPadding(&pad))) break;
            if (pad < target) {
                UINT32 n = target - pad;
                BYTE* d = nullptr;
                if (SUCCEEDED(rc->GetBuffer(n, &d))) {
                    tmp.resize(n);
                    size_t have = 0;
                    {
                        std::lock_guard<std::mutex> l(m_);
                        have = size_t(std::min<uint64_t>(n, w_ - r_));
                        for (size_t i = 0; i < have; ++i) tmp[i] = ring_[(r_ + i) % kRing];
                        r_ += have;
                    }
                    if (have < n) { std::fill(tmp.begin() + have, tmp.end(), 0.0f); silence_ += int64_t(n - have); }
                    for (UINT32 i = 0; i < n; ++i)
                        for (unsigned c = 0; c < ch; ++c) {
                            if (is_float) reinterpret_cast<float*>(d)[i * ch + c] = tmp[i];
                            else reinterpret_cast<int16_t*>(d)[i * ch + c] = int16_t(std::lround(tmp[i] * 32767.0f));
                        }
                    rc->ReleaseBuffer(n, 0);
                }
            }
            uint64_t now = mono_ns();
            if (now - last_check >= 500000000ull) {
                last_check = now;
                rec_ = any_active(sm.Get());
            }
        }
        ac->Stop();
        CloseHandle(ev);
        CoUninitialize();
    }
    static bool any_active(IAudioSessionManager2* sm) {
        Microsoft::WRL::ComPtr<IAudioSessionEnumerator> se;
        int n = 0;
        if (FAILED(sm->GetSessionEnumerator(&se)) || FAILED(se->GetCount(&n))) return false;
        for (int i = 0; i < n; ++i) {
            Microsoft::WRL::ComPtr<IAudioSessionControl> sc;
            AudioSessionState st;
            if (SUCCEEDED(se->GetSession(i, &sc)) && SUCCEEDED(sc->GetState(&st)) && st == AudioSessionStateActive) return true;
        }
        return false;
    }
    std::thread th_;
    std::atomic<bool> run_{false}, rec_{false};
    std::atomic<int64_t> silence_{0};
    std::string fmt_;
    mutable std::mutex m_;
    std::vector<float> ring_ = std::vector<float>(kRing);
    uint64_t w_ = 0, r_ = 0;
};


// Virtual Audio Cable with at least two cables (the installer, with the host service stopped: VAC restarts
// its driver to change the number, which it can't while a cable is in use). The setting is in two places,
// as VAC's own setregdword.cmd writes it: the application key and the driver's parameters (read at start).
// 0: ready (what it did in *what); 2: VAC not installed; 1: failed.
inline int setup_vac(std::string* what) {
    const wchar_t* app = L"SOFTWARE\\EuMus Design\\Virtual Audio Cable\\4";
    const wchar_t* drv = L"SYSTEM\\CurrentControlSet\\Services\\VirtualAudioCable_83ed7f0e\\Parameters";
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\VirtualAudioCable_83ed7f0e", 0, KEY_READ, &k)) {
        *what = "Virtual Audio Cable is not installed";
        return 2;
    }
    RegCloseKey(k);
    DWORD cables = 1, size = sizeof cables;
    RegGetValueW(HKEY_LOCAL_MACHINE, drv, L"Number of cables", RRF_RT_REG_DWORD, nullptr, &cables, &size);
    if (cables >= 2) { *what = "Virtual Audio Cable: " + std::to_string(cables) + " cables, ready"; return 0; }
    DWORD two = 2;
    for (const wchar_t* key : {app, drv}) {
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) ||
            RegSetValueExW(k, L"Number of cables", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&two), sizeof two)) {
            *what = "Virtual Audio Cable: cannot set the number of cables (run as administrator)";
            return 1;
        }
        RegCloseKey(k);
    }
    // The driver reads it when it starts: restart its device (else from the next boot).
    int rc = std::system("pnputil /restart-device \"ROOT\\{83ED7F0E-2028-4956-B0B4-39C76FDAEF1D}\\0000\" >nul 2>&1");
    *what = std::string("Virtual Audio Cable: set to 2 cables") + (rc == 0 ? ", driver restarted" : " (takes effect after a restart)");
    return 0;
}

}  // namespace fp
