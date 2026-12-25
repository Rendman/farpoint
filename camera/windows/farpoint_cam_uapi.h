/* SPDX-License-Identifier: MIT */
/*
 * farpoint-cam (Windows): the virtual camera "Farpoint camera (Farstation)" and the Farpoint host service.
 * The Windows counterpart of the Linux host's v4l2loopback camera (common/farpoint_cam.h).
 * Plain C, built by MSVC (farpoint_cam.dll) and MinGW-w64 (host).
 *
 * farpoint_cam.dll is a Media Foundation media source (a COM in-process server, FP_CAM_CLSID). The host
 * registers it, creates the camera with MFCreateVirtualCamera (through the DLL's exported FpCamCreate, as
 * MinGW lacks the headers) and removes it (FpCamRemove) when the session ends. Windows' Frame Server loads
 * the DLL (as LOCAL SERVICE, in session 0) when an application opens the camera.
 *
 * Frames: the host decodes Farstation's MJPEG and writes each picture (NV12, FP_CAM_W x FP_CAM_H) into the
 * shared state and sets FP_CAM_EVENT_NAME; the media source hands each new picture to the application as it
 * comes (at most about 2 x FP_CAM_FPS), or the last one / dark grey at FP_CAM_FPS while none comes. `seq` is a seqlock (odd while the host writes; re-read if it changed).
 * The media source stamps `request_qpc` each time an application takes a picture: the host tells Farstation
 * to run its camera while that keeps changing (CAM on=1), and to stop it when it stops (CAM on=0).
 *
 * Named objects (Global\ namespace, SYSTEM / Administrators / LOCAL SERVICE):
 *   FP_CAM_STATE_NAME   struct fp_cam_state followed by the NV12 picture (file mapping, FP_CAM_MAP_SIZE)
 *   FP_CAM_EVENT_NAME   auto-reset event, set when a new picture is in: the media source hands it out at once
 */
#ifndef FARPOINT_CAM_UAPI_H
#define FARPOINT_CAM_UAPI_H

#include <stdint.h>

#define FP_CAM_VERSION 1
#define FP_CAM_W 1280
#define FP_CAM_H 720
#define FP_CAM_FPS 30
#define FP_CAM_NV12_SIZE (FP_CAM_W * FP_CAM_H * 3 / 2)
#define FP_CAM_STATE_NAME L"Global\\FarpointCam-State"
#define FP_CAM_EVENT_NAME L"Global\\FarpointCam-Picture"   /* auto-reset, set by the host per new picture */
#define FP_CAM_FRIENDLY_NAME L"Farpoint camera (Farstation)"

/* {514b4f57-5a22-4712-8bc9-ea3e4fc61eec} */
#define FP_CAM_CLSID_STR L"{514b4f57-5a22-4712-8bc9-ea3e4fc61eec}"
#define FP_CAM_CLSID_INIT { 0x514b4f57, 0x5a22, 0x4712, { 0x8b, 0xc9, 0xea, 0x3e, 0x4f, 0xc6, 0x1e, 0xec } }

struct fp_cam_state {
    uint32_t version;
    uint32_t width, height;        /* the picture's size (FP_CAM_W x FP_CAM_H) */
    uint32_t has_picture;          /* a picture from Farstation is there (else the media source shows grey) */
    volatile int64_t seq;          /* seqlock over the picture: odd while the host writes it */
    int64_t picture_qpc;           /* QueryPerformanceCounter when the host wrote the picture */
    volatile int64_t request_qpc;  /* written by the media source: an application took a picture then */
    volatile int64_t requests;     /* written by the media source: pictures handed out */
    uint8_t reserved[64];
};

#define FP_CAM_PICTURE_OFFSET 256  /* the NV12 picture: Y plane, then interleaved UV */
#define FP_CAM_MAP_SIZE (FP_CAM_PICTURE_OFFSET + FP_CAM_NV12_SIZE)

/* farpoint_cam.dll exports (C, __stdcall): create the camera (an opaque handle, or null and *hr) and remove it. */
typedef void* (__stdcall *fp_cam_create_fn)(long* hr);
typedef void (__stdcall *fp_cam_remove_fn)(void* cam);

#endif
