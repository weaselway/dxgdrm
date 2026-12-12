/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What the parts of dxgdrm share. dxgdrm_drv.c has the overview; each other
 * file is one part: fences, GEM objects, host resources, the virtual
 * display (kms) and the presenter's ioctls.
 */
#ifndef _DXGDRM_DRV_H_
#define _DXGDRM_DRV_H_

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/timer.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_encoder.h>
#include <drm/drm_gem.h>
#include <drm/drm_plane.h>
#include <drm/drm_vblank.h>

#include "dxgdrm_drm.h"

/*
 * One output of the virtual display: a CRTC with its planes, encoder and
 * connector, and what the presenter is told about it.
 */
struct dxgdrm_output {
	unsigned int index;

	struct drm_plane primary;
	struct drm_plane cursor;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;

	/* What the presenter is told, see dxgdrm_get_frame_ioctl(). Under the
	 * device's frame_lock. */
	u64 seq;
	u64 primary_seq;
	u64 cursor_seq;
	struct drm_framebuffer *primary_fb;
	struct drm_framebuffer *cursor_fb;
	int cursor_x, cursor_y;
	int cursor_hot_x, cursor_hot_y;
	struct drm_dxgdrm_rect damage[DXGDRM_MAX_DAMAGE_RECTS];
	unsigned int num_damage;
	bool damage_full;
	/* The connector's Colorspace and EOTF of the frame, see
	 * dxgdrm_crtc_atomic_begin(). */
	u32 colorspace, eotf;

	/* Whether the connector is connected, and the one mode it offers and
	 * where it sits, see dxgdrm_set_mode_ioctl(). Under frame_lock. */
	bool connected;
	unsigned int mode_width, mode_height, mode_refresh_mhz;
	unsigned int x, y, width_mm, height_mm;
	/* From the presenter, NULL for none. */
	void *edid;
	size_t edid_size;

	/* A Colorspace or EOTF the commit in progress brings, not yet told to
	 * the presenter. Only the commit touches these. */
	bool tag_pending;
	u32 pending_colorspace, pending_eotf;

	/*
	 * Flip throttling, see dxgdrm_crtc_atomic_flush(). @flip_seq is the
	 * primary_seq of the commit in progress if it brought a new frame, 0
	 * otherwise; only the commit itself touches it. The rest is under
	 * the device's event_lock.
	 */
	u64 flip_seq;
	u64 acked_seq;
	u64 held_seq;
	struct drm_pending_vblank_event *held_event;
	struct timer_list flip_timer;
	/* Open files that have called DXGDRM_GET_FRAME for this output. */
	atomic_t presenters;

	/* See dxgdrm_crtc_handle_vblank_timeout(). */
	atomic64_t vblank_shift_ns;
	u32 vblank_period_ns;
	ktime_t vblank_anchor;
};

struct dxgdrm_device {
	struct drm_device base;

	struct dxgdrm_output outputs[DXGDRM_MAX_OUTPUTS];

	/* Guards what the presenter is told about every output. */
	struct mutex frame_lock;
	wait_queue_head_t frame_wq;
	/* A client holds DRM master, and @owned once it has committed to a
	 * primary plane, see DXGDRM_FRAME_OWNED. Under frame_lock. */
	bool master;
	bool owned;

	struct drm_property *hotplug_mode_update;
};

#define to_dxgdrm(dev) container_of(dev, struct dxgdrm_device, base)

/*
 * GEM objects.
 *
 * Either a wrapped D3D12 shared handle (@shared) or a dumb buffer (@vaddr),
 * never both.
 */
struct dxgdrm_gem {
	struct drm_gem_object base;
	struct file *shared;
	void *vaddr;
	/* For the presenter's import cache. */
	u64 id;
	/* The host adapter of @shared, from dxgdrm_shared_luid() at import. */
	u32 luid_low;
	s32 luid_high;
};

#define to_dxgdrm_gem(obj) container_of(obj, struct dxgdrm_gem, base)

#define DXGDRM_MAX_DIMENSION	8192
#define DXGDRM_MAX_REFRESH_MHZ	1000000
/* Where an output may sit in the layout: far enough for every output side by side. */
#define DXGDRM_MAX_POSITION	(DXGDRM_MAX_DIMENSION * DXGDRM_MAX_OUTPUTS)

struct drm_mode_create_dumb;

/* dxgdrm_drv.c */
extern struct workqueue_struct *dxgdrm_wq;
unsigned int dxgdrm_default_refresh_mhz(void);

/* dxgdrm_fence.c */
int dxgdrm_fence_from_eventfd(struct drm_device *dev, void *data,
			      struct drm_file *file);

/* dxgdrm_gem.c */
int dxgdrm_dumb_create(struct drm_file *file, struct drm_device *dev,
		       struct drm_mode_create_dumb *args);
int dxgdrm_prime_fd_to_handle(struct drm_device *dev,
			      struct drm_file *file_priv, int prime_fd,
			      uint32_t *handle);
int dxgdrm_dmabuf_to_shared_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file);

/* dxgdrm_host.c */
void dxgdrm_host_init(void);
void dxgdrm_host_unhook(void);
void dxgdrm_host_exit(void);
int dxgdrm_claim_host_resource_ioctl(struct drm_device *dev,
				     void *data, struct drm_file *file);
void dxgdrm_shared_luid(struct file *shared, u32 *low, s32 *high);

/* dxgdrm_kms.c */
int dxgdrm_modeset_init(struct dxgdrm_device *dxg);
void dxgdrm_flip_timeout(struct timer_list *timer);
void dxgdrm_release_flip_locked(struct dxgdrm_output *out, u64 seq);
void dxgdrm_master_set(struct drm_device *dev, struct drm_file *file,
		       bool from_open);
void dxgdrm_master_drop(struct drm_device *dev, struct drm_file *file);

/* dxgdrm_presenter.c */
int dxgdrm_open(struct drm_device *dev, struct drm_file *file);
void dxgdrm_postclose(struct drm_device *dev, struct drm_file *file);
int dxgdrm_get_frame_ioctl(struct drm_device *dev, void *data,
			   struct drm_file *file);
int dxgdrm_read_pixels_ioctl(struct drm_device *dev, void *data,
			     struct drm_file *file);
int dxgdrm_ack_frame_ioctl(struct drm_device *dev, void *data,
			   struct drm_file *file);
int dxgdrm_set_mode_ioctl(struct drm_device *dev, void *data,
			  struct drm_file *file);
int dxgdrm_shift_vblank_ioctl(struct drm_device *dev, void *data,
			      struct drm_file *file);
__poll_t dxgdrm_poll(struct file *filp, struct poll_table_struct *wait);

#endif /* _DXGDRM_DRV_H_ */
