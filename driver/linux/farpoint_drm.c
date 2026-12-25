// SPDX-License-Identifier: GPL-2.0+
/*
 * farpoint-drm: a display-only KMS device whose outputs are streamed to a
 * Farpoint client.
 *
 * Each output is an independent pipeline (primary plane -> CRTC -> virtual
 * encoder -> connector) with its own generated EDID, hotplug state and a
 * software vblank timer at the active mode's refresh rate. The device does no
 * rendering and never touches pixels: the compositor renders on a real (or
 * software) GPU, and committed framebuffers are handed to one userspace
 * consumer through /dev/farpoint-ctl as dma-bufs. See farpoint_drm_uapi.h for
 * the frame handoff contract.
 *
 * Structure follows VKMS (drivers/gpu/drm/vkms) for kernel 7.3.
 */

#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/device/faux.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_encoder.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_prime.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>
#include <drm/drm_vblank_helper.h>

/* The atomic commit state: struct drm_atomic_commit in newer kernels, struct drm_atomic_state before (Kbuild checks). */
#ifdef FP_OLD_ATOMIC_STATE
#define fp_atomic drm_atomic_state
#else
#define fp_atomic drm_atomic_commit
#endif

#include "farpoint_drm_uapi.h"

#define DRIVER_NAME  "farpoint"
#define DRIVER_DESC  "Farpoint remote display outputs"
#define DRIVER_MAJOR 0
#define DRIVER_MINOR 1

static unsigned int num_outputs = 2;
module_param(num_outputs, uint, 0444);
MODULE_PARM_DESC(num_outputs, "Number of outputs (1-4, default 2)");

static bool start_connected = true;
module_param(start_connected, bool, 0444);
MODULE_PARM_DESC(start_connected, "Report outputs as connected at load (default true)");

/*
 * Test-only: refuse dma-buf imports, so a compositor on another GPU must copy
 * its frames into farpoint dumb buffers. Used in the M1 guest, where virgl
 * buffers' contents live on the host GPU and can't be read back from the guest.
 */
static bool allow_import = true;
module_param(allow_import, bool, 0644);
MODULE_PARM_DESC(allow_import, "Accept dma-buf imports from other GPUs (default true; false is for testing)");

/* Opaque formats only: a full-screen primary plane has nothing to blend with. */
static const u32 fp_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_XBGR8888,
};

struct fp_device;

/* A detailed timing as the EDID stores it (blanking, front porch, sync width). */
struct fp_timing {
	u32 pclk_10khz;
	u16 ha, hb, va, vb, hfp, hsw, vfp, vsw;
	u8 flags;                       /* DTD byte 17 */
};

/* CEA 1080p (2200 x 1125 total) and CVT-RB 2560x1440 (2720 x 1481), digital separate sync. */
#define FP_TIMING_1080(pclk) ((struct fp_timing){ (pclk), 1920, 280, 1080, 45, 88, 44, 4, 5, 0x1e })
static const struct fp_timing fp_timing_1440 = { 24150, 2560, 160, 1440, 41, 48, 32, 3, 5, 0x1a };

/* Monitor identity copied from a client monitor's EDID (FARPOINT_IOC_SET_IDENTITY). */
struct fp_identity {
	bool set;
	u8 id[10];                      /* EDID bytes 8-17 */
	u8 size_cm[2];                  /* bytes 21-22 */
	u8 gamma;                       /* byte 23 */
	u8 chroma[10];                  /* bytes 25-34 */
	u16 wmm, hmm;                   /* image size of the first detailed timing */
	char name[14];                  /* text of the 0xFC / 0xFF descriptors, "" = none */
	char serial[14];
};

struct fp_frame {
	struct list_head node;          /* fp_device.held while delivered */
	struct drm_framebuffer *fb;     /* reference held until release */
	u64 id;
	u64 seq;
	ktime_t ts;
	ktime_t delivered_at;
	u32 output;
	u32 mode_gen;
	u32 replaced_before;
};

struct fp_output {
	struct fp_device *fp;
	unsigned int index;
	struct drm_plane plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;

	/* The fields below are protected by fp_device.lock. */
	bool connected;
	bool active;
	u32 serial;
	struct fp_timing pref;          /* preferred timing (first detailed timing of the EDID) */
	struct fp_identity ident;
	s64 phase_budget_ns;            /* vblank timer shift still to apply (fp->lock) */
	s64 phase_applied_ns;           /* total applied since enable (stats) */
	bool phase_stepping;            /* the timer interval is currently modified */
	ktime_t phase_anchor;           /* time of the last vblank tick: the phase to keep across idle */
	u32 mode_gen;
	u32 width, height, refresh_mhz;
	u64 seq;
	struct fp_frame *pending;       /* newest undelivered frame */
	struct drm_framebuffer *onscreen; /* on screen now: offered to a consumer when it attaches */
	u64 onscreen_seq;
	ktime_t onscreen_ts;
	u32 replaced_since_delivery;
	u64 commits, published, replaced, delivered, released, superseded;
};

struct fp_device {
	struct drm_device drm;
	struct faux_device *faux;
	unsigned int n;
	struct fp_output out[FARPOINT_MAX_OUTPUTS];

	spinlock_t lock;
	wait_queue_head_t wq;
	bool consumer;
	struct list_head held;
	unsigned int nheld;
	unsigned int rr;                /* round-robin start for GET_FRAME */
	atomic64_t next_id;
};

static struct fp_device *fp_dev;

static inline struct fp_output *plane_to_out(struct drm_plane *p)
{
	return container_of(p, struct fp_output, plane);
}

static inline struct fp_output *crtc_to_out(struct drm_crtc *c)
{
	return container_of(c, struct fp_output, crtc);
}

static inline struct fp_output *conn_to_out(struct drm_connector *c)
{
	return container_of(c, struct fp_output, connector);
}

static void fp_frame_free(struct fp_frame *f)
{
	if (!f)
		return;
	drm_framebuffer_put(f->fb);
	kfree(f);
}

/* ------------------------------------------------------------------ EDID */

static void fp_dtd(u8 *d, u32 pclk_10khz, u16 ha, u16 hb, u16 va, u16 vb,
		   u16 hfp, u16 hsw, u16 vfp, u16 vsw, u16 wmm, u16 hmm, u8 flags)
{
	d[0] = pclk_10khz & 0xff;
	d[1] = pclk_10khz >> 8;
	d[2] = ha & 0xff;
	d[3] = hb & 0xff;
	d[4] = ((ha >> 8) << 4) | (hb >> 8);
	d[5] = va & 0xff;
	d[6] = vb & 0xff;
	d[7] = ((va >> 8) << 4) | (vb >> 8);
	d[8] = hfp & 0xff;
	d[9] = hsw & 0xff;
	d[10] = ((vfp & 0xf) << 4) | (vsw & 0xf);
	d[11] = ((hfp >> 8) << 6) | ((hsw >> 8) << 4) | ((vfp >> 4) << 2) | (vsw >> 4);
	d[12] = wmm & 0xff;
	d[13] = hmm & 0xff;
	d[14] = ((wmm >> 8) << 4) | (hmm >> 8);
	d[17] = flags;
}

static void fp_text_descriptor(u8 *d, u8 tag, const char *text)
{
	size_t i, n = strlen(text);

	d[3] = tag;
	for (i = 0; i < 13; i++)
		d[5 + i] = i < n ? text[i] : (i == n ? '\n' : ' ');
}

/* CEA 1080p blanking: 2200 x 1125 total. */
#define FP_1080_TOTAL (2200u * 1125u)

static void fp_dtd_timing(u8 *d, const struct fp_timing *t, u16 wmm, u16 hmm)
{
	fp_dtd(d, t->pclk_10khz, t->ha, t->hb, t->va, t->vb, t->hfp, t->hsw, t->vfp, t->vsw, wmm, hmm, t->flags);
}

/*
 * EDID 1.4 base block. By default: manufacturer "FPT", a stable per-output
 * serial and the name FARPOINT-<n>. With an identity set, the client monitor's
 * manufacturer, product, serial, dates, size, colour data and name instead.
 * Timings: the preferred one (1920x1080@60.000 unless SET_TIMING/SET_MODE
 * changed it), then 2560x1440@59.951 CVT-RB, or 1920x1080@60 when the
 * preferred mode is not 1080p; standard 1280x720, 1600x900 and 1680x1050 @60.
 * Only one timing per size, so the desktop's default is the preferred mode.
 */
static void fp_build_edid(u8 *e, const struct fp_output *out, const struct fp_timing *pref,
			  const struct fp_identity *id)
{
	static const u8 header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	u16 mfg = (('F' - 64) << 10) | (('P' - 64) << 5) | ('T' - 64);
	u16 wmm = 600, hmm = 340;
	char name[14];
	int i, sum = 0;

	memset(e, 0, EDID_LENGTH);
	memcpy(e, header, sizeof(header));
	e[8] = mfg >> 8;
	e[9] = mfg & 0xff;
	e[10] = 0x01;                     /* product code 0x0F01 + index */
	e[11] = 0x0f;
	e[10] += out->index;
	e[12] = out->serial & 0xff;
	e[13] = (out->serial >> 8) & 0xff;
	e[14] = (out->serial >> 16) & 0xff;
	e[15] = out->serial >> 24;
	e[16] = 47;                       /* week */
	e[17] = 2026 - 1990;
	e[18] = 1;
	e[19] = 4;
	e[20] = 0xa5;                     /* digital, 8 bpc, DisplayPort */
	e[21] = 60;                       /* 60 x 34 cm */
	e[22] = 34;
	e[23] = 120;                      /* gamma 2.2 */
	e[24] = 0x06;                     /* RGB, preferred mode is native */
	/* sRGB-ish chromaticity */
	e[25] = 0xee; e[26] = 0x91; e[27] = 0xa3; e[28] = 0x54;
	e[29] = 0x4c; e[30] = 0x99; e[31] = 0x26; e[32] = 0x0f;
	e[33] = 0x50; e[34] = 0x54;
	if (id->set) {
		memcpy(&e[8], id->id, sizeof(id->id));
		e[21] = id->size_cm[0];
		e[22] = id->size_cm[1];
		e[23] = id->gamma;
		memcpy(&e[25], id->chroma, sizeof(id->chroma));
		if (id->wmm && id->hmm) {
			wmm = id->wmm;
			hmm = id->hmm;
		}
	}
	e[35] = 0x21; e[36] = 0x08; e[37] = 0x00; /* 640x480, 800x600, 1024x768 @60 */
	for (i = 38; i < 54; i += 2) {    /* standard timings, unused = 0x0101 */
		e[i] = 0x01;
		e[i + 1] = 0x01;
	}
	e[38] = 1280 / 8 - 31; e[39] = 0xc0;  /* 16:9 */
	e[40] = 1600 / 8 - 31; e[41] = 0xc0;  /* 16:9 */
	e[42] = 1680 / 8 - 31; e[43] = 0x00;  /* 16:10 */
	fp_dtd_timing(&e[54], pref, wmm, hmm);
	if (pref->ha == 1920 && pref->va == 1080) {
		fp_dtd_timing(&e[72], &fp_timing_1440, wmm, hmm);
	} else {
		struct fp_timing t1080 = FP_TIMING_1080(14850);

		fp_dtd_timing(&e[72], &t1080, wmm, hmm);
	}
	if (id->set && id->name[0]) {
		strscpy(name, id->name, sizeof(name));
	} else {
		snprintf(name, sizeof(name), "FARPOINT-%u", out->index + 1);
	}
	fp_text_descriptor(&e[90], 0xfc, name);
	if (id->set && id->serial[0]) {
		/* the base block has room for one more descriptor: the serial text, which identifies the monitor */
		fp_text_descriptor(&e[108], 0xff, id->serial);
	} else {
		/* range limits: 24-240 Hz vertical, 15-255 kHz horizontal, 650 MHz */
		e[108 + 3] = 0xfd;
		e[108 + 5] = 24;
		e[108 + 6] = 240;
		e[108 + 7] = 15;
		e[108 + 8] = 255;
		e[108 + 9] = 65;
		e[108 + 10] = 0x01;       /* range limits only */
		e[108 + 11] = 0x0a;
		for (i = 108 + 12; i < 126; i++)
			e[i] = 0x20;
	}
	e[126] = 0;
	for (i = 0; i < 127; i++)
		sum += e[i];
	e[127] = (256 - (sum & 0xff)) & 0xff;
}

/* ------------------------------------------------------------- connector */

static enum drm_connector_status fp_conn_detect(struct drm_connector *conn, bool force)
{
	struct fp_output *out = conn_to_out(conn);

	return READ_ONCE(out->connected) ? connector_status_connected
					 : connector_status_disconnected;
}

static int fp_conn_get_modes(struct drm_connector *conn)
{
	struct fp_output *out = conn_to_out(conn);
	const struct drm_edid *edid;
	struct fp_timing pref;
	struct fp_identity id;
	u8 raw[EDID_LENGTH];
	int count;

	spin_lock_irq(&out->fp->lock);
	pref = out->pref;
	id = out->ident;
	spin_unlock_irq(&out->fp->lock);
	fp_build_edid(raw, out, &pref, &id);
	edid = drm_edid_alloc(raw, sizeof(raw));
	drm_edid_connector_update(conn, edid);
	count = drm_edid_connector_add_modes(conn);
	drm_edid_free(edid);
	return count;
}

static const struct drm_connector_funcs fp_conn_funcs = {
	.detect = fp_conn_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
	.destroy = drm_connector_cleanup,
};

static const struct drm_connector_helper_funcs fp_conn_helper_funcs = {
	.get_modes = fp_conn_get_modes,
};

/* ----------------------------------------------------------------- plane */

static int fp_plane_atomic_check(struct drm_plane *plane, struct fp_atomic *state)
{
	struct drm_plane_state *ns = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *cs;

	if (!ns->fb || WARN_ON(!ns->crtc))
		return 0;
	cs = drm_atomic_get_crtc_state(state, ns->crtc);
	if (IS_ERR(cs))
		return PTR_ERR(cs);
	/* Full-screen, unscaled primary: what an encoder can take as-is. */
	return drm_atomic_helper_check_plane_state(ns, cs, DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING, false, true);
}

/*
 * Runs in the commit tail after drm_atomic_helper_wait_for_fences(): the
 * buffer is complete. Offer it to the consumer, replacing any frame on this
 * output that the consumer has not taken yet.
 */
static void fp_plane_atomic_update(struct drm_plane *plane, struct fp_atomic *state)
{
	struct drm_plane_state *ns = drm_atomic_get_new_plane_state(state, plane);
	struct fp_output *out = plane_to_out(plane);
	struct fp_device *fp = out->fp;
	struct fp_frame *f = NULL, *old = NULL;
	unsigned long flags;

	struct drm_framebuffer *old_onscreen;

	if (!ns->crtc || !ns->fb || !ns->visible)
		return;
	if (READ_ONCE(fp->consumer))
		f = kzalloc(sizeof(*f), GFP_KERNEL);
	drm_framebuffer_get(ns->fb);        /* reference for out->onscreen */

	spin_lock_irqsave(&fp->lock, flags);
	out->seq++;
	out->commits++;
	old_onscreen = out->onscreen;
	out->onscreen = ns->fb;
	out->onscreen_seq = out->seq;
	out->onscreen_ts = ktime_get();
	if (f && fp->consumer) {
		f->fb = ns->fb;
		drm_framebuffer_get(f->fb);
		f->id = atomic64_inc_return(&fp->next_id);
		f->seq = out->seq;
		f->ts = ktime_get();
		f->output = out->index;
		f->mode_gen = out->mode_gen;
		old = out->pending;
		if (old) {
			out->replaced++;
			out->replaced_since_delivery++;
		}
		out->pending = f;
		out->published++;
		f = NULL;
	}
	spin_unlock_irqrestore(&fp->lock, flags);

	kfree(f);                 /* consumer went away between the checks */
	fp_frame_free(old);
	if (old_onscreen)
		drm_framebuffer_put(old_onscreen);
	wake_up_interruptible(&fp->wq);
}

static const struct drm_plane_helper_funcs fp_plane_helper_funcs = {
	.prepare_fb = drm_gem_plane_helper_prepare_fb,  /* implicit fences */
	.atomic_check = fp_plane_atomic_check,
	.atomic_update = fp_plane_atomic_update,
};

static const struct drm_plane_funcs fp_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)   /* the reset hooks became atomic_create_state */
	.atomic_create_state = drm_atomic_helper_plane_create_state,
#else
	.reset = drm_atomic_helper_plane_reset,
#endif
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
	.destroy = drm_plane_cleanup,
};

/* ------------------------------------------------------------------ CRTC */

static void fp_drop_onscreen(struct fp_output *out)
{
	struct drm_framebuffer *fb;
	unsigned long flags;

	spin_lock_irqsave(&out->fp->lock, flags);
	fb = out->onscreen;
	out->onscreen = NULL;
	spin_unlock_irqrestore(&out->fp->lock, flags);
	if (fb)
		drm_framebuffer_put(fb);
}

static void fp_drop_pending(struct fp_output *out)
{
	struct fp_frame *old;
	unsigned long flags;

	spin_lock_irqsave(&out->fp->lock, flags);
	old = out->pending;
	out->pending = NULL;
	spin_unlock_irqrestore(&out->fp->lock, flags);
	fp_frame_free(old);
}

static void fp_crtc_atomic_enable(struct drm_crtc *crtc, struct fp_atomic *state)
{
	struct fp_output *out = crtc_to_out(crtc);
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	unsigned long flags;

	fp_drop_pending(out);   /* frames of the old mode are no longer valid */
	spin_lock_irqsave(&out->fp->lock, flags);
	out->mode_gen++;
	out->active = true;
	out->width = mode->hdisplay;
	out->height = mode->vdisplay;
	out->refresh_mhz = mode->htotal && mode->vtotal ?
		div_u64((u64)mode->clock * 1000000ULL, (u64)mode->htotal * mode->vtotal) : 0;
	spin_unlock_irqrestore(&out->fp->lock, flags);
	drm_crtc_vblank_atomic_enable(crtc, state);
}

static void fp_crtc_atomic_disable(struct drm_crtc *crtc, struct fp_atomic *state)
{
	struct fp_output *out = crtc_to_out(crtc);
	unsigned long flags;

	drm_crtc_vblank_atomic_disable(crtc, state);
	fp_drop_pending(out);
	fp_drop_onscreen(out);
	spin_lock_irqsave(&out->fp->lock, flags);
	out->active = false;
	out->mode_gen++;
	spin_unlock_irqrestore(&out->fp->lock, flags);
}

static void fp_crtc_atomic_flush(struct drm_crtc *crtc, struct fp_atomic *state)
{
	struct drm_pending_vblank_event *event = crtc->state->event;

	if (!event)
		return;
	crtc->state->event = NULL;
	spin_lock_irq(&crtc->dev->event_lock);
	if (drm_crtc_vblank_get(crtc) != 0)
		drm_crtc_send_vblank_event(crtc, event);
	else
		drm_crtc_arm_vblank_event(crtc, event);
	spin_unlock_irq(&crtc->dev->event_lock);
}

/*
 * Phase locking: each tick moves up to FARPOINT_PHASE_STEP_NS of the pending
 * budget into the timer's next interval, then restores the nominal period.
 */
static bool fp_crtc_handle_vblank_timeout(struct drm_crtc *crtc)
{
	struct fp_output *out = crtc_to_out(crtc);
	struct drm_vblank_crtc *vb = drm_crtc_vblank_crtc(crtc);
	struct drm_vblank_crtc_timer *vt = &vb->vblank_timer;
	unsigned long flags;
	s64 step = 0;

	drm_crtc_handle_vblank(crtc);

	spin_lock_irqsave(&out->fp->lock, flags);
	out->phase_anchor = ktime_get();
	if (out->phase_budget_ns) {
		step = clamp_t(s64, out->phase_budget_ns, -FARPOINT_PHASE_STEP_NS, FARPOINT_PHASE_STEP_NS);
		out->phase_budget_ns -= step;
		out->phase_applied_ns += step;
	}
	spin_unlock_irqrestore(&out->fp->lock, flags);

	if (step || out->phase_stepping) {   /* touch the timer only while slewing, then restore */
		spin_lock_irqsave(&vt->interval_lock, flags);
		vt->interval = ns_to_ktime((s64)vb->framedur_ns + step);
		spin_unlock_irqrestore(&vt->interval_lock, flags);
		out->phase_stepping = step != 0;
	}
	return true;
}

/*
 * DRM switches the vblank timer off when nobody waits for vblanks (an idle
 * desktop) and the helper restarts it one period from "now", i.e. at a random
 * phase. Restart it on the previous grid instead, so the client's phase lock
 * survives idle periods.
 */
static int fp_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct fp_output *out = crtc_to_out(crtc);
	struct drm_vblank_crtc *vb = drm_crtc_vblank_crtc(crtc);
	ktime_t anchor, now;
	s64 period, since, wait;
	unsigned long flags;
	int ret;

	ret = drm_crtc_vblank_helper_enable_vblank_timer(crtc);
	if (ret)
		return ret;
	spin_lock_irqsave(&out->fp->lock, flags);
	anchor = out->phase_anchor;
	spin_unlock_irqrestore(&out->fp->lock, flags);
	period = vb->framedur_ns;
	if (!anchor || period <= 0)
		return 0;
	now = ktime_get();
	since = ktime_to_ns(ktime_sub(now, anchor));
	if (since < 0)
		return 0;
	wait = period - (since % period);   /* next point on the old grid */
	hrtimer_start(&vb->vblank_timer.timer, ns_to_ktime(wait), HRTIMER_MODE_REL);
	return 0;
}

static const struct drm_crtc_helper_funcs fp_crtc_helper_funcs = {
	.atomic_flush = fp_crtc_atomic_flush,
	.atomic_enable = fp_crtc_atomic_enable,
	.atomic_disable = fp_crtc_atomic_disable,
	.handle_vblank_timeout = fp_crtc_handle_vblank_timeout,
};

static const struct drm_crtc_funcs fp_crtc_funcs = {
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 4, 0)
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
#else
	.reset = drm_atomic_helper_crtc_reset,
#endif
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.destroy = drm_crtc_cleanup,
	.enable_vblank = fp_crtc_enable_vblank,
	.disable_vblank = drm_crtc_vblank_helper_disable_vblank_timer,
	.get_vblank_timestamp = drm_crtc_vblank_helper_get_vblank_timestamp_from_timer,
};

static const struct drm_encoder_funcs fp_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

/* ------------------------------------------------------------ mode config */

static void fp_atomic_commit_tail(struct fp_atomic *old_state)
{
	struct drm_device *dev = old_state->dev;

	drm_atomic_helper_commit_modeset_disables(dev, old_state);
	drm_atomic_helper_commit_planes(dev, old_state, 0);
	drm_atomic_helper_commit_modeset_enables(dev, old_state);
	drm_atomic_helper_fake_vblank(old_state);
	drm_atomic_helper_commit_hw_done(old_state);
	drm_atomic_helper_wait_for_flip_done(dev, old_state);
	drm_atomic_helper_cleanup_planes(dev, old_state);
}

static const struct drm_mode_config_funcs fp_mode_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const struct drm_mode_config_helper_funcs fp_mode_helpers = {
	.atomic_commit_tail = fp_atomic_commit_tail,
};

DEFINE_DRM_GEM_FOPS(fp_drm_fops);

static struct drm_gem_object *fp_gem_prime_import(struct drm_device *dev, struct dma_buf *buf)
{
	if (!READ_ONCE(allow_import) && !drm_gem_is_prime_exported_dma_buf(dev, buf))
		return ERR_PTR(-EOPNOTSUPP);
	return drm_gem_shmem_prime_import_no_map(dev, buf);
}

static const struct drm_driver fp_driver = {
	.driver_features = DRIVER_MODESET | DRIVER_ATOMIC | DRIVER_GEM,
	.fops = &fp_drm_fops,
	.gem_prime_import = fp_gem_prime_import,
	.dumb_create = drm_gem_shmem_dumb_create,
	.name = DRIVER_NAME,
	.desc = DRIVER_DESC,
	.major = DRIVER_MAJOR,
	.minor = DRIVER_MINOR,
};

static int fp_output_init(struct fp_device *fp, unsigned int i)
{
	struct fp_output *out = &fp->out[i];
	struct drm_device *dev = &fp->drm;
	int ret;

	out->fp = fp;
	out->index = i;
	out->connected = start_connected;
	out->serial = 0xfa000000u | (i + 1);
	out->pref = FP_TIMING_1080(14850);   /* 148.5 MHz: 60.000 Hz */

	ret = drm_universal_plane_init(dev, &out->plane, BIT(i), &fp_plane_funcs,
				       fp_formats, ARRAY_SIZE(fp_formats), NULL,
				       DRM_PLANE_TYPE_PRIMARY, "farpoint-primary-%u", i + 1);
	if (ret)
		return ret;
	drm_plane_helper_add(&out->plane, &fp_plane_helper_funcs);

	ret = drm_crtc_init_with_planes(dev, &out->crtc, &out->plane, NULL, &fp_crtc_funcs,
					"farpoint-crtc-%u", i + 1);
	if (ret)
		return ret;
	drm_crtc_helper_add(&out->crtc, &fp_crtc_helper_funcs);

	ret = drm_encoder_init(dev, &out->encoder, &fp_encoder_funcs, DRM_MODE_ENCODER_VIRTUAL,
			       "farpoint-encoder-%u", i + 1);
	if (ret)
		return ret;
	out->encoder.possible_crtcs = drm_crtc_mask(&out->crtc);

	ret = drm_connector_init(dev, &out->connector, &fp_conn_funcs, DRM_MODE_CONNECTOR_VIRTUAL);
	if (ret)
		return ret;
	drm_connector_helper_add(&out->connector, &fp_conn_helper_funcs);
	/*
	 * VIRTUAL connectors get no EDID property by default, but compositors
	 * read it for monitor identity (make/model/serial) and remembered
	 * layouts, and drm_edid_connector_update() fails without it.
	 */
	drm_connector_attach_edid_property(&out->connector);
	out->connector.polled = DRM_CONNECTOR_POLL_HPD;
	return drm_connector_attach_encoder(&out->connector, &out->encoder);
}

/* ----------------------------------------------------- control interface */

static int fp_ctl_open(struct inode *inode, struct file *file)
{
	struct fp_device *fp = fp_dev;
	struct fp_frame *pre[FARPOINT_MAX_OUTPUTS] = {};
	unsigned int i;
	int ret = 0;

	for (i = 0; i < fp->n; i++)
		pre[i] = kzalloc(sizeof(*pre[i]), GFP_KERNEL);
	spin_lock_irq(&fp->lock);
	if (fp->consumer) {
		ret = -EBUSY;          /* one consumer at a time */
	} else {
		fp->consumer = true;
		/*
		 * Offer what is on screen now, so a consumer attaching to a static
		 * desktop has a first frame without waiting for the next commit.
		 */
		for (i = 0; i < fp->n; i++) {
			struct fp_output *out = &fp->out[i];

			if (!pre[i] || !out->onscreen || !out->active || out->pending)
				continue;
			pre[i]->fb = out->onscreen;
			drm_framebuffer_get(pre[i]->fb);
			pre[i]->id = atomic64_inc_return(&fp->next_id);
			pre[i]->seq = out->onscreen_seq;
			pre[i]->ts = out->onscreen_ts;
			pre[i]->output = out->index;
			pre[i]->mode_gen = out->mode_gen;
			out->pending = pre[i];
			out->published++;
			pre[i] = NULL;
		}
	}
	spin_unlock_irq(&fp->lock);
	for (i = 0; i < fp->n; i++)
		kfree(pre[i]);
	if (!ret) {
		file->private_data = fp;
		wake_up_interruptible(&fp->wq);
	}
	return ret;
}

static int fp_ctl_release(struct inode *inode, struct file *file)
{
	struct fp_device *fp = file->private_data;
	struct fp_frame *f, *tmp;
	LIST_HEAD(drop);
	unsigned int i;

	spin_lock_irq(&fp->lock);
	fp->consumer = false;
	for (i = 0; i < fp->n; i++) {
		if (fp->out[i].pending)
			list_add(&fp->out[i].pending->node, &drop);
		fp->out[i].pending = NULL;
	}
	list_splice_init(&fp->held, &drop);
	fp->nheld = 0;
	spin_unlock_irq(&fp->lock);

	list_for_each_entry_safe(f, tmp, &drop, node) {
		list_del(&f->node);
		fp_frame_free(f);
	}
	return 0;
}

static __poll_t fp_ctl_poll(struct file *file, poll_table *wait)
{
	struct fp_device *fp = file->private_data;
	__poll_t mask = 0;
	unsigned int i;

	poll_wait(file, &fp->wq, wait);
	spin_lock_irq(&fp->lock);
	for (i = 0; i < fp->n; i++)
		if (fp->out[i].pending)
			mask |= EPOLLIN | EPOLLRDNORM;
	spin_unlock_irq(&fp->lock);
	return mask;
}

static long fp_ioc_info(struct fp_device *fp, void __user *arg)
{
	struct farpoint_info *info;
	unsigned int i;
	long ret = 0;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;
	spin_lock_irq(&fp->lock);
	info->version = FARPOINT_CTL_VERSION;
	info->num_outputs = fp->n;
	info->consumer_attached = fp->consumer;
	info->held = fp->nheld;
	for (i = 0; i < fp->n; i++) {
		struct fp_output *o = &fp->out[i];
		struct farpoint_output_info *oi = &info->outputs[i];

		oi->index = i;
		oi->connected = o->connected;
		oi->active = o->active;
		oi->width = o->width;
		oi->height = o->height;
		oi->refresh_mhz = o->refresh_mhz;
		oi->mode_gen = o->mode_gen;
		oi->edid_serial = o->ident.set ? (o->ident.id[4] | o->ident.id[5] << 8 | o->ident.id[6] << 16 |
						  (u32)o->ident.id[7] << 24)
					       : o->serial;
		oi->commits = o->commits;
		oi->published = o->published;
		oi->replaced = o->replaced;
		oi->delivered = o->delivered;
		oi->released = o->released;
		oi->superseded = o->superseded;
	}
	spin_unlock_irq(&fp->lock);
	if (copy_to_user(arg, info, sizeof(*info)))
		ret = -EFAULT;
	kfree(info);
	return ret;
}

static long fp_ioc_set_connected(struct fp_device *fp, void __user *arg)
{
	struct farpoint_connect c;
	bool changed;

	if (copy_from_user(&c, arg, sizeof(c)))
		return -EFAULT;
	if (c.output >= fp->n)
		return -EINVAL;
	spin_lock_irq(&fp->lock);
	changed = fp->out[c.output].connected != !!c.connected;
	fp->out[c.output].connected = !!c.connected;
	spin_unlock_irq(&fp->lock);
	/*
	 * Re-run detection of this connector now so its cached status changes
	 * for everyone (only the DRM master may force a probe), then emit a
	 * connector hotplug uevent (HOTPLUG=1 CONNECTOR=<id>) if it changed.
	 */
	if (changed)
		drm_connector_helper_hpd_irq_event(&fp->out[c.output].connector);
	return 0;
}

/*
 * The dma-buf for a frame's buffer. The same buffer always comes back as the
 * same dma-buf while the compositor holds it, so the consumer can keep its
 * import (and the GPU mapping of it) instead of rebuilding it every frame.
 * Like drm_gem_prime_handle_to_fd(): the export is cached in obj->dma_buf only
 * while the object has handles, because the core drops that cache when the
 * last handle goes (drm_gem_object_exported_dma_buf_free()).
 */
static struct dma_buf *fp_export(struct drm_framebuffer *fb)
{
	struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);
	struct drm_device *dev;
	struct dma_buf *buf;

	if (!obj)
		return ERR_PTR(-ENOENT);
	if (drm_gem_is_imported(obj) && obj->dma_buf) {
		/* Imported from the rendering GPU: hand back the original buffer. */
		get_dma_buf(obj->dma_buf);
		return obj->dma_buf;
	}
	dev = obj->dev;
	mutex_lock(&dev->object_name_lock);
	if (obj->dma_buf) {
		buf = obj->dma_buf;
		get_dma_buf(buf);
	} else if (obj->handle_count) {
		buf = drm_gem_prime_export(obj, O_RDWR);
		if (!IS_ERR(buf)) {
			obj->dma_buf = buf;
			get_dma_buf(buf);   /* the cache's reference */
		}
	} else {
		buf = drm_gem_prime_export(obj, O_RDWR);   /* no handles left: not cacheable */
	}
	mutex_unlock(&dev->object_name_lock);
	return buf;
}

static long fp_ioc_get_frame(struct fp_device *fp, void __user *arg)
{
	struct farpoint_frame uf = {};
	struct fp_frame *f = NULL;
	struct dma_buf *buf;
	unsigned int i, k;
	int fd;

	spin_lock_irq(&fp->lock);
	if (fp->nheld >= FARPOINT_MAX_HELD) {
		spin_unlock_irq(&fp->lock);
		return -ENOSPC;        /* release frames first */
	}
	for (k = 0; k < fp->n; k++) {
		i = (fp->rr + k) % fp->n;
		if (fp->out[i].pending) {
			f = fp->out[i].pending;
			fp->out[i].pending = NULL;
			f->replaced_before = fp->out[i].replaced_since_delivery;
			fp->out[i].replaced_since_delivery = 0;
			fp->out[i].delivered++;
			fp->rr = i + 1;
			f->delivered_at = ktime_get();
			list_add_tail(&f->node, &fp->held);
			fp->nheld++;
			break;
		}
	}
	spin_unlock_irq(&fp->lock);
	if (!f)
		return -EAGAIN;

	buf = fp_export(f->fb);
	if (IS_ERR(buf)) {
		fd = PTR_ERR(buf);
		goto fail_unhold;
	}
	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buf);
		goto fail_unhold;
	}
	uf.frame_id = f->id;
	uf.seq = f->seq;
	uf.buffer_id = f->fb->base.id;
	uf.timestamp_ns = ktime_to_ns(f->ts);
	uf.output = f->output;
	uf.mode_gen = f->mode_gen;
	uf.fourcc = f->fb->format->format;
	uf.width = f->fb->width;
	uf.height = f->fb->height;
	uf.pitch = f->fb->pitches[0];
	uf.offset = f->fb->offsets[0];
	uf.modifier = f->fb->modifier;
	uf.replaced_before = f->replaced_before;
	uf.dmabuf_fd = fd;
	if (drm_gem_fb_get_obj(f->fb, 0) && drm_gem_is_imported(drm_gem_fb_get_obj(f->fb, 0)))
		uf.flags |= FARPOINT_FRAME_IMPORTED;
	if (copy_to_user(arg, &uf, sizeof(uf))) {
		put_unused_fd(fd);
		dma_buf_put(buf);
		fd = -EFAULT;
		goto fail_unhold;
	}
	fd_install(fd, buf->file);
	return 0;

fail_unhold:
	spin_lock_irq(&fp->lock);
	list_del(&f->node);
	fp->nheld--;
	spin_unlock_irq(&fp->lock);
	fp_frame_free(f);
	return fd;
}

static long fp_ioc_release(struct fp_device *fp, void __user *arg)
{
	struct farpoint_release r;
	struct fp_frame *f = NULL, *it;

	if (copy_from_user(&r, arg, sizeof(r)))
		return -EFAULT;
	spin_lock_irq(&fp->lock);
	list_for_each_entry(it, &fp->held, node) {
		if (it->id == r.frame_id) {
			f = it;
			break;
		}
	}
	if (f) {
		struct fp_output *o = &fp->out[f->output];

		list_del(&f->node);
		fp->nheld--;
		o->released++;
		r.superseded = o->seq > f->seq;
		if (r.superseded)
			o->superseded++;
		r.held_ns = ktime_to_ns(ktime_sub(ktime_get(), f->delivered_at));
	}
	spin_unlock_irq(&fp->lock);
	if (!f)
		return -ENOENT;
	fp_frame_free(f);
	return copy_to_user(arg, &r, sizeof(r)) ? -EFAULT : 0;
}

static int fp_ioc_set_timing(struct fp_device *fp, void __user *uarg)
{
	struct farpoint_timing t;
	struct fp_output *out;
	u32 pclk;

	if (copy_from_user(&t, uarg, sizeof(t)))
		return -EFAULT;
	if (t.output >= fp->n || t.width != 1920 || t.height != 1080 ||
	    t.refresh_mhz < 24000 || t.refresh_mhz > 75000)
		return -EINVAL;
	out = &fp->out[t.output];
	/* pixel clock in 10 kHz units = refresh * total / 10^4, refresh in mHz */
	pclk = (u32)DIV_ROUND_CLOSEST_ULL((u64)t.refresh_mhz * FP_1080_TOTAL, 10000000ULL);
	spin_lock_irq(&fp->lock);
	out->pref = FP_TIMING_1080(pclk);
	spin_unlock_irq(&fp->lock);
	t.refresh_mhz = (u32)DIV_ROUND_CLOSEST_ULL((u64)pclk * 10000000ULL, FP_1080_TOTAL);
	drm_dbg_kms(&fp->drm, "output %u preferred 1920x1080 pclk %u0 kHz = %u mHz\n", t.output, pclk,
		    t.refresh_mhz);
	drm_kms_helper_connector_hotplug_event(&out->connector);   /* desktop re-reads the modes */
	return copy_to_user(uarg, &t, sizeof(t)) ? -EFAULT : 0;
}

static int fp_ioc_adjust_phase(struct fp_device *fp, void __user *uarg)
{
	struct farpoint_phase ph;
	struct fp_output *out;
	struct drm_vblank_crtc *vb;
	s64 period;

	if (copy_from_user(&ph, uarg, sizeof(ph)))
		return -EFAULT;
	if (ph.output >= fp->n)
		return -EINVAL;
	out = &fp->out[ph.output];
	vb = drm_crtc_vblank_crtc(&out->crtc);
	period = vb->framedur_ns ? vb->framedur_ns : 16666667;
	spin_lock_irq(&fp->lock);
	out->phase_budget_ns = clamp_t(s64, out->phase_budget_ns + ph.delta_ns, -period, period);
	spin_unlock_irq(&fp->lock);
	return 0;
}

static int fp_ioc_set_mode(struct fp_device *fp, void __user *uarg)
{
	struct farpoint_mode m;
	struct fp_timing t;
	u64 total;
	u32 pclk;

	if (copy_from_user(&m, uarg, sizeof(m)))
		return -EFAULT;
	if (m.output >= fp->n || m.hdisplay < 320 || m.vdisplay < 200 ||
	    m.hsync_start < m.hdisplay || m.hsync_end < m.hsync_start || m.htotal <= m.hsync_end ||
	    m.vsync_start < m.vdisplay || m.vsync_end < m.vsync_start || m.vtotal <= m.vsync_end ||
	    (m.flags & DRM_MODE_FLAG_INTERLACE))
		return -EINVAL;
	pclk = DIV_ROUND_CLOSEST(m.clock_khz, 10);
	t = (struct fp_timing){
		.pclk_10khz = pclk,
		.ha = m.hdisplay, .hb = m.htotal - m.hdisplay,
		.va = m.vdisplay, .vb = m.vtotal - m.vdisplay,
		.hfp = m.hsync_start - m.hdisplay, .hsw = m.hsync_end - m.hsync_start,
		.vfp = m.vsync_start - m.vdisplay, .vsw = m.vsync_end - m.vsync_start,
		.flags = 0x18 | ((m.flags & DRM_MODE_FLAG_PVSYNC) ? 0x04 : 0) |
			 ((m.flags & DRM_MODE_FLAG_PHSYNC) ? 0x02 : 0),
	};
	/* EDID detailed-timing field widths */
	if (pclk == 0 || pclk > 0xffff || t.ha > 4095 || t.hb > 4095 || t.va > 4095 || t.vb > 4095 ||
	    t.hfp > 1023 || t.hsw > 1023 || t.vfp > 63 || t.vsw > 63)
		return -EINVAL;
	total = (u64)m.htotal * m.vtotal;
	m.refresh_mhz = (u32)DIV_ROUND_CLOSEST_ULL((u64)pclk * 10000000ULL, total);
	if (m.refresh_mhz < 24000 || m.refresh_mhz > 240000)
		return -EINVAL;
	spin_lock_irq(&fp->lock);
	fp->out[m.output].pref = t;
	spin_unlock_irq(&fp->lock);
	drm_dbg_kms(&fp->drm, "output %u preferred %ux%u pclk %u0 kHz = %u mHz\n", m.output, m.hdisplay,
		    m.vdisplay, pclk, m.refresh_mhz);
	drm_kms_helper_connector_hotplug_event(&fp->out[m.output].connector);
	return copy_to_user(uarg, &m, sizeof(m)) ? -EFAULT : 0;
}

/* Text of a display descriptor (tag 0xFC name, 0xFF serial), trailing newline/spaces removed. */
static void fp_edid_text(const u8 *e, u8 tag, char *out, size_t len)
{
	int d, k, n;

	out[0] = 0;
	for (d = 54; d <= 108; d += 18) {
		if (e[d] || e[d + 1] || e[d + 3] != tag)
			continue;
		for (n = 0, k = 5; k < 18 && e[d + k] != '\n' && n + 1 < len; k++) {
			if (e[d + k] < 0x20 || e[d + k] > 0x7e)
				break;
			out[n++] = e[d + k];
		}
		while (n > 0 && out[n - 1] == ' ')
			n--;
		out[n] = 0;
		return;
	}
}

static int fp_ioc_set_identity(struct fp_device *fp, void __user *uarg)
{
	static const u8 header[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	struct farpoint_identity *ui;
	struct fp_identity id = {};
	const u8 *e;
	int ret = 0;

	ui = memdup_user(uarg, sizeof(*ui));
	if (IS_ERR(ui))
		return PTR_ERR(ui);
	e = ui->edid;
	if (ui->output >= fp->n) {
		ret = -EINVAL;
		goto out;
	}
	if (!ui->reset) {
		if (memcmp(e, header, sizeof(header))) {
			ret = -EINVAL;
			goto out;
		}
		id.set = true;
		memcpy(id.id, &e[8], sizeof(id.id));
		id.size_cm[0] = e[21];
		id.size_cm[1] = e[22];
		id.gamma = e[23];
		memcpy(id.chroma, &e[25], sizeof(id.chroma));
		if (e[54] || e[55]) {     /* first detailed timing: image size in mm */
			id.wmm = e[66] | (e[68] >> 4) << 8;
			id.hmm = e[67] | (e[68] & 0xf) << 8;
		}
		fp_edid_text(e, 0xfc, id.name, sizeof(id.name));
		fp_edid_text(e, 0xff, id.serial, sizeof(id.serial));
	}
	spin_lock_irq(&fp->lock);
	fp->out[ui->output].ident = id;
	spin_unlock_irq(&fp->lock);
	drm_dbg_kms(&fp->drm, "output %u identity %s\n", ui->output, id.set ? id.name : "farpoint");
	drm_kms_helper_connector_hotplug_event(&fp->out[ui->output].connector);
out:
	kfree(ui);
	return ret;
}

static long fp_ctl_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct fp_device *fp = file->private_data;
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case FARPOINT_IOC_INFO:
		return fp_ioc_info(fp, uarg);
	case FARPOINT_IOC_SET_CONNECTED:
		return fp_ioc_set_connected(fp, uarg);
	case FARPOINT_IOC_GET_FRAME:
		return fp_ioc_get_frame(fp, uarg);
	case FARPOINT_IOC_RELEASE:
		return fp_ioc_release(fp, uarg);
	case FARPOINT_IOC_SET_TIMING:
		return fp_ioc_set_timing(fp, uarg);
	case FARPOINT_IOC_ADJUST_PHASE:
		return fp_ioc_adjust_phase(fp, uarg);
	case FARPOINT_IOC_SET_MODE:
		return fp_ioc_set_mode(fp, uarg);
	case FARPOINT_IOC_SET_IDENTITY:
		return fp_ioc_set_identity(fp, uarg);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations fp_ctl_fops = {
	.owner = THIS_MODULE,
	.open = fp_ctl_open,
	.release = fp_ctl_release,
	.poll = fp_ctl_poll,
	.unlocked_ioctl = fp_ctl_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice fp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "farpoint-ctl",
	.fops = &fp_ctl_fops,
	.mode = 0600,
};

/* ---------------------------------------------------------------- module */

static int __init fp_init(void)
{
	struct faux_device *faux;
	struct fp_device *fp;
	unsigned int i;
	int ret;

	if (num_outputs < 1 || num_outputs > FARPOINT_MAX_OUTPUTS)
		return -EINVAL;
	faux = faux_device_create(DRIVER_NAME, NULL, NULL);
	if (!faux)
		return -ENODEV;
	if (!devres_open_group(&faux->dev, NULL, GFP_KERNEL)) {
		ret = -ENOMEM;
		goto out_faux;
	}
	fp = devm_drm_dev_alloc(&faux->dev, &fp_driver, struct fp_device, drm);
	if (IS_ERR(fp)) {
		ret = PTR_ERR(fp);
		goto out_devres;
	}
	fp->faux = faux;
	fp->n = num_outputs;
	spin_lock_init(&fp->lock);
	init_waitqueue_head(&fp->wq);
	INIT_LIST_HEAD(&fp->held);
	atomic64_set(&fp->next_id, 0);

	ret = dma_coerce_mask_and_coherent(fp->drm.dev, DMA_BIT_MASK(64));
	if (ret)
		goto out_devres;
	ret = drmm_mode_config_init(&fp->drm);
	if (ret)
		goto out_devres;
	fp->drm.mode_config.funcs = &fp_mode_funcs;
	fp->drm.mode_config.helper_private = &fp_mode_helpers;
	fp->drm.mode_config.min_width = 640;
	fp->drm.mode_config.min_height = 480;
	fp->drm.mode_config.max_width = 8192;
	fp->drm.mode_config.max_height = 8192;
	fp->drm.mode_config.preferred_depth = 24;

	ret = drm_vblank_init(&fp->drm, fp->n);
	if (ret)
		goto out_devres;
	for (i = 0; i < fp->n; i++) {
		ret = fp_output_init(fp, i);
		if (ret)
			goto out_devres;
	}
	drm_mode_config_reset(&fp->drm);
	drmm_kms_helper_poll_init(&fp->drm);   /* HPD-only: enables drm_helper_hpd_irq_event() */

	fp_dev = fp;
	ret = drm_dev_register(&fp->drm, 0);
	if (ret)
		goto out_devres;
	ret = misc_register(&fp_misc);
	if (ret)
		goto out_unregister;
	drm_info(&fp->drm, "%u outputs, control at /dev/%s\n", fp->n, fp_misc.name);
	return 0;

out_unregister:
	drm_dev_unregister(&fp->drm);
out_devres:
	fp_dev = NULL;
	devres_release_group(&faux->dev, NULL);
out_faux:
	faux_device_destroy(faux);
	return ret;
}

static void __exit fp_exit(void)
{
	struct fp_device *fp = fp_dev;
	struct faux_device *faux = fp->faux;
	unsigned int i;

	misc_deregister(&fp_misc);   /* no consumer can remain after this */
	drm_dev_unregister(&fp->drm);
	drm_atomic_helper_shutdown(&fp->drm);
	for (i = 0; i < fp->n; i++) {
		fp_drop_pending(&fp->out[i]);
		fp_drop_onscreen(&fp->out[i]);
	}
	fp_dev = NULL;
	devres_release_group(&faux->dev, NULL);
	faux_device_destroy(faux);
}

module_init(fp_init);
module_exit(fp_exit);

MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
