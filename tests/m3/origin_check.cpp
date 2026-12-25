// FARPOINT_FRAME_IMPORTED check (test guest, as root, no compositor running).
//
// Commits two framebuffers on farpoint output 0 and reads them back through /dev/farpoint-ctl:
//   1. a farpoint dumb buffer                          -> flag must be clear
//   2. a dumb buffer of another DRM device (virtio-gpu), PRIME-imported into farpoint -> flag must be set
// The second is what a compositor does when it hands farpoint its rendering GPU's buffers.
// Also checks that the same buffer is delivered as the same dma-buf each time (stable inode), which
// lets the host cache its import.
//
//   g++ -std=c++20 -I/usr/include/libdrm origin_check.cpp -o origin_check -ldrm
//   sudo ./origin_check
#include "../../driver/linux/farpoint_drm_uapi.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

int fails = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}

int open_card(bool want_farpoint) {
    for (int i = 0; i < 8; ++i) {
        std::string p = "/dev/dri/card" + std::to_string(i);
        int fd = open(p.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        drmVersion* v = drmGetVersion(fd);
        bool fp = v && !std::strcmp(v->name, "farpoint");
        drmFreeVersion(v);
        if (fp == want_farpoint) return fd;
        close(fd);
    }
    return -1;
}

struct Dumb { uint32_t handle = 0, pitch = 0; uint64_t size = 0; };

bool dumb(int fd, uint32_t w, uint32_t h, Dumb& d) {
    drm_mode_create_dumb c{};
    c.width = w; c.height = h; c.bpp = 32;
    if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) return false;
    d.handle = c.handle; d.pitch = c.pitch; d.size = c.size;
    return true;
}

// Commits fb on the output, then returns the delivered frame whose buffer_id is fb.
bool show_and_get(int card, int ctl, uint32_t crtc, uint32_t conn, drmModeModeInfo& mode, uint32_t fb,
                  farpoint_frame& out, ino_t* inode = nullptr) {
    // The commit that enables the output is a mode change, which discards the undelivered frame (contract),
    // so commit the same buffer again: the second one is a plain plane update.
    for (int k = 0; k < 2; ++k)
        if (drmModeSetCrtc(card, crtc, fb, 0, 0, &conn, 1, &mode)) { perror("SetCrtc"); return false; }
    for (int tries = 0; tries < 50; ++tries) {
        pollfd p{ctl, POLLIN, 0};
        poll(&p, 1, 100);
        farpoint_frame f{};
        if (ioctl(ctl, FARPOINT_IOC_GET_FRAME, &f)) continue;
        struct stat sb{};
        if (inode && f.buffer_id == fb && fstat(f.dmabuf_fd, &sb) == 0) *inode = sb.st_ino;
        close(f.dmabuf_fd);
        farpoint_release r{};
        r.frame_id = f.frame_id;
        ioctl(ctl, FARPOINT_IOC_RELEASE, &r);
        if (f.buffer_id == fb) { out = f; return true; }
    }
    return false;
}

}  // namespace

int main() {
    int fpc = open_card(true), other = open_card(false);
    int ctl = open("/dev/farpoint-ctl", O_RDWR | O_CLOEXEC);
    if (fpc < 0 || other < 0 || ctl < 0) { std::fprintf(stderr, "need farpoint, another card and ctl\n"); return 2; }
    farpoint_connect c{0, 1};
    ioctl(ctl, FARPOINT_IOC_SET_CONNECTED, &c);
    usleep(300000);

    drmModeRes* res = drmModeGetResources(fpc);
    drmModeConnector* conn = nullptr;
    for (int i = 0; res && i < res->count_connectors && !conn; ++i) {
        drmModeConnector* k = drmModeGetConnector(fpc, res->connectors[i]);
        if (k && k->connection == DRM_MODE_CONNECTED && k->count_modes) conn = k;
        else drmModeFreeConnector(k);
    }
    if (!conn) { std::fprintf(stderr, "no connected farpoint output\n"); return 2; }
    drmModeModeInfo mode = conn->modes[0];
    drmModeEncoder* enc = drmModeGetEncoder(fpc, conn->encoders[0]);
    uint32_t crtc = 0;
    for (int i = 0; i < res->count_crtcs; ++i)
        if (enc->possible_crtcs & (1u << i)) { crtc = res->crtcs[i]; break; }
    uint32_t w = mode.hdisplay, h = mode.vdisplay;

    Dumb own;
    uint32_t fb_own = 0;
    check(dumb(fpc, w, h, own) &&
              drmModeAddFB2(fpc, w, h, DRM_FORMAT_XRGB8888, (uint32_t[4]){own.handle}, (uint32_t[4]){own.pitch},
                            (uint32_t[4]){0}, &fb_own, 0) == 0,
          "farpoint dumb framebuffer");
    farpoint_frame f{};
    ino_t ino1 = 0, ino2 = 0;
    bool got = show_and_get(fpc, ctl, crtc, conn->connector_id, mode, fb_own, f, &ino1);
    check(got, "frame delivered for the farpoint dumb buffer");
    check(got && !(f.flags & FARPOINT_FRAME_IMPORTED), "  ...not flagged imported");
    got = show_and_get(fpc, ctl, crtc, conn->connector_id, mode, fb_own, f, &ino2);
    check(got && ino1 && ino1 == ino2, "  ...delivered again as the same dma-buf (stable inode)");

    Dumb foreign;
    int dmabuf = -1;
    uint32_t imported = 0, fb_imp = 0;
    bool ok = dumb(other, w, h, foreign) && drmPrimeHandleToFD(other, foreign.handle, DRM_CLOEXEC, &dmabuf) == 0 &&
              drmPrimeFDToHandle(fpc, dmabuf, &imported) == 0 &&
              drmModeAddFB2(fpc, w, h, DRM_FORMAT_XRGB8888, (uint32_t[4]){imported}, (uint32_t[4]){foreign.pitch},
                            (uint32_t[4]){0}, &fb_imp, 0) == 0;
    check(ok, "buffer from the other GPU imported into farpoint (allow_import=1)");
    if (ok) {
        f = {};
        ino_t imp1 = 0, imp2 = 0;
        got = show_and_get(fpc, ctl, crtc, conn->connector_id, mode, fb_imp, f, &imp1);
        check(got, "frame delivered for the imported buffer");
        check(got && (f.flags & FARPOINT_FRAME_IMPORTED), "  ...flagged imported");
        got = show_and_get(fpc, ctl, crtc, conn->connector_id, mode, fb_imp, f, &imp2);
        check(got && imp1 && imp1 == imp2, "  ...delivered again as the same dma-buf (stable inode)");
        check(imp1 != ino1, "  ...a different dma-buf from the dumb buffer's");
    }

    // Free the dumb buffer (fb, then handle): its cached dma-buf must go with it, so a new buffer is a new dma-buf.
    drmModeSetCrtc(fpc, crtc, 0, 0, 0, nullptr, 0, nullptr);
    drmModeRmFB(fpc, fb_own);
    drm_mode_destroy_dumb dd{own.handle};
    drmIoctl(fpc, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
    Dumb own2;
    uint32_t fb_own2 = 0;
    ino_t ino3 = 0;
    if (dumb(fpc, w, h, own2) &&
        drmModeAddFB2(fpc, w, h, DRM_FORMAT_XRGB8888, (uint32_t[4]){own2.handle}, (uint32_t[4]){own2.pitch},
                      (uint32_t[4]){0}, &fb_own2, 0) == 0) {
        got = show_and_get(fpc, ctl, crtc, conn->connector_id, mode, fb_own2, f, &ino3);
        check(got && ino3 && ino3 != ino1, "a new dumb buffer is a new dma-buf");
    }
    drmModeSetCrtc(fpc, crtc, 0, 0, 0, nullptr, 0, nullptr);
    c.connected = 0;
    ioctl(ctl, FARPOINT_IOC_SET_CONNECTED, &c);
    std::printf("%s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
