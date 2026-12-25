// SPDX-License-Identifier: MIT
// farpoint-idd: Farpoint's virtual displays on Windows, an Indirect Display (IddCx) UMDF driver.
//
// One IddCx adapter with up to FP_IDD_MAX_OUTPUTS monitors. The host service connects a monitor per client
// monitor (IOCTL_FP_IDD_CONNECT with that monitor's EDID: its identity and mode), so Windows sees the client's
// own monitors, and takes each new desktop image through shared GPU textures (farpoint_idd_uapi.h). The
// driver declares no hardware cursor, so Windows draws the pointer into the images.
//
// Structure follows Microsoft's IddSampleDriver (Windows-driver-samples, MIT).
#define NOMINMAX
#define WIN32_NO_STATUS   // NTSTATUS values from ntstatus.h, not winnt.h's subset
#include <windows.h>
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#include <bugcodes.h>
#include <wudfwdm.h>
#include <wdf.h>
#include <iddcx.h>

#include <avrt.h>
#include <d3d11_2.h>
#include <dxgi1_5.h>
#include <sddl.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "farpoint_idd_uapi.h"

using Microsoft::WRL::ComPtr;

namespace {

const GUID kInterfaceGuid = FP_IDD_INTERFACE_GUID_INIT;
// Named objects: SYSTEM, Administrators (the host service), LOCAL SERVICE (this driver's host process).
const wchar_t* kSddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;LS)";

struct Mode {
    uint32_t w = 0, h = 0, htotal = 0, vtotal = 0;
    uint64_t pclk_hz = 0;
    uint32_t vnum = 0, vden = 0;   // exact refresh rate for Windows (0: pclk / (htotal * vtotal))
};

// The mode a monitor offers Windows: its EDID's first detailed timing (the client monitor's own mode), and
// only that one. Windows remembers the mode it last used per monitor identity and would otherwise go back to
// it; with a single mode every session runs at the client monitor's.
std::vector<Mode> edid_modes(const uint8_t* e, size_t len) {
    std::vector<Mode> v;
    if (len < 128) return v;
    for (size_t d = 54; d <= 108; d += 18) {
        uint32_t pclk = e[d] | (e[d + 1] << 8);
        if (!pclk) continue;   // a display descriptor, not a timing
        Mode m;
        m.pclk_hz = uint64_t(pclk) * 10000;
        m.w = e[d + 2] | ((e[d + 4] >> 4) << 8);
        m.h = e[d + 5] | ((e[d + 7] >> 4) << 8);
        m.htotal = m.w + (e[d + 3] | ((e[d + 4] & 0xf) << 8));
        m.vtotal = m.h + (e[d + 6] | ((e[d + 7] & 0xf) << 8));
        if (m.w && m.h && m.htotal && m.vtotal) { v.push_back(m); break; }
    }
    return v;
}

void fill_signal(DISPLAYCONFIG_VIDEO_SIGNAL_INFO& s, const Mode& m, bool monitor_mode) {
    s = {};
    s.pixelRate = m.pclk_hz;
    s.hSyncFreq.Numerator = UINT32(m.pclk_hz);
    s.hSyncFreq.Denominator = m.htotal;
    s.vSyncFreq.Numerator = m.vnum && m.vden ? m.vnum : UINT32(m.pclk_hz);
    s.vSyncFreq.Denominator = m.vnum && m.vden ? m.vden : m.htotal * m.vtotal;
    s.activeSize.cx = m.w;
    s.activeSize.cy = m.h;
    s.totalSize.cx = m.htotal;
    s.totalSize.cy = m.vtotal;
    s.AdditionalSignalInfo.videoStandard = 255;
    s.AdditionalSignalInfo.vSyncFreqDivider = monitor_mode ? 0 : 1;
    s.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
}

struct SecurityAttributes {
    SECURITY_ATTRIBUTES sa{};
    PSECURITY_DESCRIPTOR sd = nullptr;
    SecurityAttributes() {
        sa.nLength = sizeof sa;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(kSddl, SDDL_REVISION_1, &sd, nullptr))
            sa.lpSecurityDescriptor = sd;
    }
    ~SecurityAttributes() { if (sd) LocalFree(sd); }
};

class Device;

// One monitor's swap chain: a thread taking each desktop image and publishing a copy to the host.
class SwapChainWorker {
public:
    SwapChainWorker(Device& dev, unsigned output, IDDCX_SWAPCHAIN sc, HANDLE next_surface, LUID luid)
        : dev_(dev), output_(output), sc_(sc), next_(next_surface), luid_(luid) {
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD { static_cast<SwapChainWorker*>(p)->run(); return 0; },
                               this, 0, nullptr);
    }
    ~SwapChainWorker() {
        SetEvent(stop_);
        if (thread_) { WaitForSingleObject(thread_, INFINITE); CloseHandle(thread_); }
        CloseHandle(stop_);
        // The swap chain belongs to the OS; deleting the object tells it we are done with it.
        WdfObjectDelete(sc_);
        drop_textures();
    }

private:
    void run();
    bool make_textures(uint32_t w, uint32_t h, DXGI_FORMAT fmt);
    void drop_textures() {
        for (unsigned i = 0; i < FP_IDD_SLOTS; ++i) {
            if (handle_[i]) CloseHandle(handle_[i]);
            handle_[i] = nullptr;
            km_[i].Reset();
            tex_[i].Reset();
        }
    }
    void publish(ID3D11Texture2D* surface, int64_t qpc, int64_t acquired);

    Device& dev_;
    unsigned output_;
    IDDCX_SWAPCHAIN sc_;
    HANDLE next_, stop_ = nullptr, thread_ = nullptr;
    LUID luid_;
    ComPtr<ID3D11Device> d3d_;
    ComPtr<ID3D11DeviceContext> ctx_;
    ComPtr<ID3D11Texture2D> tex_[FP_IDD_SLOTS];
    ComPtr<IDXGIKeyedMutex> km_[FP_IDD_SLOTS];
    HANDLE handle_[FP_IDD_SLOTS] = {};
    uint32_t w_ = 0, h_ = 0, gen_ = 0;
    DXGI_FORMAT fmt_ = DXGI_FORMAT_UNKNOWN;
    unsigned last_slot_ = 0;
};

struct Output {
    IDDCX_MONITOR monitor = nullptr;
    uint8_t edid[256] = {};
    uint32_t edid_len = 0;
    std::vector<Mode> modes;
    SwapChainWorker* worker = nullptr;
};

class Device {
public:
    explicit Device(WDFDEVICE dev) : wdf(dev) {
        SecurityAttributes sa;
        map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa.sa, PAGE_READWRITE, 0, sizeof(fp_idd_state), FP_IDD_STATE_NAME);
        if (map_) state = static_cast<fp_idd_state*>(MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(fp_idd_state)));
        if (!state) {
            error("shared state: error %lu", GetLastError());
            state = &local_state_;   // keep going: the IOCTLs still report what failed
        }
        std::memset(state, 0, sizeof *state);
        state->version = FP_IDD_VERSION;
        state->num_outputs = FP_IDD_MAX_OUTPUTS;
        for (unsigned i = 0; i < FP_IDD_MAX_OUTPUTS; ++i) {
            wchar_t name[64];
            swprintf_s(name, FP_IDD_EVENT_FMT, i);
            event[i] = CreateEventW(&sa.sa, FALSE, FALSE, name);
            if (!event[i]) error("frame event %u: error %lu", i, GetLastError());
        }
    }
    ~Device() {
        for (auto& o : out) delete o.worker;
        for (HANDLE e : event) if (e) CloseHandle(e);
        if (state && state != &local_state_) UnmapViewOfFile(state);
        if (map_) CloseHandle(map_);
    }

    void error(const char* fmt, ...) {
        va_list ap;
        va_start(ap, fmt);
        std::lock_guard<std::mutex> l(err_m_);
        vsnprintf(last_error, sizeof last_error, fmt, ap);
        va_end(ap);
        OutputDebugStringA("farpoint-idd: ");
        OutputDebugStringA(last_error);
        OutputDebugStringA("\n");
    }

    NTSTATUS init_adapter() {
        IDDCX_ADAPTER_CAPS caps = {};
        caps.Size = sizeof caps;
        caps.MaxMonitorsSupported = FP_IDD_MAX_OUTPUTS;
        caps.EndPointDiagnostics.Size = sizeof caps.EndPointDiagnostics;
        caps.EndPointDiagnostics.GammaSupport = IDDCX_FEATURE_IMPLEMENTATION_NONE;
        caps.EndPointDiagnostics.TransmissionType = IDDCX_TRANSMISSION_TYPE_WIRED_OTHER;
        caps.EndPointDiagnostics.pEndPointFriendlyName = L"Farpoint";
        caps.EndPointDiagnostics.pEndPointManufacturerName = L"Farpoint";
        caps.EndPointDiagnostics.pEndPointModelName = L"Farpoint virtual display";
        IDDCX_ENDPOINT_VERSION ver = {};
        ver.Size = sizeof ver;
        ver.MajorVer = 1;
        caps.EndPointDiagnostics.pFirmwareVersion = &ver;
        caps.EndPointDiagnostics.pHardwareVersion = &ver;
        IDARG_IN_ADAPTER_INIT in = {};
        in.WdfDevice = wdf;
        in.pCaps = &caps;
        IDARG_OUT_ADAPTER_INIT outa = {};
        NTSTATUS st = IddCxAdapterInitAsync(&in, &outa);
        if (NT_SUCCESS(st)) adapter = outa.AdapterObject;
        else error("IddCxAdapterInitAsync 0x%08lx", st);
        return st;
    }

    // IddCx calls back into the driver from inside its calls (modes, swap chains), on this thread or others:
    // no lock is held across an IddCx call.
    // The GPU the monitors are rendered on: on a laptop the desktop normally renders on the integrated GPU
    // (the panel's), and the host's encoder (NVENC) wants the frames on the discrete one. Prefers NVIDIA,
    // then AMD, then the most dedicated memory; never a software adapter.
    void prefer_render_adapter() {
        ComPtr<IDXGIFactory1> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return;
        ComPtr<IDXGIAdapter1> a;
        DXGI_ADAPTER_DESC1 best = {};
        int best_score = -1;
        for (UINT i = 0; f->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d;
            if (FAILED(a->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || d.VendorId == 0x1414) continue;
            int score = (d.VendorId == 0x10DE ? 3 : d.VendorId == 0x1002 ? 2 : 1) * 1000000 + int(d.DedicatedVideoMemory >> 20);
            if (score > best_score) { best_score = score; best = d; }
        }
        if (best_score < 0) return;   // only a software adapter: Windows' own choice
        IDARG_IN_ADAPTERSETRENDERADAPTER in = {};
        in.PreferredRenderAdapter = best.AdapterLuid;
        IddCxAdapterSetRenderAdapter(adapter, &in);
        std::lock_guard<std::mutex> l(err_m_);
        snprintf(render_adapter, sizeof render_adapter, "%ls", best.Description);
    }

    NTSTATUS connect(const fp_idd_connect& c) {
        if (c.output >= FP_IDD_MAX_OUTPUTS || (c.edid_len != 128 && c.edid_len != 256)) return STATUS_INVALID_PARAMETER;
        if (!adapter_ready) return STATUS_DEVICE_NOT_READY;
        std::vector<Mode> modes = edid_modes(c.edid, c.edid_len);
        if (modes.empty()) { error("output %u: EDID without a detailed timing", c.output); return STATUS_INVALID_PARAMETER; }
        if (c.vsync_num && c.vsync_den) { modes[0].vnum = c.vsync_num; modes[0].vden = c.vsync_den; }
        std::lock_guard<std::mutex> serial(connect_m_);   // one connect/disconnect at a time
        depart(c.output);
        Output& o = out[c.output];
        {
            std::lock_guard<std::recursive_mutex> l(m_);
            std::memcpy(o.edid, c.edid, c.edid_len);
            o.edid_len = c.edid_len;
            o.modes = modes;
        }

        WDF_OBJECT_ATTRIBUTES attr;
        WDF_OBJECT_ATTRIBUTES_INIT(&attr);
        IDDCX_MONITOR_INFO info = {};
        info.Size = sizeof info;
        info.MonitorType = DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EXTERNAL;
        info.ConnectorIndex = c.output;
        info.MonitorDescription.Size = sizeof info.MonitorDescription;
        info.MonitorDescription.Type = IDDCX_MONITOR_DESCRIPTION_TYPE_EDID;
        info.MonitorDescription.DataSize = o.edid_len;
        info.MonitorDescription.pData = o.edid;
        // Stable per identity (EDID bytes 8-17: make, product, serial, date) and output.
        uint64_t h = 1469598103934665603ull;
        for (int i = 8; i < 18; ++i) h = (h ^ o.edid[i]) * 1099511628211ull;
        h = (h ^ c.output) * 1099511628211ull;
        info.MonitorContainerId = {0x46617270, 0x6f69, 0x6e74, {uint8_t(h), uint8_t(h >> 8), uint8_t(h >> 16), uint8_t(h >> 24),
                                                                 uint8_t(h >> 32), uint8_t(h >> 40), uint8_t(h >> 48), uint8_t(h >> 56)}};
        IDARG_IN_MONITORCREATE in = {};
        in.ObjectAttributes = &attr;
        in.pMonitorInfo = &info;
        IDARG_OUT_MONITORCREATE created = {};
        NTSTATUS st = IddCxMonitorCreate(adapter, &in, &created);
        if (!NT_SUCCESS(st)) { error("IddCxMonitorCreate output %u: 0x%08lx", c.output, st); return st; }
        {
            std::lock_guard<std::recursive_mutex> l(m_);
            o.monitor = created.MonitorObject;   // (before arrival: its callbacks look the monitor up)
        }
        IDARG_OUT_MONITORARRIVAL arrived = {};
        st = IddCxMonitorArrival(created.MonitorObject, &arrived);
        if (!NT_SUCCESS(st)) {
            error("IddCxMonitorArrival output %u: 0x%08lx", c.output, st);
            {
                std::lock_guard<std::recursive_mutex> l(m_);
                o.monitor = nullptr;
            }
            WdfObjectDelete(created.MonitorObject);
            return st;
        }
        state->out[c.output].connected = 1;
        return STATUS_SUCCESS;
    }

    // A connected monitor's exact refresh rate: its target mode replaced (Windows switches to it).
    NTSTATUS set_vsync(const fp_idd_vsync& v) {
        if (v.output >= FP_IDD_MAX_OUTPUTS || !v.vsync_num || !v.vsync_den) return STATUS_INVALID_PARAMETER;
        std::lock_guard<std::mutex> serial(connect_m_);
        IDDCX_MONITOR mon;
        Mode mode;
        {
            std::lock_guard<std::recursive_mutex> l(m_);
            Output& o = out[v.output];
            if (!o.monitor || o.modes.empty()) return STATUS_DEVICE_NOT_CONNECTED;
            o.modes[0].vnum = v.vsync_num;
            o.modes[0].vden = v.vsync_den;
            mon = o.monitor;
            mode = o.modes[0];
        }
        IDDCX_TARGET_MODE t = {};
        t.Size = sizeof t;
        fill_signal(t.TargetVideoSignalInfo.targetVideoSignalInfo, mode, false);
        IDARG_IN_UPDATEMODES in = {};
        in.Reason = IDDCX_UPDATE_REASON_OTHER;
        in.TargetModeCount = 1;
        in.pTargetModes = &t;
        NTSTATUS st = IddCxMonitorUpdateModes(mon, &in);   // (no lock held: IddCx may call back)
        if (!NT_SUCCESS(st)) error("output %u: update modes %lu/%lu: 0x%08lx", v.output, v.vsync_num, v.vsync_den, st);
        return st;
    }

    NTSTATUS disconnect(uint32_t output) {
        if (output >= FP_IDD_MAX_OUTPUTS) return STATUS_INVALID_PARAMETER;
        std::lock_guard<std::mutex> serial(connect_m_);
        depart(output);
        return STATUS_SUCCESS;
    }

    int output_of(IDDCX_MONITOR mon) {
        std::lock_guard<std::recursive_mutex> l(m_);
        for (unsigned i = 0; i < FP_IDD_MAX_OUTPUTS; ++i)
            if (out[i].monitor == mon) return int(i);
        return -1;
    }

    void assign(IDDCX_MONITOR mon, const IDARG_IN_SETSWAPCHAIN* in) {
        std::lock_guard<std::recursive_mutex> l(m_);
        int i = output_of(mon);
        if (i < 0) { WdfObjectDelete(in->hSwapChain); return; }
        delete out[i].worker;
        out[i].worker = new SwapChainWorker(*this, unsigned(i), in->hSwapChain, in->hNextSurfaceAvailable, in->RenderAdapterLuid);
        state->out[i].active = 1;
    }

    void unassign(IDDCX_MONITOR mon) {
        std::lock_guard<std::recursive_mutex> l(m_);
        int i = output_of(mon);
        if (i < 0) return;
        delete out[i].worker;
        out[i].worker = nullptr;
        state->out[i].active = 0;
    }

    // Modes for a monitor being described (its EDID): the EDID's timings.
    std::vector<Mode> modes_for(const IDDCX_MONITOR_DESCRIPTION& d) {
        if (d.Type == IDDCX_MONITOR_DESCRIPTION_TYPE_EDID && d.pData) return edid_modes(static_cast<const uint8_t*>(d.pData), d.DataSize);
        return {};
    }
    std::vector<Mode> modes_of(IDDCX_MONITOR mon) {
        std::lock_guard<std::recursive_mutex> l(m_);
        int i = output_of(mon);
        return i < 0 ? std::vector<Mode>() : out[i].modes;
    }

    fp_idd_info info() {
        fp_idd_info r = {};
        r.version = FP_IDD_VERSION;
        r.adapter_ready = adapter_ready;
        r.num_outputs = FP_IDD_MAX_OUTPUTS;
        std::lock_guard<std::recursive_mutex> l(m_);
        for (unsigned i = 0; i < FP_IDD_MAX_OUTPUTS; ++i)
            if (out[i].monitor) r.connected_mask |= 1u << i;
        std::lock_guard<std::mutex> le(err_m_);
        std::memcpy(r.last_error, last_error, sizeof r.last_error);
        std::memcpy(r.render_adapter, render_adapter, sizeof r.render_adapter);
        return r;
    }

    WDFDEVICE wdf;
    volatile LONG next_gen = 0;    // texture generations (shared texture names), all outputs
    IDDCX_ADAPTER adapter = nullptr;
    volatile LONG adapter_ready = 0;
    fp_idd_state* state = nullptr;
    HANDLE event[FP_IDD_MAX_OUTPUTS] = {};
    Output out[FP_IDD_MAX_OUTPUTS];
    char last_error[128] = {};
    char render_adapter[128] = {};

private:
    void depart(uint32_t i) {   // (connect_m_ held; m_ not)
        IDDCX_MONITOR mon;
        SwapChainWorker* w;
        {
            std::lock_guard<std::recursive_mutex> l(m_);
            Output& o = out[i];
            mon = o.monitor;
            w = o.worker;
            o.monitor = nullptr;
            o.worker = nullptr;
        }
        delete w;
        if (mon) IddCxMonitorDeparture(mon);
        state->out[i].connected = 0;
        state->out[i].active = 0;
    }
    std::recursive_mutex m_;       // out[]
    std::mutex connect_m_, err_m_;
    HANDLE map_ = nullptr;
    fp_idd_state local_state_ = {};
};

struct DeviceContext { Device* dev; };
WDF_DECLARE_CONTEXT_TYPE(DeviceContext);
Device* g_dev = nullptr;   // one adapter device per driver host (DeviceGroupId of its own)

// ---------------------------------------------------------------- swap chain worker

bool SwapChainWorker::make_textures(uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
    drop_textures();
    gen_ = uint32_t(InterlockedIncrement(&dev_.next_gen));   // unique for the driver's life: names never repeat
    SecurityAttributes sa;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    for (unsigned i = 0; i < FP_IDD_SLOTS; ++i) {
        HRESULT hr = d3d_->CreateTexture2D(&d, nullptr, &tex_[i]);
        ComPtr<IDXGIResource1> r;
        if (SUCCEEDED(hr)) hr = tex_[i].As(&r);
        if (SUCCEEDED(hr)) hr = tex_[i].As(&km_[i]);
        wchar_t name[96];
        swprintf_s(name, FP_IDD_TEXTURE_FMT, output_, gen_, i);
        if (SUCCEEDED(hr)) hr = r->CreateSharedHandle(&sa.sa, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name, &handle_[i]);
        if (FAILED(hr)) {
            dev_.error("output %u: shared texture %u (%ux%u fmt %d): 0x%08lx", output_, i, w, h, int(fmt), hr);
            drop_textures();
            return false;
        }
    }
    w_ = w;
    h_ = h;
    fmt_ = fmt;
    return true;
}

void SwapChainWorker::publish(ID3D11Texture2D* surface, int64_t qpc, int64_t acquired) {
    D3D11_TEXTURE2D_DESC sd;
    surface->GetDesc(&sd);
    fp_idd_output_state& st = dev_.state->out[output_];
    st.presented++;
    if ((sd.Width != w_ || sd.Height != h_ || sd.Format != fmt_) && !make_textures(sd.Width, sd.Height, sd.Format)) return;
    for (unsigned k = 1; k <= FP_IDD_SLOTS; ++k) {
        unsigned s = (last_slot_ + k) % FP_IDD_SLOTS;
        HRESULT hr = km_[s]->AcquireSync(0, 0);
        if (hr != S_OK) continue;   // WAIT_TIMEOUT: the host holds it
        ctx_->CopyResource(tex_[s].Get(), surface);
        km_[s]->ReleaseSync(0);
        last_slot_ = s;
        InterlockedIncrement64(const_cast<LONG64*>(reinterpret_cast<volatile LONG64*>(&st.seq)));   // odd: writing
        st.slot = s;
        st.gen = gen_;
        st.width = w_;
        st.height = h_;
        st.format = uint32_t(fmt_);
        st.adapter_luid_low = luid_.LowPart;
        st.adapter_luid_high = luid_.HighPart;
        st.present_qpc = qpc;
        st.acquire_qpc = acquired;
        InterlockedIncrement64(const_cast<LONG64*>(reinterpret_cast<volatile LONG64*>(&st.seq)));   // even: done
        if (dev_.event[output_]) SetEvent(dev_.event[output_]);
        return;
    }
    st.replaced++;
}

void SwapChainWorker::run() {
    DWORD task = 0;
    HANDLE av = AvSetMmThreadCharacteristicsW(L"Distribution", &task);
    ComPtr<IDXGIFactory5> f;
    ComPtr<IDXGIAdapter1> a;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&f));
    if (SUCCEEDED(hr)) hr = f->EnumAdapterByLuid(luid_, IID_PPV_ARGS(&a));
    if (SUCCEEDED(hr))
        hr = D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                               D3D11_SDK_VERSION, &d3d_, nullptr, &ctx_);
    ComPtr<IDXGIDevice> dxgi;
    if (SUCCEEDED(hr)) hr = d3d_.As(&dxgi);
    if (SUCCEEDED(hr)) {
        IDARG_IN_SWAPCHAINSETDEVICE in = {};
        in.pDevice = dxgi.Get();
        hr = IddCxSwapChainSetDevice(sc_, &in);
    }
    if (FAILED(hr)) {   // the OS gives the monitor a new swap chain and tries again
        dev_.error("output %u: render device: 0x%08lx", output_, hr);
        if (av) AvRevertMmThreadCharacteristics(av);
        return;
    }
    // Windows signals next_ when a frame is ready. The wait times out after kPollMs anyway and polls the
    // swap chain (as Microsoft's sample driver does), so a frame whose signal went missing is at most that
    // late; such frames are counted in `polled` (diagnostics).
    constexpr DWORD kPollMs = 16;
    HANDLE wait[2] = {next_, stop_};
    bool timed_out = false;
    for (;;) {
        IDARG_OUT_RELEASEANDACQUIREBUFFER buf = {};
        hr = IddCxSwapChainReleaseAndAcquireBuffer(sc_, &buf);
        if (hr == E_PENDING) {
            DWORD w = WaitForMultipleObjects(2, wait, FALSE, kPollMs);
            if (w == WAIT_OBJECT_0 + 1) break;
            if (w == WAIT_OBJECT_0 || w == WAIT_TIMEOUT) { timed_out = w == WAIT_TIMEOUT; continue; }
            break;
        }
        if (FAILED(hr)) break;   // swap chain abandoned (mode change, monitor gone): the OS assigns a new one
        LARGE_INTEGER acquired;
        QueryPerformanceCounter(&acquired);
        if (timed_out) dev_.state->out[output_].polled++;
        timed_out = false;
        {
            ComPtr<IDXGIResource> res;
            res.Attach(buf.MetaData.pSurface);
            ComPtr<ID3D11Texture2D> surface;
            if (SUCCEEDED(res.As(&surface))) publish(surface.Get(), buf.MetaData.PresentDisplayQPCTime, acquired.QuadPart);
            res.Detach();   // (the swap chain keeps its reference)
        }
        IddCxSwapChainFinishedProcessingFrame(sc_);
        if (WaitForSingleObject(stop_, 0) == WAIT_OBJECT_0) break;
    }
    if (av) AvRevertMmThreadCharacteristics(av);
}

// ---------------------------------------------------------------- IddCx callbacks

NTSTATUS AdapterInitFinished(IDDCX_ADAPTER, const IDARG_IN_ADAPTER_INIT_FINISHED* in) {
    if (NT_SUCCESS(in->AdapterInitStatus)) {
        g_dev->prefer_render_adapter();   // before any monitor arrives
        InterlockedExchange(&g_dev->adapter_ready, 1);
    }
    else g_dev->error("adapter init: 0x%08lx", in->AdapterInitStatus);
    return STATUS_SUCCESS;
}

NTSTATUS AdapterCommitModes(IDDCX_ADAPTER, const IDARG_IN_COMMITMODES* in) {
    for (UINT i = 0; i < in->PathCount; ++i) {
        const IDDCX_PATH& p = in->pPaths[i];
        int o = g_dev->output_of(p.MonitorObject);
        if (o < 0) continue;
        fp_idd_output_state& st = g_dev->state->out[o];
        if (p.Flags & IDDCX_PATH_FLAGS_ACTIVE) {
            st.refresh_num = p.TargetVideoSignalInfo.vSyncFreq.Numerator;
            st.refresh_den = p.TargetVideoSignalInfo.vSyncFreq.Denominator;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS ParseMonitorDescription(const IDARG_IN_PARSEMONITORDESCRIPTION* in, IDARG_OUT_PARSEMONITORDESCRIPTION* out) {
    std::vector<Mode> modes = g_dev->modes_for(in->MonitorDescription);
    if (modes.empty()) return STATUS_INVALID_PARAMETER;
    out->MonitorModeBufferOutputCount = UINT(modes.size());
    out->PreferredMonitorModeIdx = 0;
    if (in->MonitorModeBufferInputCount < modes.size()) return in->MonitorModeBufferInputCount ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
    for (size_t i = 0; i < modes.size(); ++i) {
        IDDCX_MONITOR_MODE& m = in->pMonitorModes[i];
        m = {};
        m.Size = sizeof m;
        m.Origin = IDDCX_MONITOR_MODE_ORIGIN_MONITORDESCRIPTOR;
        fill_signal(m.MonitorVideoSignalInfo, modes[i], true);
    }
    return STATUS_SUCCESS;
}

NTSTATUS MonitorGetDefaultModes(IDDCX_MONITOR mon, const IDARG_IN_GETDEFAULTDESCRIPTIONMODES* in,
                                IDARG_OUT_GETDEFAULTDESCRIPTIONMODES* out) {
    std::vector<Mode> modes = g_dev->modes_of(mon);   // (only for monitors without a description: not ours)
    out->DefaultMonitorModeBufferOutputCount = UINT(modes.size());
    out->PreferredMonitorModeIdx = 0;
    if (in->DefaultMonitorModeBufferInputCount < modes.size()) return STATUS_SUCCESS;
    for (size_t i = 0; i < modes.size(); ++i) {
        IDDCX_MONITOR_MODE& m = in->pDefaultMonitorModes[i];
        m = {};
        m.Size = sizeof m;
        m.Origin = IDDCX_MONITOR_MODE_ORIGIN_DRIVER;
        fill_signal(m.MonitorVideoSignalInfo, modes[i], true);
    }
    return STATUS_SUCCESS;
}

NTSTATUS MonitorQueryTargetModes(IDDCX_MONITOR mon, const IDARG_IN_QUERYTARGETMODES* in, IDARG_OUT_QUERYTARGETMODES* out) {
    std::vector<Mode> modes = g_dev->modes_of(mon);
    if (modes.empty()) modes = g_dev->modes_for(in->MonitorDescription);
    out->TargetModeBufferOutputCount = UINT(modes.size());
    if (in->TargetModeBufferInputCount < modes.size()) return STATUS_SUCCESS;
    for (size_t i = 0; i < modes.size(); ++i) {
        IDDCX_TARGET_MODE& t = in->pTargetModes[i];
        t = {};
        t.Size = sizeof t;
        fill_signal(t.TargetVideoSignalInfo.targetVideoSignalInfo, modes[i], false);
    }
    return STATUS_SUCCESS;
}

NTSTATUS MonitorAssignSwapChain(IDDCX_MONITOR mon, const IDARG_IN_SETSWAPCHAIN* in) {
    g_dev->assign(mon, in);
    return STATUS_SUCCESS;
}

NTSTATUS MonitorUnassignSwapChain(IDDCX_MONITOR mon) {
    g_dev->unassign(mon);
    return STATUS_SUCCESS;
}

void DeviceIoControl(WDFDEVICE, WDFREQUEST req, size_t, size_t, ULONG code) {
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    size_t done = 0;
    void* buf = nullptr;
    switch (code) {
    case IOCTL_FP_IDD_INFO:
        st = WdfRequestRetrieveOutputBuffer(req, sizeof(fp_idd_info), &buf, nullptr);
        if (NT_SUCCESS(st)) {
            fp_idd_info i = g_dev->info();
            std::memcpy(buf, &i, sizeof i);
            done = sizeof i;
        }
        break;
    case IOCTL_FP_IDD_CONNECT:
        st = WdfRequestRetrieveInputBuffer(req, sizeof(fp_idd_connect), &buf, nullptr);
        if (NT_SUCCESS(st)) st = g_dev->connect(*static_cast<fp_idd_connect*>(buf));
        break;
    case IOCTL_FP_IDD_SET_VSYNC:
        st = WdfRequestRetrieveInputBuffer(req, sizeof(fp_idd_vsync), &buf, nullptr);
        if (NT_SUCCESS(st)) st = g_dev->set_vsync(*static_cast<fp_idd_vsync*>(buf));
        break;
    case IOCTL_FP_IDD_DISCONNECT:
        st = WdfRequestRetrieveInputBuffer(req, sizeof(fp_idd_disconnect), &buf, nullptr);
        if (NT_SUCCESS(st)) st = g_dev->disconnect(static_cast<fp_idd_disconnect*>(buf)->output);
        break;
    }
    WdfRequestCompleteWithInformation(req, st, done);
}

// ---------------------------------------------------------------- WDF

NTSTATUS DeviceD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE) {
    return WdfObjectGet_DeviceContext(dev)->dev->init_adapter();
}

void DeviceCleanup(WDFOBJECT obj) {
    DeviceContext* c = WdfObjectGet_DeviceContext(obj);
    if (g_dev == c->dev) g_dev = nullptr;
    delete c->dev;
    c->dev = nullptr;
}

NTSTATUS DeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDeviceD0Entry = DeviceD0Entry;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    IDD_CX_CLIENT_CONFIG cfg;
    IDD_CX_CLIENT_CONFIG_INIT(&cfg);
    cfg.EvtIddCxAdapterInitFinished = AdapterInitFinished;
    cfg.EvtIddCxAdapterCommitModes = AdapterCommitModes;
    cfg.EvtIddCxParseMonitorDescription = ParseMonitorDescription;
    cfg.EvtIddCxMonitorGetDefaultDescriptionModes = MonitorGetDefaultModes;
    cfg.EvtIddCxMonitorQueryTargetModes = MonitorQueryTargetModes;
    cfg.EvtIddCxMonitorAssignSwapChain = MonitorAssignSwapChain;
    cfg.EvtIddCxMonitorUnassignSwapChain = MonitorUnassignSwapChain;
    cfg.EvtIddCxDeviceIoControl = DeviceIoControl;
    NTSTATUS st = IddCxDeviceInitConfig(init, &cfg);
    if (!NT_SUCCESS(st)) return st;

    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DeviceContext);
    attr.EvtCleanupCallback = DeviceCleanup;
    WDFDEVICE dev = nullptr;
    st = WdfDeviceCreate(&init, &attr, &dev);
    if (!NT_SUCCESS(st)) return st;
    st = IddCxDeviceInitialize(dev);
    if (!NT_SUCCESS(st)) return st;
    Device* d = new (std::nothrow) Device(dev);
    if (!d) return STATUS_NO_MEMORY;
    WdfObjectGet_DeviceContext(dev)->dev = d;
    g_dev = d;
    return WdfDeviceCreateDeviceInterface(dev, &kInterfaceGuid, nullptr);
}

}  // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry) {
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, DeviceAdd);
    return WdfDriverCreate(driver, registry, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
