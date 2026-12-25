// farpoint-kmstest: drive farpoint-drm outputs without a compositor (M1).
//
// Becomes DRM master on the farpoint card, sets each connected output's
// preferred mode and page-flips double-buffered dumb buffers on every vblank.
// Every frame carries a machine-readable counter so a consumer can identify it
// from pixels alone:
//
//   row of 36 cells at y = 40..120, each cell_width(w) px wide (48 px, or less
//   so the row fits narrower modes), starting at x = 40:
//     cells 0-3   output id (MSB first)      cells 4-35  frame counter (MSB first)
//   white = 1, black = 0; background colour differs per output; a bar moves
//   CELL/4 px per frame below the cells.
//
//   farpoint-kmstest [--seconds N] [--outputs MASK] [--mode WxH]
//   farpoint-kmstest --off   disable every farpoint output and exit (KMS keeps the last
//                            compositor's buffers on screen otherwise, which pins them)
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <string>
#include <vector>

namespace {

constexpr int CELL = 48;
constexpr int CELLS_X0 = 40, CELLS_Y0 = 40, CELLS_H = 80;
inline int cell_width(uint32_t w) { int c = (int(w) - 2 * CELLS_X0) / 36; return c < CELL ? c : CELL; }
volatile std::sig_atomic_t g_stop = 0;

struct Buffer {
    uint32_t handle = 0, fb = 0, pitch = 0;
    uint64_t size = 0;
    uint8_t* map = nullptr;
};

struct Output {
    unsigned index = 0;            // farpoint output index (connector order)
    uint32_t connector = 0, crtc = 0, plane = 0, blob = 0;
    drmModeModeInfo mode{};
    Buffer buf[2];
    int back = 0;
    uint64_t frame = 0;
    bool flip_pending = false;
    // property ids
    uint32_t p_crtc_id = 0, p_active = 0, p_mode_id = 0;
    uint32_t p_fb_id = 0, p_plane_crtc = 0, p_src_x = 0, p_src_y = 0, p_src_w = 0, p_src_h = 0,
             p_crtc_x = 0, p_crtc_y = 0, p_crtc_w = 0, p_crtc_h = 0;
};

uint32_t prop_id(int fd, uint32_t obj, uint32_t type, const char* name) {
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd, obj, type);
    uint32_t id = 0;
    for (uint32_t i = 0; props && i < props->count_props; ++i) {
        drmModePropertyRes* p = drmModeGetProperty(fd, props->props[i]);
        if (p && std::strcmp(p->name, name) == 0) id = p->prop_id;
        drmModeFreeProperty(p);
    }
    drmModeFreeObjectProperties(props);
    if (!id) { std::fprintf(stderr, "property %s not found on %u\n", name, obj); std::exit(1); }
    return id;
}

int open_farpoint() {
    for (int i = 0; i < 16; ++i) {
        std::string path = "/dev/dri/card" + std::to_string(i);
        int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        drmVersion* v = drmGetVersion(fd);
        bool ok = v && std::strcmp(v->name, "farpoint") == 0;
        drmFreeVersion(v);
        if (ok) { std::fprintf(stderr, "using %s\n", path.c_str()); return fd; }
        close(fd);
    }
    std::fprintf(stderr, "no farpoint DRM device found\n");
    std::exit(1);
}

Buffer make_buffer(int fd, uint32_t w, uint32_t h) {
    Buffer b;
    drm_mode_create_dumb c{};
    c.width = w; c.height = h; c.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) { perror("CREATE_DUMB"); std::exit(1); }
    b.handle = c.handle; b.pitch = c.pitch; b.size = c.size;
    uint32_t handles[4] = {b.handle}, pitches[4] = {b.pitch}, offsets[4] = {0};
    if (drmModeAddFB2(fd, w, h, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &b.fb, 0)) {
        perror("AddFB2"); std::exit(1);
    }
    drm_mode_map_dumb m{};
    m.handle = b.handle;
    if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m)) { perror("MAP_DUMB"); std::exit(1); }
    b.map = static_cast<uint8_t*>(mmap(nullptr, b.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset));
    if (b.map == MAP_FAILED) { perror("mmap"); std::exit(1); }
    return b;
}

void fill(const Buffer& b, uint32_t w, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t c) {
    for (uint32_t y = y0; y < y1; ++y) {
        auto* row = reinterpret_cast<uint32_t*>(b.map + size_t(y) * b.pitch);
        for (uint32_t x = x0; x < x1 && x < w; ++x) row[x] = c;
    }
}

void draw(Output& o) {
    const Buffer& b = o.buf[o.back];
    uint32_t w = o.mode.hdisplay, h = o.mode.vdisplay;
    static const uint32_t bg[] = {0x00102040, 0x00401010, 0x00104010, 0x00403810};
    fill(b, w, 0, 0, w, h, bg[o.index % 4]);
    uint64_t bits = (uint64_t(o.index & 0xF) << 32) | (o.frame & 0xFFFFFFFFu);
    int cw = cell_width(w);
    for (int k = 0; k < 36; ++k) {
        bool one = (bits >> (35 - k)) & 1;
        uint32_t x = CELLS_X0 + k * cw;
        fill(b, w, x + 4, CELLS_Y0, x + cw - 4, CELLS_Y0 + CELLS_H, one ? 0x00FFFFFF : 0x00000000);
    }
    uint32_t bx = (o.frame * (cw / 4)) % (w - 32);
    fill(b, w, bx, CELLS_Y0 + CELLS_H + 40, bx + 32, h - 40, 0x00FFFF00);
}

int commit(int fd, std::vector<Output>& outs, bool modeset) {
    drmModeAtomicReq* req = drmModeAtomicAlloc();
    for (auto& o : outs) {
        if (o.flip_pending) continue;
        if (modeset) {
            drmModeAtomicAddProperty(req, o.connector, o.p_crtc_id, o.crtc);
            drmModeAtomicAddProperty(req, o.crtc, o.p_active, 1);
            drmModeAtomicAddProperty(req, o.crtc, o.p_mode_id, o.blob);
            drmModeAtomicAddProperty(req, o.plane, o.p_plane_crtc, o.crtc);
            drmModeAtomicAddProperty(req, o.plane, o.p_src_x, 0);
            drmModeAtomicAddProperty(req, o.plane, o.p_src_y, 0);
            drmModeAtomicAddProperty(req, o.plane, o.p_src_w, uint64_t(o.mode.hdisplay) << 16);
            drmModeAtomicAddProperty(req, o.plane, o.p_src_h, uint64_t(o.mode.vdisplay) << 16);
            drmModeAtomicAddProperty(req, o.plane, o.p_crtc_x, 0);
            drmModeAtomicAddProperty(req, o.plane, o.p_crtc_y, 0);
            drmModeAtomicAddProperty(req, o.plane, o.p_crtc_w, o.mode.hdisplay);
            drmModeAtomicAddProperty(req, o.plane, o.p_crtc_h, o.mode.vdisplay);
        }
        drmModeAtomicAddProperty(req, o.plane, o.p_fb_id, o.buf[o.back].fb);
    }
    uint32_t flags = DRM_MODE_PAGE_FLIP_EVENT | (modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : DRM_MODE_ATOMIC_NONBLOCK);
    int ret = drmModeAtomicCommit(fd, req, flags, &outs);
    drmModeAtomicFree(req);
    if (ret == 0)
        for (auto& o : outs)
            if (!o.flip_pending) o.flip_pending = true;
    return ret;
}

void on_flip(int, unsigned, unsigned, unsigned, unsigned crtc_id, void* data) {
    auto* outs = static_cast<std::vector<Output>*>(data);
    for (auto& o : *outs)
        if (o.crtc == crtc_id) {
            o.flip_pending = false;
            o.back ^= 1;
            o.frame++;
            draw(o);
        }
}

}  // namespace

int main(int argc, char** argv) {
    double seconds = 0;
    unsigned mask = 0xF;
    unsigned want_w = 0, want_h = 0;
    bool off = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--seconds" && i + 1 < argc) seconds = std::atof(argv[++i]);
        else if (a == "--outputs" && i + 1 < argc) mask = std::strtoul(argv[++i], nullptr, 0);
        else if (a == "--mode" && i + 1 < argc && std::sscanf(argv[i + 1], "%ux%u", &want_w, &want_h) == 2) ++i;
        else if (a == "--off") off = true;
        else { std::fprintf(stderr, "usage: %s [--seconds N] [--outputs MASK] [--mode WxH] | --off\n", argv[0]); return 2; }
    }
    std::signal(SIGINT, [](int) { g_stop = 1; });
    std::signal(SIGTERM, [](int) { g_stop = 1; });

    int fd = open_farpoint();
    drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1);
    if (drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1)) { perror("ATOMIC cap"); return 1; }
    if (drmSetMaster(fd)) { perror("drmSetMaster (is a compositor running?)"); return 1; }

    drmModeRes* res = drmModeGetResources(fd);
    drmModePlaneRes* pres = drmModeGetPlaneResources(fd);
    if (off) {
        drmModeAtomicReq* req = drmModeAtomicAlloc();
        for (int i = 0; i < res->count_connectors; ++i)
            drmModeAtomicAddProperty(req, res->connectors[i],
                                     prop_id(fd, res->connectors[i], DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID"), 0);
        for (uint32_t i = 0; i < pres->count_planes; ++i) {
            drmModeAtomicAddProperty(req, pres->planes[i], prop_id(fd, pres->planes[i], DRM_MODE_OBJECT_PLANE, "FB_ID"), 0);
            drmModeAtomicAddProperty(req, pres->planes[i], prop_id(fd, pres->planes[i], DRM_MODE_OBJECT_PLANE, "CRTC_ID"), 0);
        }
        for (int i = 0; i < res->count_crtcs; ++i) {
            drmModeAtomicAddProperty(req, res->crtcs[i], prop_id(fd, res->crtcs[i], DRM_MODE_OBJECT_CRTC, "ACTIVE"), 0);
            drmModeAtomicAddProperty(req, res->crtcs[i], prop_id(fd, res->crtcs[i], DRM_MODE_OBJECT_CRTC, "MODE_ID"), 0);
        }
        int ret = drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
        drmModeAtomicFree(req);
        if (ret) { perror("disable commit"); return 1; }
        std::fprintf(stderr, "all farpoint outputs disabled\n");
        drmDropMaster(fd);
        close(fd);
        return 0;
    }
    std::vector<Output> outs;
    for (int i = 0; i < res->count_connectors; ++i) {
        drmModeConnector* c = drmModeGetConnector(fd, res->connectors[i]);
        if (!c) continue;
        if (c->connection == DRM_MODE_CONNECTED && c->count_modes > 0 && ((mask >> i) & 1)) {
            Output o;
            o.index = i;
            o.connector = c->connector_id;
            o.mode = c->modes[0];
            for (int m = 0; m < c->count_modes; ++m)
                if (want_w ? (c->modes[m].hdisplay == want_w && c->modes[m].vdisplay == want_h)
                           : (c->modes[m].type & DRM_MODE_TYPE_PREFERRED)) { o.mode = c->modes[m]; break; }
            drmModeEncoder* e = drmModeGetEncoder(fd, c->encoders[0]);
            for (int k = 0; k < res->count_crtcs; ++k)
                if (e->possible_crtcs & (1u << k)) { o.crtc = res->crtcs[k]; break; }
            drmModeFreeEncoder(e);
            for (uint32_t p = 0; p < pres->count_planes; ++p) {
                drmModePlane* pl = drmModeGetPlane(fd, pres->planes[p]);
                int crtc_idx = -1;
                for (int k = 0; k < res->count_crtcs; ++k) if (res->crtcs[k] == o.crtc) crtc_idx = k;
                if (pl && (pl->possible_crtcs & (1u << crtc_idx))) o.plane = pl->plane_id;
                drmModeFreePlane(pl);
                if (o.plane) break;
            }
            drmModeCreatePropertyBlob(fd, &o.mode, sizeof(o.mode), &o.blob);
            o.p_crtc_id = prop_id(fd, o.connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
            o.p_active = prop_id(fd, o.crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE");
            o.p_mode_id = prop_id(fd, o.crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID");
            const char* pn[] = {"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
                                "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
            uint32_t* pp[] = {&o.p_fb_id, &o.p_plane_crtc, &o.p_src_x, &o.p_src_y, &o.p_src_w,
                              &o.p_src_h, &o.p_crtc_x, &o.p_crtc_y, &o.p_crtc_w, &o.p_crtc_h};
            for (int k = 0; k < 10; ++k) *pp[k] = prop_id(fd, o.plane, DRM_MODE_OBJECT_PLANE, pn[k]);
            for (auto& b : o.buf) b = make_buffer(fd, o.mode.hdisplay, o.mode.vdisplay);
            std::fprintf(stderr, "output %u: connector %u crtc %u plane %u mode %s %ux%u@%u\n", o.index,
                         o.connector, o.crtc, o.plane, o.mode.name, o.mode.hdisplay, o.mode.vdisplay,
                         o.mode.vrefresh);
            outs.push_back(o);
        }
        drmModeFreeConnector(c);
    }
    if (outs.empty()) { std::fprintf(stderr, "no connected outputs\n"); return 1; }
    for (auto& o : outs) draw(o);
    if (commit(fd, outs, true)) { perror("modeset commit"); return 1; }

    drmEventContext ev{};
    ev.version = 3;
    ev.page_flip_handler2 = on_flip;
    auto t0 = std::chrono::steady_clock::now();
    while (!g_stop) {
        if (seconds > 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > seconds)
            break;
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 1000) > 0) drmHandleEvent(fd, &ev);
        bool any_ready = false;
        for (auto& o : outs) any_ready |= !o.flip_pending;
        if (any_ready) commit(fd, outs, false);
    }
    double el = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    for (auto& o : outs)
        std::printf("output %u: %llu frames in %.1f s (%.2f fps)\n", o.index, (unsigned long long)o.frame, el,
                    o.frame / el);
    drmDropMaster(fd);
    close(fd);
    return 0;
}
