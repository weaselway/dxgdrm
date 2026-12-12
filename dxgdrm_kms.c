// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/timer.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_edid.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>
#include <drm/drm_vblank_helper.h>

#include "dxgdrm_drv.h"

/*
 * Virtual display.
 *
 * DXGDRM_MAX_OUTPUTS outputs, one per screen of the client. Nothing is scanned
 * out. A commit records which framebuffer each plane shows and what was
 * damaged, bumps the output's sequence number and wakes the presenter. Each
 * output's vblank is an hrtimer at its mode's refresh rate, which the
 * presenter sets to that of the client's monitor, and moves in time with
 * DXGDRM_SHIFT_VBLANK. Every flip completes on a vblank, so the compositor
 * sees presentation times on a regular grid; a flip that brings a new frame
 * also waits for the presenter to take that frame (DXGDRM_ACK_FRAME), which
 * holds the compositor to the rate the frames can be read back at.
 *
 * The set of outputs is fixed at probe time; a client's monitor coming or
 * going is a connector being connected or disconnected (DXGDRM_SET_MODE).
 */

static unsigned int flip_timeout_ms = 100;
module_param(flip_timeout_ms, uint, 0644);
MODULE_PARM_DESC(flip_timeout_ms,
		 "Complete a page flip after this many ms if the presenter has not acknowledged the frame (0 = do not wait for it)");

#define DXGDRM_CURSOR_SIZE	256

static const u32 dxgdrm_primary_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	/* The 10-bit formats Mesa's d3d12 driver can allocate (DXGI R10G10B10A2) */
	DRM_FORMAT_XBGR2101010,
	DRM_FORMAT_ABGR2101010,
};

static const u32 dxgdrm_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

#define crtc_to_output(c) container_of(c, struct dxgdrm_output, crtc)
#define connector_to_output(c) container_of(c, struct dxgdrm_output, connector)

/* Something every output's presenter has to hear of. With frame_lock held;
 * the caller wakes frame_wq. */
static void dxgdrm_bump_all_locked(struct dxgdrm_device *dxg)
{
	unsigned int i;

	for (i = 0; i < DXGDRM_MAX_OUTPUTS; i++)
		dxg->outputs[i].seq++;
}

static int dxgdrm_plane_atomic_check(struct drm_plane *plane,
				     struct drm_atomic_state *state)
{
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	bool is_cursor = plane->type == DRM_PLANE_TYPE_CURSOR;
	struct drm_crtc_state *crtc_state;

	if (!new_state->crtc)
		return 0;

	crtc_state = drm_atomic_get_new_crtc_state(state, new_state->crtc);
	return drm_atomic_helper_check_plane_state(new_state, crtc_state,
						   DRM_PLANE_NO_SCALING,
						   DRM_PLANE_NO_SCALING,
						   is_cursor, true);
}

static void dxgdrm_add_damage(struct dxgdrm_output *out,
			      const struct drm_rect *clip)
{
	struct drm_dxgdrm_rect *rect;

	if (out->damage_full)
		return;

	if (out->num_damage == DXGDRM_MAX_DAMAGE_RECTS) {
		out->damage_full = true;
		return;
	}

	rect = &out->damage[out->num_damage++];
	rect->x1 = clip->x1;
	rect->y1 = clip->y1;
	rect->x2 = clip->x2;
	rect->y2 = clip->y2;
}

/* Hand a Colorspace or EOTF the commit brought to the presenter, as a frame
 * that needs to be read in full. With frame_lock held. */
static void dxgdrm_apply_tag_locked(struct dxgdrm_output *out)
{
	if (!out->tag_pending)
		return;
	out->tag_pending = false;
	out->colorspace = out->pending_colorspace;
	out->eotf = out->pending_eotf;
	out->damage_full = true;
}

static void dxgdrm_primary_atomic_update(struct drm_plane *plane,
					 struct drm_atomic_state *state)
{
	struct dxgdrm_device *dxg = to_dxgdrm(plane->dev);
	struct dxgdrm_output *out =
		container_of(plane, struct dxgdrm_output, primary);
	struct drm_plane_state *old_state =
		drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_framebuffer *fb = new_state->fb;
	struct drm_framebuffer *old_fb;
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect clip;

	/* KWin puts the primary plane into every commit, also into one that only
	 * moves the cursor, so the same framebuffer again is not taken as a new
	 * frame. That is right for a compositor that flips between buffers and
	 * never draws into the one on screen, which is what mutter and KWin do.
	 *
	 * It is wrong for a client that draws in place and commits the same
	 * framebuffer again to say so. Such a client is only seen if it sets
	 * FB_DAMAGE_CLIPS. The proper signal for drawing in place is
	 * DRM_IOCTL_MODE_DIRTYFB, which this driver does not implement (the
	 * framebuffers have no .dirty); neither mutter nor KWin uses it.
	 *
	 * smithay (niri) also puts the primary plane into a commit that only
	 * moves the cursor, but with the FB_DAMAGE_CLIPS blob of the last frame
	 * it drew. The same framebuffer with the same blob again is that
	 * commit, not a frame. */
	mutex_lock(&dxg->frame_lock);
	if (dxg->master && !dxg->owned) {
		/* The master's first commit, maybe of the frame it left up
		 * before a VT switch: the presenter has to hear of it. */
		dxg->owned = true;
		dxgdrm_bump_all_locked(dxg);
		wake_up_interruptible_all(&dxg->frame_wq);
	}
	if (fb && fb == out->primary_fb &&
	    (!drm_plane_get_damage_clips_count(new_state) ||
	     new_state->fb_damage_clips == old_state->fb_damage_clips)) {
		mutex_unlock(&dxg->frame_lock);
		return;
	}

	if (fb)
		drm_framebuffer_get(fb);
	old_fb = out->primary_fb;
	out->primary_fb = fb;

	/* The presenter keeps one copy of the screen across all the buffers a
	 * compositor flips between, so what it needs is the damage since the
	 * previous frame -- which is what FB_DAMAGE_CLIPS carries. Without the
	 * property the iterator yields the whole plane. A different size or
	 * format invalidates the presenter's copy altogether. */
	if (!fb || !old_fb || fb->width != old_fb->width ||
	    fb->height != old_fb->height || fb->format != old_fb->format) {
		out->damage_full = true;
	} else {
		drm_atomic_helper_damage_iter_init(&iter, old_state, new_state);
		drm_atomic_for_each_plane_damage(&iter, &clip)
			dxgdrm_add_damage(out, &clip);
	}
	/* With the frame, so the presenter never sees it under the old one. */
	dxgdrm_apply_tag_locked(out);

	out->primary_seq++;
	out->seq++;
	/* Turning the plane off is nothing a presenter has to read back. */
	out->flip_seq = fb ? out->primary_seq : 0;
	mutex_unlock(&dxg->frame_lock);

	if (old_fb)
		drm_framebuffer_put(old_fb);
	wake_up_interruptible_all(&dxg->frame_wq);
}

static void dxgdrm_cursor_atomic_update(struct drm_plane *plane,
					struct drm_atomic_state *state)
{
	struct dxgdrm_device *dxg = to_dxgdrm(plane->dev);
	struct dxgdrm_output *out =
		container_of(plane, struct dxgdrm_output, cursor);
	struct drm_plane_state *new_state =
		drm_atomic_get_new_plane_state(state, plane);
	struct drm_framebuffer *fb = new_state->fb;
	struct drm_framebuffer *old_fb;

	if (fb)
		drm_framebuffer_get(fb);

	mutex_lock(&dxg->frame_lock);
	old_fb = out->cursor_fb;
	out->cursor_fb = fb;
	out->cursor_x = new_state->crtc_x;
	out->cursor_y = new_state->crtc_y;
	out->cursor_hot_x = new_state->hotspot_x;
	out->cursor_hot_y = new_state->hotspot_y;

	/* A move alone leaves the image as it was. The image changes with the
	 * framebuffer, or, for a compositor that redraws one in place, when it
	 * says so with damage clips. The damage helpers are no use here: they
	 * read "no clips" as "everything", which every move would be. */
	if (fb != old_fb || drm_plane_get_damage_clips_count(new_state))
		out->cursor_seq++;
	out->seq++;
	mutex_unlock(&dxg->frame_lock);

	if (old_fb)
		drm_framebuffer_put(old_fb);
	wake_up_interruptible_all(&dxg->frame_wq);
}

static const struct drm_plane_helper_funcs dxgdrm_primary_helper_funcs = {
	.prepare_fb	= drm_gem_plane_helper_prepare_fb,
	.atomic_check	= dxgdrm_plane_atomic_check,
	.atomic_update	= dxgdrm_primary_atomic_update,
};

static const struct drm_plane_helper_funcs dxgdrm_cursor_helper_funcs = {
	.prepare_fb	= drm_gem_plane_helper_prepare_fb,
	.atomic_check	= dxgdrm_plane_atomic_check,
	.atomic_update	= dxgdrm_cursor_atomic_update,
};

static const struct drm_plane_funcs dxgdrm_plane_funcs = {
	.update_plane		= drm_atomic_helper_update_plane,
	.disable_plane		= drm_atomic_helper_disable_plane,
	.destroy		= drm_plane_cleanup,
	.reset			= drm_atomic_helper_plane_reset,
	.atomic_duplicate_state	= drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_plane_destroy_state,
};

/*
 * HOTSPOT_X/HOTSPOT_Y on the cursor planes, without DRIVER_CURSOR_HOTSPOT.
 *
 * The presenter wants the hotspot so the client can make the image a real
 * Windows cursor. The stock way to get the properties is the driver feature,
 * but that also hides the cursor plane from every client that does not set
 * DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT -- and KWin only sets it for a fixed
 * list of VM drivers, so it would lose the plane and draw the cursor into the
 * frame. Without the feature bit the plane stays visible to everyone, and both
 * mutter and KWin set the properties whenever they exist. drm core stores them
 * in the plane state once the plane's property pointers are set.
 *
 * One pair of properties, attached to every cursor plane.
 */
static int dxgdrm_cursor_attach_hotspot_properties(struct drm_plane *plane,
						   struct drm_property **prop_x,
						   struct drm_property **prop_y)
{
	if (!*prop_x)
		*prop_x = drm_property_create_signed_range(plane->dev, 0,
							   "HOTSPOT_X",
							   INT_MIN, INT_MAX);
	if (!*prop_y)
		*prop_y = drm_property_create_signed_range(plane->dev, 0,
							   "HOTSPOT_Y",
							   INT_MIN, INT_MAX);
	/* Properties are freed with the mode config. */
	if (!*prop_x || !*prop_y)
		return -ENOMEM;

	drm_object_attach_property(&plane->base, *prop_x, 0);
	drm_object_attach_property(&plane->base, *prop_y, 0);
	plane->hotspot_x_property = *prop_x;
	plane->hotspot_y_property = *prop_y;
	return 0;
}

/* Complete a flip on the next vblank, or now if the CRTC is off. With the
 * device's event_lock held. */
static void dxgdrm_complete_flip_locked(struct drm_crtc *crtc,
					struct drm_pending_vblank_event *event)
{
	if (drm_crtc_vblank_get(crtc) == 0)
		drm_crtc_arm_vblank_event(crtc, event);
	else
		drm_crtc_send_vblank_event(crtc, event);
}

/* Complete the flip that is being held back on @out, if @seq allows it. With
 * the device's event_lock held. */
void dxgdrm_release_flip_locked(struct dxgdrm_output *out, u64 seq)
{
	if (!out->held_event || out->held_seq > seq)
		return;

	dxgdrm_complete_flip_locked(&out->crtc, out->held_event);
	out->held_event = NULL;
	timer_delete(&out->flip_timer);
}

void dxgdrm_flip_timeout(struct timer_list *timer)
{
	struct dxgdrm_output *out =
		timer_container_of(out, timer, flip_timer);
	struct drm_device *dev = out->crtc.dev;
	unsigned long flags;

	spin_lock_irqsave(&dev->event_lock, flags);
	dxgdrm_release_flip_locked(out, U64_MAX);
	spin_unlock_irqrestore(&dev->event_lock, flags);
}

/*
 * The connector's Colorspace and HDR_OUTPUT_METADATA say how to read the
 * frame. A commit that changes them has the connector in it, which brings the
 * CRTC in too (drm_atomic_get_connector_state()). Noted here, before the
 * planes, and handed on with the commit's new frame, or in atomic_flush if
 * there is none.
 */
static void dxgdrm_crtc_atomic_begin(struct drm_crtc *crtc,
				     struct drm_atomic_state *state)
{
	struct dxgdrm_output *out = crtc_to_output(crtc);
	struct drm_connector_state *conn_state =
		drm_atomic_get_new_connector_state(state, &out->connector);
	struct drm_property_blob *blob;
	u32 eotf = 0;

	if (!conn_state || conn_state->crtc != crtc)
		return;

	blob = conn_state->hdr_output_metadata;
	if (blob && blob->length >= sizeof(struct hdr_output_metadata))
		eotf = ((struct hdr_output_metadata *)blob->data)
			       ->hdmi_metadata_type1.eotf;

	out->pending_colorspace = conn_state->colorspace;
	out->pending_eotf = eotf;
	out->tag_pending = conn_state->colorspace != out->colorspace ||
			   eotf != out->eotf;
}

/*
 * Back-pressure. The compositor does not start its next frame for an output
 * before the flip event of the previous one. A commit that brings a new frame
 * gets its event only when a presenter says it has taken that frame, so a
 * compositor that renders faster than the frames can be read back waits here
 * instead of producing frames nobody sees. It also means the buffer a
 * readback was issued on is not rendered to again before the readback is
 * done: it can be reused two flips later at the earliest, and the presenter
 * acknowledges the one in between only after that.
 *
 * Without a presenter for the output, or if it does not answer within
 * flip_timeout_ms, the flip completes anyway. Either way it completes on the
 * vblank after that.
 */
static void dxgdrm_crtc_atomic_flush(struct drm_crtc *crtc,
				     struct drm_atomic_state *state)
{
	struct dxgdrm_device *dxg = to_dxgdrm(crtc->dev);
	struct dxgdrm_output *out = crtc_to_output(crtc);
	struct drm_pending_vblank_event *event = crtc->state->event;
	u64 flip_seq = out->flip_seq;

	out->flip_seq = 0;

	/* A new Colorspace or EOTF without a new frame: the frame on screen
	 * again, to be read in full, and flipped like a new one. */
	if (out->tag_pending) {
		mutex_lock(&dxg->frame_lock);
		dxgdrm_apply_tag_locked(out);
		if (!flip_seq && out->primary_fb)
			flip_seq = ++out->primary_seq;
		out->seq++;
		mutex_unlock(&dxg->frame_lock);
		wake_up_interruptible_all(&dxg->frame_wq);
	}

	if (!event)
		return;
	crtc->state->event = NULL;

	spin_lock_irq(&crtc->dev->event_lock);
	/* Cannot be there: the next commit waits for this event. */
	dxgdrm_release_flip_locked(out, U64_MAX);

	if (flip_seq > out->acked_seq && flip_timeout_ms &&
	    atomic_read(&out->presenters) > 0) {
		out->held_event = event;
		out->held_seq = flip_seq;
		mod_timer(&out->flip_timer,
			  jiffies + msecs_to_jiffies(flip_timeout_ms));
	} else {
		dxgdrm_complete_flip_locked(crtc, event);
	}
	spin_unlock_irq(&crtc->dev->event_lock);
}

/*
 * The presenter moves the vblank with DXGDRM_SHIFT_VBLANK, to line the frames
 * up with the client's monitor. The vblank timer has already been forwarded to
 * the next vblank when this runs, so moving that expiry moves the next vblank,
 * and its timestamp (expiry minus interval) moves with it. At most a 32nd of
 * a frame per vblank: the vblank core still counts one vblank per tick, and
 * no period gets short enough for the compositor to miss it.
 *
 * A period from the presenter (the client's monitor's measured one) moves
 * every vblank by its difference to the mode's, so the two do not drift
 * apart. Checked against the mode again, which may have changed since.
 *
 * @vblank_anchor remembers the next vblank, so that the vblank keeps its phase
 * when it is turned off and on again, see dxgdrm_crtc_enable_vblank().
 */
static bool dxgdrm_crtc_handle_vblank_timeout(struct drm_crtc *crtc)
{
	struct dxgdrm_output *out = crtc_to_output(crtc);
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);
	struct hrtimer *timer = &vblank->vblank_timer.timer;
	s64 max = vblank->framedur_ns / 32;
	s64 pending = atomic64_read(&out->vblank_shift_ns);
	s64 period = READ_ONCE(out->vblank_period_ns);
	s64 shift, rate = 0;

	if (!drm_crtc_handle_vblank(crtc))
		return false;

	do {
		shift = clamp(pending, -max, max);
	} while (!atomic64_try_cmpxchg(&out->vblank_shift_ns, &pending,
				       pending - shift));
	if (period) {
		rate = period - vblank->framedur_ns;
		if (abs(rate) > vblank->framedur_ns / 100)
			rate = 0;
	}
	shift += rate;

	/* Not hrtimer_add_expires_ns(): it takes the shift as u64. */
	if (shift)
		hrtimer_set_expires(timer, ktime_add(hrtimer_get_expires(timer),
						     ns_to_ktime(shift)));
	WRITE_ONCE(out->vblank_anchor, hrtimer_get_expires(timer));
	return true;
}

/* The helper starts the timer a frame from now. Start it on the grid of the
 * vblanks before instead. */
static int dxgdrm_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct dxgdrm_output *out = crtc_to_output(crtc);
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);
	ktime_t anchor = READ_ONCE(out->vblank_anchor);
	s64 interval;
	ktime_t now;
	int ret;

	ret = drm_crtc_vblank_helper_enable_vblank_timer(crtc);
	interval = ktime_to_ns(vblank->vblank_timer.interval);
	if (ret || !anchor || interval <= 0)
		return ret;

	now = ktime_get();
	if (!ktime_after(anchor, now))
		anchor = ktime_add_ns(anchor,
				      (div64_u64(ktime_sub(now, anchor), interval) + 1) *
				      interval);
	hrtimer_start(&vblank->vblank_timer.timer, anchor, HRTIMER_MODE_ABS);
	return 0;
}

static const struct drm_crtc_helper_funcs dxgdrm_crtc_helper_funcs = {
	.atomic_begin	= dxgdrm_crtc_atomic_begin,
	.atomic_flush	= dxgdrm_crtc_atomic_flush,
	.atomic_enable	= drm_crtc_vblank_atomic_enable,
	.atomic_disable	= drm_crtc_vblank_atomic_disable,
	.handle_vblank_timeout = dxgdrm_crtc_handle_vblank_timeout,
};

static const struct drm_crtc_funcs dxgdrm_crtc_funcs = {
	.enable_vblank		= dxgdrm_crtc_enable_vblank,
	.disable_vblank		= drm_crtc_vblank_helper_disable_vblank_timer,
	.get_vblank_timestamp	=
		drm_crtc_vblank_helper_get_vblank_timestamp_from_timer,
	.set_config		= drm_atomic_helper_set_config,
	.page_flip		= drm_atomic_helper_page_flip,
	.destroy		= drm_crtc_cleanup,
	.reset			= drm_atomic_helper_crtc_reset,
	.atomic_duplicate_state	= drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_crtc_destroy_state,
};

static enum drm_connector_status
dxgdrm_connector_detect(struct drm_connector *connector, bool force)
{
	struct dxgdrm_device *dxg = to_dxgdrm(connector->dev);
	bool connected;

	mutex_lock(&dxg->frame_lock);
	connected = connector_to_output(connector)->connected;
	mutex_unlock(&dxg->frame_lock);

	return connected ? connector_status_connected :
			   connector_status_disconnected;
}

/*
 * One mode, of the size the presenter asked for last: its client's monitor.
 * With a list to choose from, a compositor that remembers a configuration for
 * this connector would stay on the mode it had.
 *
 * Built by hand: drm_cvt_mode() rounds the width down to a multiple of eight,
 * and a window can have any width.
 *
 * Also sets the EDID, the physical size and the suggested position, which a
 * compositor reads after probing. The modes do not come from the EDID. Runs
 * with mode_config.mutex held.
 */
static int dxgdrm_connector_get_modes(struct drm_connector *connector)
{
	struct drm_device *dev = connector->dev;
	struct dxgdrm_device *dxg = to_dxgdrm(dev);
	struct dxgdrm_output *out = connector_to_output(connector);
	const struct drm_edid *drm_edid = NULL;
	struct drm_display_mode *mode;
	unsigned int w, h, mhz, x, y, width_mm, height_mm;

	mutex_lock(&dxg->frame_lock);
	w = out->mode_width;
	h = out->mode_height;
	mhz = out->mode_refresh_mhz;
	x = out->x;
	y = out->y;
	width_mm = out->width_mm;
	height_mm = out->height_mm;
	/* A copy; NULL also if there is no memory for one. */
	if (out->edid)
		drm_edid = drm_edid_alloc(out->edid, out->edid_size);
	mutex_unlock(&dxg->frame_lock);

	/* Resets the display info, so the size goes in after it. */
	drm_edid_connector_update(connector, drm_edid);
	drm_edid_free(drm_edid);
	connector->display_info.width_mm = width_mm;
	connector->display_info.height_mm = height_mm;

	drm_object_property_set_value(&connector->base,
				      dev->mode_config.suggested_x_property, x);
	drm_object_property_set_value(&connector->base,
				      dev->mode_config.suggested_y_property, y);

	mode = drm_mode_create(dev);
	if (!mode)
		return 0;

	mode->hdisplay = w;
	mode->hsync_start = w + 48;
	mode->hsync_end = w + 48 + 32;
	mode->htotal = w + 160;
	mode->vdisplay = h;
	mode->vsync_start = h + 3;
	mode->vsync_end = h + 3 + 5;
	mode->vtotal = h + 31;
	/* kHz; 64 bits, the product overflows 32 at large sizes and rates. */
	mode->clock = DIV_ROUND_CLOSEST_ULL((u64)mode->htotal * mode->vtotal * mhz,
					    1000000);
	mode->type = DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	return 1;
}

static const struct drm_connector_helper_funcs dxgdrm_connector_helper_funcs = {
	.get_modes	= dxgdrm_connector_get_modes,
};

static const struct drm_connector_funcs dxgdrm_connector_funcs = {
	.detect			= dxgdrm_connector_detect,
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.destroy		= drm_connector_cleanup,
	.reset			= drm_atomic_helper_connector_reset,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
};

static bool dxgdrm_commit_done(struct drm_crtc_commit *commit)
{
	return !commit || (completion_done(&commit->hw_done) &&
			   completion_done(&commit->flip_done));
}

/* Whether the commit tail of @state would run through without waiting: no
 * modeset, every plane's fence signalled, and every commit before it on the
 * same objects done (what drm_atomic_helper_wait_for_dependencies() waits
 * for). */
static bool dxgdrm_commit_ready(struct drm_atomic_state *state)
{
	struct drm_crtc *crtc;
	struct drm_crtc_state *old_crtc_state, *new_crtc_state;
	struct drm_plane *plane;
	struct drm_plane_state *old_plane_state, *new_plane_state;
	struct drm_connector *conn;
	struct drm_connector_state *old_conn_state;
	int i;

	for_each_oldnew_crtc_in_state(state, crtc, old_crtc_state,
				      new_crtc_state, i)
		if (drm_atomic_crtc_needs_modeset(new_crtc_state) ||
		    !dxgdrm_commit_done(old_crtc_state->commit))
			return false;
	for_each_oldnew_plane_in_state(state, plane, old_plane_state,
				       new_plane_state, i)
		if ((new_plane_state->fence &&
		     !dma_fence_is_signaled(new_plane_state->fence)) ||
		    !dxgdrm_commit_done(old_plane_state->commit))
			return false;
	for_each_old_connector_in_state(state, conn, old_conn_state, i)
		if (!dxgdrm_commit_done(old_conn_state->commit))
			return false;
	return true;
}

/*
 * The helper runs the tail of a nonblocking commit in a kworker on
 * system_unbound_wq. That worker is an ordinary SCHED_OTHER thread, and on a
 * busy VM it starts late: KWin commits about 1.4 ms before the vblank from a
 * SCHED_RR thread, and the worker's atomic_flush, which arms the flip event,
 * then lands after the vblank, and the frame slips by one.
 *
 * So a nonblocking commit that has nothing to wait for runs its tail here, in
 * the committing thread, as a blocking one would. If a worker took the work
 * first, or there is something to wait for, the worker runs it as before.
 * The helper has already done the checks that return -EBUSY.
 *
 * This tail leaves out drm_atomic_helper_wait_for_vblanks(), which would
 * block the caller until the next vblank. It is there so that the old
 * framebuffers stay pinned while they are scanned out; this driver has no
 * cleanup_fb, and the planes hold their own references to what the presenter
 * reads.
 */
static int dxgdrm_atomic_commit(struct drm_device *dev,
				struct drm_atomic_state *state, bool nonblock)
{
	int ret = drm_atomic_helper_commit(dev, state, nonblock);

	if (ret || !nonblock || state->async_update ||
	    !dxgdrm_commit_ready(state) || !cancel_work(&state->commit_work))
		return ret;

	/* drm_atomic_helper_commit_tail() up to the vblank wait. */
	drm_atomic_helper_commit_modeset_disables(dev, state);
	drm_atomic_helper_commit_planes(dev, state, 0);
	drm_atomic_helper_commit_modeset_enables(dev, state);
	drm_atomic_helper_fake_vblank(state);
	drm_atomic_helper_commit_hw_done(state);
	drm_atomic_helper_cleanup_planes(dev, state);
	drm_atomic_helper_commit_cleanup_done(state);
	/* The reference the helper took for the work. */
	drm_atomic_state_put(state);
	return 0;
}

static const struct drm_mode_config_funcs dxgdrm_mode_config_funcs = {
	.fb_create	= drm_gem_fb_create,
	.atomic_check	= drm_atomic_helper_check,
	.atomic_commit	= dxgdrm_atomic_commit,
};

/* Output @out->index: its planes can only go on its own CRTC, and its encoder
 * only drives that CRTC, so each output is a separate screen. */
static int dxgdrm_output_init(struct dxgdrm_device *dxg,
			      struct dxgdrm_output *out,
			      struct drm_property **hotspot_x,
			      struct drm_property **hotspot_y)
{
	struct drm_device *dev = &dxg->base;
	u32 crtc_mask = BIT(out->index);
	int ret;

	ret = drm_universal_plane_init(dev, &out->primary, crtc_mask,
				       &dxgdrm_plane_funcs,
				       dxgdrm_primary_formats,
				       ARRAY_SIZE(dxgdrm_primary_formats),
				       NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&out->primary, &dxgdrm_primary_helper_funcs);
	drm_plane_enable_fb_damage_clips(&out->primary);

	ret = drm_universal_plane_init(dev, &out->cursor, crtc_mask,
				       &dxgdrm_plane_funcs,
				       dxgdrm_cursor_formats,
				       ARRAY_SIZE(dxgdrm_cursor_formats),
				       NULL, DRM_PLANE_TYPE_CURSOR, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&out->cursor, &dxgdrm_cursor_helper_funcs);
	drm_plane_enable_fb_damage_clips(&out->cursor);
	ret = dxgdrm_cursor_attach_hotspot_properties(&out->cursor, hotspot_x,
						      hotspot_y);
	if (ret)
		return ret;

	ret = drm_crtc_init_with_planes(dev, &out->crtc, &out->primary,
					&out->cursor, &dxgdrm_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&out->crtc, &dxgdrm_crtc_helper_funcs);
	/* drm_crtc_mask() is what the planes were given above. */
	WARN_ON(drm_crtc_mask(&out->crtc) != crtc_mask);

	ret = drm_simple_encoder_init(dev, &out->encoder,
				      DRM_MODE_ENCODER_VIRTUAL);
	if (ret)
		return ret;
	out->encoder.possible_crtcs = crtc_mask;

	ret = drm_connector_init(dev, &out->connector, &dxgdrm_connector_funcs,
				 DRM_MODE_CONNECTOR_VIRTUAL);
	if (ret)
		return ret;
	drm_connector_helper_add(&out->connector,
				 &dxgdrm_connector_helper_funcs);

	ret = drm_connector_attach_encoder(&out->connector, &out->encoder);
	if (ret)
		return ret;

	/* Only BT2020_RGB besides Default: what HDR10 needs. KWin looks for
	 * that value. */
	ret = drm_mode_create_hdmi_colorspace_property(&out->connector,
						       BIT(DRM_MODE_COLORIMETRY_BT2020_RGB));
	if (ret)
		return ret;
	ret = drm_connector_attach_colorspace_property(&out->connector);
	if (ret)
		return ret;
	drm_connector_attach_hdr_output_metadata_property(&out->connector);
	/* The core attaches it by itself for other connector types only. */
	drm_connector_attach_edid_property(&out->connector);

	drm_object_attach_property(&out->connector.base,
				   dxg->hotplug_mode_update, 1);
	drm_object_attach_property(&out->connector.base,
				   dev->mode_config.suggested_x_property, 0);
	drm_object_attach_property(&out->connector.base,
				   dev->mode_config.suggested_y_property, 0);
	return 0;
}

int dxgdrm_modeset_init(struct dxgdrm_device *dxg)
{
	struct drm_device *dev = &dxg->base;
	struct drm_property *hotspot_x = NULL, *hotspot_y = NULL;
	unsigned int i;
	int ret;

	ret = drmm_mode_config_init(dev);
	if (ret)
		return ret;

	dev->mode_config.funcs = &dxgdrm_mode_config_funcs;
	dev->mode_config.min_width = 0;
	dev->mode_config.min_height = 0;
	dev->mode_config.max_width = DXGDRM_MAX_DIMENSION;
	dev->mode_config.max_height = DXGDRM_MAX_DIMENSION;
	dev->mode_config.cursor_width = DXGDRM_CURSOR_SIZE;
	dev->mode_config.cursor_height = DXGDRM_CURSOR_SIZE;
	dev->mode_config.preferred_depth = 24;

	/* What qxl, virtio-gpu and vmwgfx have for the same purpose: it tells
	 * the compositor to follow the preferred mode on a hotplug event
	 * instead of restoring what it had (mutter checks for it), and to
	 * place the outputs at their suggested positions. */
	dxg->hotplug_mode_update =
		drm_property_create_range(dev, DRM_MODE_PROP_IMMUTABLE,
					  "hotplug_mode_update", 0, 1);
	if (!dxg->hotplug_mode_update)
		return -ENOMEM;
	ret = drm_mode_create_suggested_offset_properties(dev);
	if (ret)
		return ret;

	for (i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
		ret = dxgdrm_output_init(dxg, &dxg->outputs[i], &hotspot_x,
					 &hotspot_y);
		if (ret)
			return ret;
	}

	drm_mode_config_reset(dev);
	return 0;
}

/* Called by drm core with the master mutex held, whenever a client takes or
 * loses control of the display: on open and close, on DRM_IOCTL_SET_MASTER and
 * DROP_MASTER (logind does those on a VT switch).
 *
 * Taking master is not enough to own the display: the first process to open
 * the card node becomes master, and with no compositor running that may be
 * anything that only probes the device. The display is owned from the master's
 * first primary plane commit, see dxgdrm_primary_atomic_update(). */
void dxgdrm_master_set(struct drm_device *dev, struct drm_file *file,
		       bool from_open)
{
	struct dxgdrm_device *dxg = to_dxgdrm(dev);

	mutex_lock(&dxg->frame_lock);
	dxg->master = true;
	mutex_unlock(&dxg->frame_lock);
}

void dxgdrm_master_drop(struct drm_device *dev, struct drm_file *file)
{
	struct dxgdrm_device *dxg = to_dxgdrm(dev);
	bool was_owned;

	mutex_lock(&dxg->frame_lock);
	was_owned = dxg->owned;
	dxg->master = false;
	dxg->owned = false;
	if (was_owned)
		dxgdrm_bump_all_locked(dxg);
	mutex_unlock(&dxg->frame_lock);

	if (was_owned)
		wake_up_interruptible_all(&dxg->frame_wq);
}
