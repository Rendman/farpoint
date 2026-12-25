/* SPDX-License-Identifier: (GPL-2.0+ WITH Linux-syscall-note) OR MIT */
/*
 * farpoint-drm control interface (/dev/farpoint-ctl), shared by the kernel
 * driver and the Farpoint host service.
 *
 * Frame handoff contract (version 1)
 * ----------------------------------
 * - A frame is published when an atomic commit puts a framebuffer on an
 *   output's primary plane. The commit has already waited for the buffer's
 *   fences, so its contents are complete when the consumer sees it.
 * - Each output keeps at most one undelivered frame. A newer commit replaces
 *   it (counted in `replaced_before`/`replaced`). The desktop never waits for
 *   the consumer.
 * - FARPOINT_IOC_GET_FRAME hands the consumer a new fd for the frame's
 *   buffer. While the compositor holds that buffer, every frame in it comes
 *   back as the same dma-buf (same inode), so a consumer may cache its import
 *   by dma-buf identity. The driver keeps the framebuffer alive until
 *   FARPOINT_IOC_RELEASE (or until the consumer closes the control device),
 *   at most FARPOINT_MAX_HELD frames at once.
 * - Keeping the buffer alive does not stop the compositor from rendering into
 *   it again once a newer frame is on screen. RELEASE reports `superseded`
 *   when a newer frame was published on that output while this one was held:
 *   the data read may then mix two frames. Copy out quickly, then release.
 * - When a consumer opens the control device, each active output's current
 *   on-screen frame is published at once (its original sequence and commit
 *   time), so a static desktop has a first frame without a new commit.
 * - A mode change bumps `mode_gen` and discards the undelivered frame.
 * - Closing the control device releases everything; outputs stay connected
 *   and the desktop keeps running.
 */
#ifndef FARPOINT_DRM_UAPI_H
#define FARPOINT_DRM_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define FARPOINT_CTL_VERSION 1
#define FARPOINT_MAX_OUTPUTS 4
#define FARPOINT_MAX_HELD 8

struct farpoint_output_info {
	__u32 index;
	__u32 connected;     /* hotplug state reported to the desktop */
	__u32 active;        /* CRTC enabled by the compositor */
	__u32 width;
	__u32 height;
	__u32 refresh_mhz;   /* vertical refresh in millihertz */
	__u32 mode_gen;      /* bumped on every mode set/enable */
	__u32 edid_serial;   /* as in the EDID (the client monitor's when an identity is set) */
	__u64 commits;      /* frames committed to the plane */
	__u64 published;     /* frames offered to the consumer */
	__u64 replaced;      /* offered frames replaced before delivery */
	__u64 delivered;
	__u64 released;
	__u64 superseded;    /* released after a newer frame was published */
};

struct farpoint_info {
	__u32 version;
	__u32 num_outputs;
	__u32 consumer_attached;
	__u32 held;
	struct farpoint_output_info outputs[FARPOINT_MAX_OUTPUTS];
};

struct farpoint_connect {
	__u32 output;
	__u32 connected;
};

/*
 * Preferred timing of an output: becomes the first detailed timing of its
 * EDID (replacing the default 1920x1080@60.000), followed by a hotplug event so
 * the desktop re-reads the modes. Used to match a client monitor's refresh
 * (e.g. 59.951 Hz). Only 1920x1080 is accepted for now, 24-75 Hz; the refresh
 * is quantised by the EDID's 10 kHz pixel-clock unit (about 0.004 Hz).
 */
struct farpoint_timing {
	__u32 output;
	__u32 width;
	__u32 height;
	__u32 refresh_mhz;   /* in: requested; out: what the EDID timing gives */
};

/*
 * Shift an output's frame timing (its vblank timer) by delta_ns: positive
 * delays the following vblanks, negative brings them forward. Applied over
 * the next frames at most FARPOINT_PHASE_STEP_NS per frame, so the desktop
 * sees steady vblanks. The client uses this to make frames arrive just before
 * its monitor's refresh (phase locking). The pending budget is clamped to one
 * frame period.
 */
#define FARPOINT_PHASE_STEP_NS 500000
struct farpoint_phase {
	__u32 output;
	__s32 delta_ns;
};

/*
 * Preferred mode of an output, as a full modeline: becomes the first detailed
 * timing of its EDID, followed by a hotplug event. Used to give the desktop the
 * client monitor's own resolution and refresh (copy its KMS mode). The pixel
 * clock is rounded to the EDID's 10 kHz unit; refresh_mhz returns the result.
 * Limits are the EDID detailed-timing field widths; refresh 24-240 Hz.
 */
struct farpoint_mode {
	__u32 output;
	__u32 clock_khz;
	__u16 hdisplay, hsync_start, hsync_end, htotal;
	__u16 vdisplay, vsync_start, vsync_end, vtotal;
	__u32 flags;         /* DRM_MODE_FLAG_PHSYNC/NHSYNC/PVSYNC/NVSYNC */
	__u32 refresh_mhz;   /* out */
};

/*
 * Monitor identity of an output: the desktop sees the client monitor this
 * output streams to (same make, model, serial), so it applies that monitor's
 * saved arrangement and window placement. From the given EDID base block the
 * driver copies bytes 8-17 (manufacturer, product, serial, week, year), the
 * screen size and colour characteristics, and the monitor name and serial
 * text descriptors. Timings stay the driver's own (FARPOINT_IOC_SET_MODE).
 * reset=1 restores the farpoint identity. Followed by a hotplug event.
 */
struct farpoint_identity {
	__u32 output;
	__u32 reset;
	__u8 edid[128];
};

struct farpoint_frame {
	__u64 frame_id;      /* unique per device */
	__u64 seq;           /* per-output commit sequence */
	__u64 buffer_id;     /* DRM framebuffer object id (stable while the buffer lives) */
	__s64 timestamp_ns;  /* CLOCK_MONOTONIC at commit */
	__u32 output;
	__u32 mode_gen;
	__u32 fourcc;
	__u32 width;
	__u32 height;
	__u32 pitch;
	__u32 offset;
	__u32 replaced_before; /* frames replaced on this output since the last delivery */
	__u64 modifier;
	__s32 dmabuf_fd;
	__u32 flags;         /* FARPOINT_FRAME_* */
};

/*
 * The framebuffer is a dma-buf imported from another device (the compositor
 * handed farpoint a buffer of its rendering GPU). Clear: a farpoint dumb
 * buffer, which the compositor filled itself (a CPU copy, for KWin).
 */
#define FARPOINT_FRAME_IMPORTED (1u << 0)

struct farpoint_release {
	__u64 frame_id;
	__u32 superseded;
	__u32 pad;
	__u64 held_ns;
};

#define FARPOINT_IOC_INFO          _IOR('F', 0x00, struct farpoint_info)
#define FARPOINT_IOC_SET_CONNECTED _IOW('F', 0x01, struct farpoint_connect)
#define FARPOINT_IOC_GET_FRAME     _IOR('F', 0x02, struct farpoint_frame)
#define FARPOINT_IOC_RELEASE       _IOWR('F', 0x03, struct farpoint_release)
#define FARPOINT_IOC_SET_TIMING    _IOWR('F', 0x04, struct farpoint_timing)
#define FARPOINT_IOC_ADJUST_PHASE  _IOW('F', 0x05, struct farpoint_phase)
#define FARPOINT_IOC_SET_MODE      _IOWR('F', 0x06, struct farpoint_mode)
#define FARPOINT_IOC_SET_IDENTITY  _IOW('F', 0x07, struct farpoint_identity)

#endif
