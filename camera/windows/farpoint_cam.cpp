// farpoint-cam: the virtual camera "Farpoint camera (Farstation)" on Windows 11, a Media Foundation media
// source (COM in-process server) for MFCreateVirtualCamera. Interface: farpoint_cam_uapi.h.
//
// Windows' Frame Server creates it through IMFActivate (CLSID FP_CAM_CLSID) when an application opens the
// camera. One NV12 stream, FP_CAM_W x FP_CAM_H at FP_CAM_FPS: each picture the application asks for is the
// newest one the host put in the shared state (or dark grey until there is one). What Frame Server needs
// (Microsoft's VirtualCamera sample, Windows-Camera/Samples/VirtualCamera): the source implements
// IMFMediaSourceEx, IMFGetService and IKsControl, the stream IMFMediaStream2; the stream carries category
// PINNAME_VIDEO_CAPTURE, a stream id, FRAMESERVER_SHARED and FRAMESOURCE_TYPES color; the source a sensor
// profile collection with the legacy profile; sample times from MFGetSystemTime (QPC).
//
// Also exported for the host (C, __stdcall): FpCamCreate / FpCamRemove (MFCreateVirtualCamera, session
// lifetime, all users), DllRegisterServer / DllUnregisterServer.
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <initguid.h>
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfvirtualcamera.h>
#include <wrl/client.h>
#include <wrl/implements.h>

#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "farpoint_cam_uapi.h"

using Microsoft::WRL::ChainInterfaces;
using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

namespace {

const CLSID kClsid = FP_CAM_CLSID_INIT;
HMODULE g_module = nullptr;
constexpr DWORD kStreamId = 0;
constexpr LONGLONG kFrameTime = 10000000ll / FP_CAM_FPS;   // 100 ns units

HRESULT make_media_type(IMFMediaType** out) {
    ComPtr<IMFMediaType> t;
    HRESULT hr = MFCreateMediaType(&t);
    if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    if (SUCCEEDED(hr)) hr = MFSetAttributeSize(t.Get(), MF_MT_FRAME_SIZE, FP_CAM_W, FP_CAM_H);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(t.Get(), MF_MT_FRAME_RATE, FP_CAM_FPS, 1);
    if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(t.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_FIXED_SIZE_SAMPLES, TRUE);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_SAMPLE_SIZE, FP_CAM_NV12_SIZE);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_DEFAULT_STRIDE, FP_CAM_W);
    if (SUCCEEDED(hr)) hr = t->SetUINT32(MF_MT_AVG_BITRATE, UINT32(uint64_t(FP_CAM_NV12_SIZE) * 8 * FP_CAM_FPS));
    if (SUCCEEDED(hr)) *out = t.Detach();
    return hr;
}

// The stream's attributes (on the stream and its descriptor alike).
HRESULT set_stream_attributes(IMFAttributes* a) {
    HRESULT hr = a->SetGUID(MF_DEVICESTREAM_STREAM_CATEGORY, PINNAME_VIDEO_CAPTURE);
    if (SUCCEEDED(hr)) hr = a->SetUINT32(MF_DEVICESTREAM_STREAM_ID, kStreamId);
    if (SUCCEEDED(hr)) hr = a->SetUINT32(MF_DEVICESTREAM_FRAMESERVER_SHARED, 1);
    if (SUCCEEDED(hr)) hr = a->SetUINT32(MF_DEVICESTREAM_ATTRIBUTE_FRAMESOURCE_TYPES, MFFrameSourceTypes_Color);
    return hr;
}

// The host's shared state, opened when first needed (the host creates it with the camera).
class SharedPicture {
public:
    ~SharedPicture() {
        if (st_) UnmapViewOfFile(st_);
        if (map_) CloseHandle(map_);
        if (event_) CloseHandle(event_);
    }
    // The host's new-picture event (null while the host's state isn't there).
    HANDLE event() { open(); return event_; }
    // Copies the newest picture into an NV12 buffer (pitch: its row pitch). False: none (grey then).
    bool copy_to(BYTE* dst, LONG pitch) {
        if (!open()) return false;
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        st_->request_qpc = q.QuadPart;
        InterlockedIncrement64(const_cast<LONG64*>(reinterpret_cast<volatile LONG64*>(&st_->requests)));
        const BYTE* src = reinterpret_cast<const BYTE*>(st_) + FP_CAM_PICTURE_OFFSET;
        for (int attempt = 0; attempt < 3; ++attempt) {
            int64_t s1 = st_->seq;
            if (s1 & 1) { Sleep(1); continue; }
            if (!st_->has_picture || st_->width != FP_CAM_W || st_->height != FP_CAM_H) return false;
            for (int y = 0; y < FP_CAM_H * 3 / 2; ++y) std::memcpy(dst + size_t(y) * pitch, src + size_t(y) * FP_CAM_W, FP_CAM_W);
            MemoryBarrier();
            if (st_->seq == s1) return true;
        }
        return false;
    }

private:
    bool open() {
        if (st_) return true;
        DWORD now = GetTickCount();
        if (now - last_try_ < 1000 && last_try_) return false;   // (not there: try again in a second)
        last_try_ = now;
        map_ = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, FP_CAM_STATE_NAME);
        if (!map_) return false;
        st_ = static_cast<fp_cam_state*>(MapViewOfFile(map_, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, FP_CAM_MAP_SIZE));
        if (st_ && !event_) event_ = OpenEventW(SYNCHRONIZE, FALSE, FP_CAM_EVENT_NAME);
        if (!st_ || st_->version != FP_CAM_VERSION) {
            if (st_) UnmapViewOfFile(st_);
            CloseHandle(map_);
            st_ = nullptr;
            map_ = nullptr;
            return false;
        }
        return true;
    }
    HANDLE map_ = nullptr, event_ = nullptr;
    fp_cam_state* st_ = nullptr;
    DWORD last_try_ = 0;
};

// ---------------------------------------------------------------- stream

// (WRL answers QueryInterface only for the interfaces listed: the bases are chained in explicitly.)
class Stream : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ChainInterfaces<IMFMediaStream2, IMFMediaStream, IMFMediaEventGenerator>> {
public:
    HRESULT init(IMFMediaSource* source, IMFStreamDescriptor* sd) {
        source_ = source;
        sd_ = sd;
        HRESULT hr = MFCreateEventQueue(&queue_);
        if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attrs_, 8);
        if (SUCCEEDED(hr)) hr = set_stream_attributes(attrs_.Get());
        return hr;
    }
    IMFAttributes* attributes() { return attrs_.Get(); }

    ~Stream() { end_pacer(); }

    void start(const PROPVARIANT* when) {
        {
            std::lock_guard<std::mutex> l(m_);
            if (shutdown_) return;
            state_ = MF_STREAM_STATE_RUNNING;
            queue_->QueueEventParamVar(MEStreamStarted, GUID_NULL, S_OK, when);
        }
        start_pacer();
    }
    void stop() {
        end_pacer();
        std::lock_guard<std::mutex> l(m_);
        if (shutdown_) return;
        state_ = MF_STREAM_STATE_STOPPED;
        pending_.clear();
        queue_->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
    }
    void shut() {
        end_pacer();
        std::lock_guard<std::mutex> l(m_);
        if (shutdown_) return;
        shutdown_ = true;
        pending_.clear();
        if (queue_) queue_->Shutdown();
        source_.Reset();
    }

    // IMFMediaEventGenerator
    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** e) override {
        ComPtr<IMFMediaEventQueue> q;
        { std::lock_guard<std::mutex> l(m_); if (shutdown_) return MF_E_SHUTDOWN; q = queue_; }
        return q->GetEvent(flags, e);   // (may block: no lock held)
    }
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* st) override {
        std::lock_guard<std::mutex> l(m_);
        return shutdown_ ? MF_E_SHUTDOWN : queue_->BeginGetEvent(cb, st);
    }
    IFACEMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override {
        std::lock_guard<std::mutex> l(m_);
        return shutdown_ ? MF_E_SHUTDOWN : queue_->EndGetEvent(r, e);
    }
    IFACEMETHODIMP QueueEvent(MediaEventType t, REFGUID g, HRESULT s, const PROPVARIANT* v) override {
        std::lock_guard<std::mutex> l(m_);
        return shutdown_ ? MF_E_SHUTDOWN : queue_->QueueEventParamVar(t, g, s, v);
    }
    // IMFMediaStream
    IFACEMETHODIMP GetMediaSource(IMFMediaSource** s) override {
        std::lock_guard<std::mutex> l(m_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (!s) return E_POINTER;
        return source_.CopyTo(s);
    }
    IFACEMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** d) override {
        std::lock_guard<std::mutex> l(m_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (!d) return E_POINTER;
        return sd_.CopyTo(d);
    }
    // Requests are answered at the camera's frame rate (a pacer thread), like a real camera: an application
    // asking in a tight loop gets FP_CAM_FPS pictures a second, not hundreds.
    IFACEMETHODIMP RequestSample(IUnknown* token) override {
        std::lock_guard<std::mutex> l(m_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (state_ != MF_STREAM_STATE_RUNNING) return MF_E_INVALIDREQUEST;
        if (pending_.size() >= 8) return MF_E_SAMPLEALLOCATOR_EMPTY;   // (more than anyone queues)
        pending_.push_back(ComPtr<IUnknown>(token));
        cv_.notify_one();
        return S_OK;
    }

private:
    void start_pacer() {
        end_pacer();
        pacer_stop_ = false;
        pacer_ = std::thread([this] { pace(); });
    }
    void end_pacer() {
        {
            std::lock_guard<std::mutex> l(m_);
            pacer_stop_ = true;
        }
        cv_.notify_all();
        if (pacer_.joinable() && pacer_.get_id() != std::this_thread::get_id()) pacer_.join();
    }
    // The oldest request gets a picture as soon as the host has a new one (its event), or after a frame time
    // without one (the placeholder, or Farstation's camera stalled). Never two within half a frame time.
    void pace() {
        LARGE_INTEGER f, now;
        QueryPerformanceFrequency(&f);
        const double tick = double(f.QuadPart) / FP_CAM_FPS;
        double last = 0;
        std::unique_lock<std::mutex> l(m_);
        while (!pacer_stop_) {
            cv_.wait(l, [&] { return pacer_stop_ || !pending_.empty(); });
            if (pacer_stop_) break;
            QueryPerformanceCounter(&now);
            double due = last + tick;   // the fallback
            if (double(now.QuadPart) < due) {
                DWORD ms = DWORD((due - double(now.QuadPart)) * 1000.0 / double(f.QuadPart)) + 1;
                HANDLE ev = picture_.event();
                l.unlock();
                if (ev) WaitForSingleObject(ev, ms);
                else Sleep(ms);
                l.lock();
                if (pacer_stop_) break;
                QueryPerformanceCounter(&now);
                if (double(now.QuadPart) < last + tick / 2) continue;   // (a picture right after the last delivery: wait)
            }
            last = double(now.QuadPart);
            if (shutdown_ || state_ != MF_STREAM_STATE_RUNNING || pending_.empty()) continue;
            ComPtr<IUnknown> token = pending_.front();
            pending_.pop_front();
            deliver(token.Get());
        }
    }
    // (under m_)
    HRESULT deliver(IUnknown* token) {
        ComPtr<IMFMediaBuffer> buf;
        HRESULT hr = MFCreate2DMediaBuffer(FP_CAM_W, FP_CAM_H, MFVideoFormat_NV12.Data1, FALSE, &buf);
        if (FAILED(hr)) return hr;
        ComPtr<IMF2DBuffer> b2;
        BYTE* line0 = nullptr;
        LONG pitch = 0;
        hr = buf.As(&b2);
        if (SUCCEEDED(hr)) hr = b2->Lock2D(&line0, &pitch);
        if (FAILED(hr)) return hr;
        if (!picture_.copy_to(line0, pitch)) {   // dark grey: Y 40, UV 128
            for (int y = 0; y < FP_CAM_H; ++y) std::memset(line0 + size_t(y) * pitch, 40, FP_CAM_W);
            for (int y = 0; y < FP_CAM_H / 2; ++y) std::memset(line0 + size_t(FP_CAM_H + y) * pitch, 128, FP_CAM_W);
        }
        b2->Unlock2D();
        buf->SetCurrentLength(FP_CAM_NV12_SIZE);
        ComPtr<IMFSample> sample;
        hr = MFCreateSample(&sample);
        if (SUCCEEDED(hr)) hr = sample->AddBuffer(buf.Get());
        if (SUCCEEDED(hr)) hr = sample->SetSampleTime(MFGetSystemTime());
        if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(kFrameTime);
        if (SUCCEEDED(hr) && token) hr = sample->SetUnknown(MFSampleExtension_Token, token);
        if (SUCCEEDED(hr)) hr = queue_->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
        return hr;
    }

public:
    // IMFMediaStream2
    IFACEMETHODIMP SetStreamState(MF_STREAM_STATE s) override {
        std::lock_guard<std::mutex> l(m_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (s == MF_STREAM_STATE_PAUSED && state_ != MF_STREAM_STATE_RUNNING) return MF_E_INVALID_STATE_TRANSITION;
        if (s != MF_STREAM_STATE_RUNNING && s != MF_STREAM_STATE_PAUSED && s != MF_STREAM_STATE_STOPPED) return MF_E_INVALID_STATE_TRANSITION;
        state_ = s;
        return S_OK;
    }
    IFACEMETHODIMP GetStreamState(MF_STREAM_STATE* s) override {
        std::lock_guard<std::mutex> l(m_);
        if (shutdown_) return MF_E_SHUTDOWN;
        if (!s) return E_POINTER;
        *s = state_;
        return S_OK;
    }

private:
    std::mutex m_;
    ComPtr<IMFMediaEventQueue> queue_;
    ComPtr<IMFMediaSource> source_;   // (released at shutdown: no cycle left)
    ComPtr<IMFStreamDescriptor> sd_;
    ComPtr<IMFAttributes> attrs_;
    MF_STREAM_STATE state_ = MF_STREAM_STATE_STOPPED;
    bool shutdown_ = false;
    SharedPicture picture_;
    std::deque<ComPtr<IUnknown>> pending_;   // requests waiting for their frame time (tokens)
    std::condition_variable cv_;
    std::thread pacer_;
    bool pacer_stop_ = true;
};

// ---------------------------------------------------------------- source

class Source : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
                                   ChainInterfaces<IMFMediaSourceEx, IMFMediaSource, IMFMediaEventGenerator>, IMFGetService, IKsControl> {
public:
    HRESULT init(IMFAttributes* activate_attrs) {
        HRESULT hr = MFCreateEventQueue(&queue_);
        ComPtr<IMFMediaType> mt;
        ComPtr<IMFStreamDescriptor> sd;
        ComPtr<IMFMediaTypeHandler> h;
        if (SUCCEEDED(hr)) hr = make_media_type(&mt);
        IMFMediaType* types[1] = {mt.Get()};
        if (SUCCEEDED(hr)) hr = MFCreateStreamDescriptor(kStreamId, 1, types, &sd);
        if (SUCCEEDED(hr)) hr = sd->GetMediaTypeHandler(&h);
        if (SUCCEEDED(hr)) hr = h->SetCurrentMediaType(mt.Get());
        if (SUCCEEDED(hr)) hr = set_stream_attributes(sd.Get());
        IMFStreamDescriptor* sds[1] = {sd.Get()};
        if (SUCCEEDED(hr)) hr = MFCreatePresentationDescriptor(1, sds, &pd_);
        if (SUCCEEDED(hr)) hr = pd_->SelectStream(0);
        if (SUCCEEDED(hr)) {
            stream_ = Make<Stream>();
            hr = stream_ ? stream_->init(this, sd.Get()) : E_OUTOFMEMORY;
        }
        // Source attributes: the activate object's, and the sensor profiles (the legacy one is required).
        if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attrs_, 4);
        if (SUCCEEDED(hr) && activate_attrs) hr = activate_attrs->CopyAllItems(attrs_.Get());
        ComPtr<IMFSensorProfileCollection> profiles;
        ComPtr<IMFSensorProfile> legacy;
        if (SUCCEEDED(hr)) hr = MFCreateSensorProfileCollection(&profiles);
        if (SUCCEEDED(hr)) hr = MFCreateSensorProfile(KSCAMERAPROFILE_Legacy, 0, nullptr, &legacy);
        if (SUCCEEDED(hr)) hr = legacy->AddProfileFilter(kStreamId, L"((RES==;FRT<=30,1;SUT==))");
        if (SUCCEEDED(hr)) hr = profiles->AddProfile(legacy.Get());
        if (SUCCEEDED(hr)) hr = attrs_->SetUnknown(MF_DEVICEMFT_SENSORPROFILE_COLLECTION, profiles.Get());
        return hr;
    }

    // IMFMediaEventGenerator
    IFACEMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** e) override {
        ComPtr<IMFMediaEventQueue> q;
        { std::lock_guard<std::mutex> l(m_); if (shut_) return MF_E_SHUTDOWN; q = queue_; }
        return q->GetEvent(flags, e);
    }
    IFACEMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* st) override {
        std::lock_guard<std::mutex> l(m_);
        return shut_ ? MF_E_SHUTDOWN : queue_->BeginGetEvent(cb, st);
    }
    IFACEMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override {
        std::lock_guard<std::mutex> l(m_);
        return shut_ ? MF_E_SHUTDOWN : queue_->EndGetEvent(r, e);
    }
    IFACEMETHODIMP QueueEvent(MediaEventType t, REFGUID g, HRESULT s, const PROPVARIANT* v) override {
        std::lock_guard<std::mutex> l(m_);
        return shut_ ? MF_E_SHUTDOWN : queue_->QueueEventParamVar(t, g, s, v);
    }
    // IMFMediaSource
    IFACEMETHODIMP GetCharacteristics(DWORD* c) override {
        std::lock_guard<std::mutex> l(m_);
        if (shut_) return MF_E_SHUTDOWN;
        if (!c) return E_POINTER;
        *c = MFMEDIASOURCE_IS_LIVE;
        return S_OK;
    }
    IFACEMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** pd) override {
        std::lock_guard<std::mutex> l(m_);
        if (shut_) return MF_E_SHUTDOWN;
        if (!pd) return E_POINTER;
        return pd_->Clone(pd);
    }
    IFACEMETHODIMP Start(IMFPresentationDescriptor* pd, const GUID* time_format, const PROPVARIANT*) override {
        std::lock_guard<std::mutex> l(m_);
        if (shut_) return MF_E_SHUTDOWN;
        if (!pd) return E_INVALIDARG;
        if (time_format && *time_format != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;
        BOOL selected = FALSE;
        ComPtr<IMFStreamDescriptor> sd;
        HRESULT hr = pd->GetStreamDescriptorByIndex(0, &selected, &sd);
        if (FAILED(hr)) return hr;
        PROPVARIANT when;
        PropVariantInit(&when);
        when.vt = VT_I8;
        when.hVal.QuadPart = MFGetSystemTime();
        if (selected) {
            hr = queue_->QueueEventParamUnk(started_once_ ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK,
                                            static_cast<IMFMediaStream*>(stream_.Get()));
            if (FAILED(hr)) return hr;
            stream_->start(&when);
            started_once_ = true;
        }
        started_ = true;
        return queue_->QueueEventParamVar(MESourceStarted, GUID_NULL, S_OK, &when);
    }
    IFACEMETHODIMP Stop() override {
        std::lock_guard<std::mutex> l(m_);
        if (shut_) return MF_E_SHUTDOWN;
        if (!started_) return MF_E_INVALID_STATE_TRANSITION;
        stream_->stop();
        started_ = false;
        return queue_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
    }
    IFACEMETHODIMP Pause() override { return MF_E_INVALID_STATE_TRANSITION; }   // (required: live sources don't pause)
    IFACEMETHODIMP Shutdown() override {
        std::lock_guard<std::mutex> l(m_);
        if (shut_) return MF_E_SHUTDOWN;
        shut_ = true;
        if (stream_) stream_->shut();
        if (queue_) queue_->Shutdown();
        return S_OK;
    }
    // IMFMediaSourceEx
    IFACEMETHODIMP GetSourceAttributes(IMFAttributes** a) override {
        std::lock_guard<std::mutex> l(m_);
        if (shut_) return MF_E_SHUTDOWN;
        if (!a) return E_POINTER;
        return attrs_.CopyTo(a);
    }
    IFACEMETHODIMP GetStreamAttributes(DWORD id, IMFAttributes** a) override {
        std::lock_guard<std::mutex> l(m_);
        if (shut_) return MF_E_SHUTDOWN;
        if (!a) return E_POINTER;
        if (id != kStreamId) return MF_E_INVALIDSTREAMNUMBER;
        IMFAttributes* s = stream_->attributes();
        s->AddRef();
        *a = s;
        return S_OK;
    }
    IFACEMETHODIMP SetD3DManager(IUnknown*) override { return S_OK; }   // (system-memory samples)
    // IMFGetService
    IFACEMETHODIMP GetService(REFGUID, REFIID, LPVOID*) override { return MF_E_UNSUPPORTED_SERVICE; }
    // IKsControl: no controls
    IFACEMETHODIMP KsProperty(PKSPROPERTY, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }
    IFACEMETHODIMP KsMethod(PKSMETHOD, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }
    IFACEMETHODIMP KsEvent(PKSEVENT, ULONG, LPVOID, ULONG, ULONG*) override { return HRESULT_FROM_WIN32(ERROR_SET_NOT_FOUND); }

private:
    std::mutex m_;
    ComPtr<IMFMediaEventQueue> queue_;
    ComPtr<IMFPresentationDescriptor> pd_;
    ComPtr<Stream> stream_;
    ComPtr<IMFAttributes> attrs_;
    bool started_ = false, started_once_ = false, shut_ = false;
};

// ---------------------------------------------------------------- activate object (what Frame Server creates)

#define FP_ATTR_FORWARD                                                                                           \
    IFACEMETHODIMP GetItem(REFGUID k, PROPVARIANT* v) override { return a_->GetItem(k, v); }                    \
    IFACEMETHODIMP GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* t) override { return a_->GetItemType(k, t); }      \
    IFACEMETHODIMP CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override { return a_->CompareItem(k, v, r); } \
    IFACEMETHODIMP Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE m, BOOL* r) override { return a_->Compare(o, m, r); } \
    IFACEMETHODIMP GetUINT32(REFGUID k, UINT32* v) override { return a_->GetUINT32(k, v); }                     \
    IFACEMETHODIMP GetUINT64(REFGUID k, UINT64* v) override { return a_->GetUINT64(k, v); }                     \
    IFACEMETHODIMP GetDouble(REFGUID k, double* v) override { return a_->GetDouble(k, v); }                     \
    IFACEMETHODIMP GetGUID(REFGUID k, GUID* v) override { return a_->GetGUID(k, v); }                           \
    IFACEMETHODIMP GetStringLength(REFGUID k, UINT32* n) override { return a_->GetStringLength(k, n); }         \
    IFACEMETHODIMP GetString(REFGUID k, LPWSTR s, UINT32 n, UINT32* l) override { return a_->GetString(k, s, n, l); } \
    IFACEMETHODIMP GetAllocatedString(REFGUID k, LPWSTR* s, UINT32* l) override { return a_->GetAllocatedString(k, s, l); } \
    IFACEMETHODIMP GetBlobSize(REFGUID k, UINT32* n) override { return a_->GetBlobSize(k, n); }                 \
    IFACEMETHODIMP GetBlob(REFGUID k, UINT8* b, UINT32 n, UINT32* l) override { return a_->GetBlob(k, b, n, l); } \
    IFACEMETHODIMP GetAllocatedBlob(REFGUID k, UINT8** b, UINT32* n) override { return a_->GetAllocatedBlob(k, b, n); } \
    IFACEMETHODIMP GetUnknown(REFGUID k, REFIID r, LPVOID* p) override { return a_->GetUnknown(k, r, p); }      \
    IFACEMETHODIMP SetItem(REFGUID k, REFPROPVARIANT v) override { return a_->SetItem(k, v); }                  \
    IFACEMETHODIMP DeleteItem(REFGUID k) override { return a_->DeleteItem(k); }                                 \
    IFACEMETHODIMP DeleteAllItems() override { return a_->DeleteAllItems(); }                                   \
    IFACEMETHODIMP SetUINT32(REFGUID k, UINT32 v) override { return a_->SetUINT32(k, v); }                      \
    IFACEMETHODIMP SetUINT64(REFGUID k, UINT64 v) override { return a_->SetUINT64(k, v); }                      \
    IFACEMETHODIMP SetDouble(REFGUID k, double v) override { return a_->SetDouble(k, v); }                      \
    IFACEMETHODIMP SetGUID(REFGUID k, REFGUID v) override { return a_->SetGUID(k, v); }                         \
    IFACEMETHODIMP SetString(REFGUID k, LPCWSTR v) override { return a_->SetString(k, v); }                     \
    IFACEMETHODIMP SetBlob(REFGUID k, const UINT8* b, UINT32 n) override { return a_->SetBlob(k, b, n); }       \
    IFACEMETHODIMP SetUnknown(REFGUID k, IUnknown* u) override { return a_->SetUnknown(k, u); }                 \
    IFACEMETHODIMP LockStore() override { return a_->LockStore(); }                                             \
    IFACEMETHODIMP UnlockStore() override { return a_->UnlockStore(); }                                         \
    IFACEMETHODIMP GetCount(UINT32* n) override { return a_->GetCount(n); }                                     \
    IFACEMETHODIMP GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return a_->GetItemByIndex(i, k, v); } \
    IFACEMETHODIMP CopyAllItems(IMFAttributes* d) override { return a_->CopyAllItems(d); }

class Activate : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ChainInterfaces<IMFActivate, IMFAttributes>> {
public:
    HRESULT init() { return MFCreateAttributes(&a_, 4); }
    FP_ATTR_FORWARD
    IFACEMETHODIMP ActivateObject(REFIID riid, void** ppv) override {
        std::lock_guard<std::mutex> l(m_);
        if (!ppv) return E_POINTER;
        if (!source_) {
            ComPtr<Source> s = Make<Source>();
            if (!s) return E_OUTOFMEMORY;
            HRESULT hr = s->init(a_.Get());
            if (FAILED(hr)) return hr;
            source_ = s;
        }
        return source_.CopyTo(riid, ppv);
    }
    IFACEMETHODIMP ShutdownObject() override {
        std::lock_guard<std::mutex> l(m_);
        if (source_) source_->Shutdown();
        source_.Reset();
        return S_OK;
    }
    IFACEMETHODIMP DetachObject() override {
        std::lock_guard<std::mutex> l(m_);
        source_.Reset();
        return S_OK;
    }

private:
    std::mutex m_;
    ComPtr<IMFAttributes> a_;
    ComPtr<Source> source_;
};

class Factory : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IClassFactory> {
public:
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        ComPtr<Activate> a = Make<Activate>();
        if (!a) return E_OUTOFMEMORY;
        HRESULT hr = a->init();
        return FAILED(hr) ? hr : a.CopyTo(riid, ppv);
    }
    IFACEMETHODIMP LockServer(BOOL) override { return S_OK; }
};

LONG set_key(HKEY root, const wchar_t* path, const wchar_t* name, const wchar_t* value) {
    HKEY k;
    LONG r = RegCreateKeyExW(root, path, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value), DWORD((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return r;
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = h;
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (clsid != kClsid) return CLASS_E_CLASSNOTAVAILABLE;
    ComPtr<Factory> f = Make<Factory>();
    return f ? f.CopyTo(riid, ppv) : E_OUTOFMEMORY;
}

STDAPI DllCanUnloadNow() { return S_FALSE; }   // (kept loaded: Frame Server reuses it)

// HKLM\Software\Classes\CLSID\{FP_CAM_CLSID}\InprocServer32 = this DLL, ThreadingModel Both.
STDAPI DllRegisterServer() {
    wchar_t path[MAX_PATH];
    if (!GetModuleFileNameW(g_module, path, MAX_PATH)) return HRESULT_FROM_WIN32(GetLastError());
    std::wstring key = std::wstring(L"Software\\Classes\\CLSID\\") + FP_CAM_CLSID_STR;
    LONG r = set_key(HKEY_LOCAL_MACHINE, key.c_str(), nullptr, L"Farpoint camera media source");
    if (r == ERROR_SUCCESS) r = set_key(HKEY_LOCAL_MACHINE, (key + L"\\InprocServer32").c_str(), nullptr, path);
    if (r == ERROR_SUCCESS) r = set_key(HKEY_LOCAL_MACHINE, (key + L"\\InprocServer32").c_str(), L"ThreadingModel", L"Both");
    return HRESULT_FROM_WIN32(r);
}

STDAPI DllUnregisterServer() {
    std::wstring key = std::wstring(L"Software\\Classes\\CLSID\\") + FP_CAM_CLSID_STR;
    LONG r = RegDeleteTreeW(HKEY_LOCAL_MACHINE, key.c_str());
    return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND ? S_OK : HRESULT_FROM_WIN32(r);
}

// The camera, for this session of the host (removed by FpCamRemove, or when the host exits).
extern "C" __declspec(dllexport) void* __stdcall FpCamCreate(long* hr_out) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hr == RPC_E_CHANGED_MODE) hr = S_OK;
    if (SUCCEEDED(hr)) hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    IMFVirtualCamera* cam = nullptr;
    if (SUCCEEDED(hr))
        hr = MFCreateVirtualCamera(MFVirtualCameraType_SoftwareCameraSource, MFVirtualCameraLifetime_Session,
                                   MFVirtualCameraAccess_AllUsers, FP_CAM_FRIENDLY_NAME, FP_CAM_CLSID_STR, nullptr, 0, &cam);
    if (SUCCEEDED(hr)) hr = cam->Start(nullptr);   // (where Frame Server first loads the media source)
    if (FAILED(hr) && cam) {
        cam->Shutdown();
        cam->Release();
        cam = nullptr;
    }
    if (hr_out) *hr_out = hr;
    return cam;
}

extern "C" __declspec(dllexport) void __stdcall FpCamRemove(void* p) {
    auto* cam = static_cast<IMFVirtualCamera*>(p);
    if (!cam) return;
    cam->Stop();
    cam->Shutdown();
    cam->Release();
}
