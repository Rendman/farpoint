/* SPDX-License-Identifier: MIT */
/*
 * farpoint-idd (the Windows virtual-display driver, an IddCx UMDF driver) and the Farpoint host service:
 * control interface and frame handoff. The Windows counterpart of driver/linux/farpoint_drm_uapi.h.
 * Plain C, built by MSVC (driver) and MinGW-w64 (host).
 *
 * Control: the driver registers a device interface (FP_IDD_INTERFACE_GUID, SYSTEM and Administrators
 * only); the host opens it and sends the IOCTLs below.
 *   CONNECT    a virtual monitor on output N, described by the given EDID: Windows sees it arrive like a
 *              plugged-in monitor. Its modes are the EDID's detailed timings (the first is preferred).
 *              An output already connected is disconnected first (identity or mode change).
 *   DISCONNECT the monitor leaves.
 *   SET_VSYNC  the monitor's exact refresh rate (vsync_num / vsync_den Hz) while it stays connected: Windows
 *              switches its mode. Windows composes a virtual monitor on a grid of whole refresh periods
 *              counted from QueryPerformanceCounter zero, so the rate also places the refreshes in time
 *              (the host's phase lock). CONNECT takes the same (0: the EDID timing's own rate).
 *
 * Frame handoff (version 2):
 *   - Windows hands the driver each new desktop image of a monitor (only when something changed). The
 *     driver copies it on the GPU into one of FP_IDD_SLOTS textures shared with the host (NT handles by
 *     name, keyed mutex key 0) and publishes it in the shared state, then signals the output's event.
 *   - A slot the host holds (keyed mutex acquired) is skipped; if every slot is held the frame is dropped
 *     and counted in `replaced`. The desktop never waits for the host.
 *   - Copy out quickly: acquire the slot's keyed mutex, copy (or encode), release.
 *   - The textures live on the monitor's render adapter (`adapter_luid`): open them on a device created
 *     on that adapter. A new swap chain or mode makes new textures (`gen` changes).
 *   - The published state is a seqlock: `seq` is odd while the driver writes; re-read if it changed.
 *     The newest frame stays published, so a consumer that attaches late gets the current picture.
 *
 * Named objects (Global\ namespace, SYSTEM / Administrators / LOCAL SERVICE):
 *   FP_IDD_STATE_NAME                    struct fp_idd_state (file mapping)
 *   FP_IDD_EVENT_FMT  (output)            auto-reset event, set per published frame
 *   FP_IDD_TEXTURE_FMT (output, gen, slot) shared texture
 */
#ifndef FARPOINT_IDD_UAPI_H
#define FARPOINT_IDD_UAPI_H

#include <stdint.h>

#define FP_IDD_VERSION 3   /* 2: fp_idd_output_state.polled; 3: exact refresh rates (vsync_num/den, SET_VSYNC) */
#define FP_IDD_MAX_OUTPUTS 4
#define FP_IDD_SLOTS 3
#define FP_IDD_HARDWARE_ID L"Root\\FarpointIdd"

/* {6c4a1a54-2f3e-4f7b-9d1e-46617270ef01} */
#define FP_IDD_INTERFACE_GUID_INIT { 0x6c4a1a54, 0x2f3e, 0x4f7b, { 0x9d, 0x1e, 0x46, 0x61, 0x72, 0x70, 0xef, 0x01 } }

#define FP_IDD_STATE_NAME L"Global\\FarpointIdd-State"
#define FP_IDD_EVENT_FMT L"Global\\FarpointIdd-Frame-%u"
#define FP_IDD_TEXTURE_FMT L"Global\\FarpointIdd-Tex-%u-%u-%u"

/* CTL_CODE(FILE_DEVICE_UNKNOWN, 0x900 + n, METHOD_BUFFERED, FILE_ANY_ACCESS) */
#define FP_IDD_IOCTL(n) ((0x00000022u << 16) | ((0x900u + (n)) << 2))
#define IOCTL_FP_IDD_INFO       FP_IDD_IOCTL(0)   /* out: struct fp_idd_info */
#define IOCTL_FP_IDD_CONNECT    FP_IDD_IOCTL(1)   /* in: struct fp_idd_connect */
#define IOCTL_FP_IDD_DISCONNECT FP_IDD_IOCTL(2)   /* in: struct fp_idd_disconnect */
#define IOCTL_FP_IDD_SET_VSYNC  FP_IDD_IOCTL(3)   /* in: struct fp_idd_vsync */

struct fp_idd_info {
    uint32_t version;
    uint32_t adapter_ready;        /* IddCx adapter initialised: monitors can be connected */
    uint32_t num_outputs;
    uint32_t connected_mask;       /* bit N: output N has a monitor */
    char last_error[128];          /* the driver's most recent failure, for diagnostics */
    char render_adapter[128];      /* the GPU the driver asked Windows to render its monitors on */
};

struct fp_idd_connect {
    uint32_t output;
    uint32_t edid_len;             /* 128 or 256 */
    uint8_t edid[256];
    uint32_t vsync_num, vsync_den; /* exact refresh rate in Hz (0: the EDID timing's) */
};

struct fp_idd_disconnect {
    uint32_t output;
};

struct fp_idd_vsync {
    uint32_t output;
    uint32_t vsync_num, vsync_den;
};

struct fp_idd_output_state {
    volatile int64_t seq;          /* seqlock: odd while written; frames published = seq / 2 */
    uint32_t connected;            /* a monitor is on this output */
    uint32_t active;               /* Windows assigned it a swap chain (it shows a desktop) */
    uint32_t slot;                 /* the newest frame's slot */
    uint32_t gen;                  /* texture generation (names) */
    uint32_t width, height;
    uint32_t format;               /* DXGI_FORMAT of the textures */
    uint32_t adapter_luid_low;
    int32_t adapter_luid_high;
    uint32_t refresh_num, refresh_den;   /* the mode Windows set (vertical refresh, Hz as a fraction) */
    int64_t present_qpc;           /* QueryPerformanceCounter when Windows presented the frame (as Windows reports it:
                                      computed, not measured; after a mode change no longer on the QPC timeline) */
    int64_t acquire_qpc;           /* QueryPerformanceCounter when the driver received the frame (measured) */
    uint64_t presented;            /* frames Windows handed the driver */
    uint64_t replaced;             /* frames dropped: every slot held by the host */
    uint64_t polled;               /* frames found by polling: Windows didn't signal the frame event */
};

struct fp_idd_state {
    uint32_t version;
    uint32_t num_outputs;
    struct fp_idd_output_state out[FP_IDD_MAX_OUTPUTS];
};

#endif
