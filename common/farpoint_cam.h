// Webcam: Farstation's camera as a virtual camera on the workstation.
//
// During a session the host creates "Farpoint camera (Farstation)" with v4l2loopback (its control
// device, so other users of v4l2loopback, e.g. OBS, are unaffected) and removes it at the end. Until an
// application really uses it the host feeds it a still placeholder, so it is listed and opens like a
// camera. When an application has held it open for a moment (not just a browser listing devices), the
// host sends CAM on=1 w= h= fps=; Farstation starts its camera and streams the camera's own MJPEG frames,
// unchanged, over a paired TLS connection of their own: first line "CAM w= h= fps=", then for each frame
// a CamFrame header and the JPEG. CAM on=0 (the last application closed it) stops the camera. The host
// decodes each frame into YUYV, the format every camera application takes.
#pragma once

#include <cstdint>

namespace fp {

constexpr uint32_t CAM_MAGIC = 0x31435046;   // "FPC1" little-endian
constexpr uint32_t CAM_MAX_FRAME = 4u << 20; // a JPEG larger than 4 MB is not a webcam frame

#pragma pack(push, 1)
struct CamFrame {        // little-endian
    uint32_t magic;      // CAM_MAGIC
    uint32_t bytes;      // JPEG length that follows
    uint64_t ts_ns;      // client CLOCK_MONOTONIC when captured
};
#pragma pack(pop)
static_assert(sizeof(CamFrame) == 16);

}  // namespace fp
