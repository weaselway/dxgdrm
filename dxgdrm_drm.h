/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * UAPI for the dxgdrm node.
 *
 * DXGDRM_FENCE_FROM_EVENTFD exists because of a mismatch: D3D12 completion
 * under WSL is reported through an eventfd
 * (ID3D12Fence::SetEventOnCompletion), while every
 * consumer of a fence on the Linux side wants a sync_file backed by a
 * dma_fence. An eventfd polls the same way but fails SYNC_IOC_FILE_INFO, cannot
 * be imported into a syncobj, and cannot be merged.
 *
 * DXGDRM_FENCE_FROM_EVENTFD closes that gap: hand it an eventfd, get back a
 * sync_file whose fence signals when the eventfd does. The fence keeps its own
 * reference on the eventfd, so closing the caller's fd does not signal it. If
 * the eventfd isn't signalled within the module's fence_timeout_ms (default
 * 10 s), the fence signals with -ETIMEDOUT.
 */
#ifndef _DXGDRM_DRM_H_
#define _DXGDRM_DRM_H_

#ifdef __KERNEL__
#include <uapi/drm/drm.h>
#else
#include "drm.h"
#endif

#if defined(__cplusplus)
extern "C" {
#endif

struct drm_dxgdrm_fence_from_eventfd {
	/** @eventfd: eventfd to watch. Not consumed; the caller may close it
	 * right after the call. */
	__s32 eventfd;
	/** @fd: out, a sync_file fd. */
	__s32 fd;
	/**
	 * @flags: must be 0. Added after the first release; DRM zero-extends
	 * shorter structs, so callers built against the 8-byte version keep
	 * working.
	 */
	__u32 flags;
	/** @pad: must be 0. */
	__u32 pad;
};

/**
 * struct drm_dxgdrm_dmabuf_to_shared - the shared handle behind a dma-buf
 *
 * A D3D12 shared handle imported with DRM_IOCTL_PRIME_FD_TO_HANDLE can be
 * exported again with DRM_IOCTL_PRIME_HANDLE_TO_FD. The result is a real
 * dma-buf, with a reservation object that DMA_BUF_IOCTL_IMPORT_SYNC_FILE and
 * poll() work on, but no D3D12 device can open it. This gives back an fd for
 * the shared handle inside, for OpenSharedHandle. Fails with -EINVAL for any
 * other dma-buf. Since driver version 1.1.
 */
struct drm_dxgdrm_dmabuf_to_shared {
	/** @dmabuf_fd: a dma-buf exported by this device. Not consumed. */
	__s32 dmabuf_fd;
	/** @shared_fd: out, the shared handle. */
	__s32 shared_fd;
};

/**
 * struct drm_dxgdrm_claim_host_resource - take a resource Windows shared
 *
 * A Windows process can give a D3D shared resource to the VM with
 * D3DKMTDuplicateHandle. It gets back a token, a random 64-bit number, and
 * passes it to a Linux process by its own means. That process trades the
 * token for a shared handle fd here, which it opens like any other
 * (OpenSharedHandle, or an EGL dma-buf import with the d3d12 Mesa driver).
 * Each token works once and expires 10 s after the share, or earlier if
 * 32 newer shares are pending. Fails with
 * -ENOENT for an unknown or expired token, and with -ENODEV if the module
 * could not hook into dxgkrnl (see the kernel log). Since driver version
 * 1.3.
 */
struct drm_dxgdrm_claim_host_resource {
	/** @token: in, as D3DKMTDuplicateHandle returned it on Windows. */
	__u64 token;
	/** @fd: out, the shared handle. */
	__s32 fd;
	/** @pad: must be 0. */
	__u32 pad;
};

/*
 * The presenter side of the virtual display.
 *
 * dxgdrm has DXGDRM_MAX_OUTPUTS outputs, each a CRTC with a primary and a
 * cursor plane, an encoder and a connector, and nothing behind them. Output 0
 * is connected from the start; the others are disconnected until a presenter
 * connects them with DXGDRM_SET_MODE. Whatever the compositor commits is
 * handed to a userspace presenter through the ioctls below (GET_FRAME,
 * READ_PIXELS, ACK_FRAME, SET_MODE, SHIFT_VBLANK), which is what reads the
 * frame back and gets it to Windows. Each of them takes the output it is
 * about; an output out of range is -EINVAL.
 *
 * A primary framebuffer is one of two things. A d3d12 buffer is a D3D12 shared
 * handle that the compositor imported with DRM_IOCTL_PRIME_FD_TO_HANDLE (the
 * node accepts those although they are not dma-bufs); the presenter gets an fd
 * for the same shared handle and opens it on its own device. A dumb buffer is
 * plain memory and is read with DXGDRM_READ_PIXELS.
 *
 * These structs change together with weaselwayd, the one presenter; there is
 * no compatibility with older layouts.
 */

#define DXGDRM_MAX_OUTPUTS		4
#define DXGDRM_MAX_DAMAGE_RECTS		16

/* In: return -EAGAIN at once if there is nothing new. */
#define DXGDRM_GET_FRAME_NOWAIT		(1 << 0)

/* Out: the primary plane has a framebuffer. */
#define DXGDRM_FRAME_PRIMARY		(1 << 0)
/* It is a D3D12 shared handle, and @fd is valid. */
#define DXGDRM_FRAME_SHARED		(1 << 1)
/* It is a dumb buffer, to be read with DXGDRM_READ_PIXELS. */
#define DXGDRM_FRAME_DUMB		(1 << 2)
/* Too many rects, or a new buffer layout: treat the whole frame as damaged. */
#define DXGDRM_FRAME_DAMAGE_FULL	(1 << 3)
/* The cursor plane has a framebuffer. */
#define DXGDRM_FRAME_CURSOR		(1 << 4)
/* It is a D3D12 shared handle, and @cursor_fd is valid; otherwise it is a dumb
 * buffer, to be read with DXGDRM_READ_PIXELS. */
#define DXGDRM_FRAME_CURSOR_SHARED	(1 << 5)
/*
 * A compositor controls the display: it holds DRM master and has committed to
 * a primary plane since it took it. Holding master alone is not enough, since
 * whatever opens the card node first gets it, a probe too. Without this flag
 * the planes may still have framebuffers: a compositor leaves its last frame
 * up when it exits, as on real hardware, so that the next one can take over
 * without a black frame in between. It is then nobody's frame, and stays until
 * someone commits again. The flag is the same on every output; it changing
 * bumps @seq of every output like a commit does.
 */
#define DXGDRM_FRAME_OWNED		(1 << 6)

struct drm_dxgdrm_rect {
	__s32 x1, y1, x2, y2;
};

struct drm_dxgdrm_get_frame {
	/**
	 * @seq: in, the sequence number of @output the caller has already
	 * seen (0 at first); out, the current one. The call blocks until
	 * they differ. Every commit that touches either plane of the output
	 * bumps it.
	 *
	 * After the first call for an output the file also polls readable
	 * (POLLIN) while that output's number differs from the one this call
	 * last returned for it, so a presenter can wait in poll() and then
	 * fetch each output with DXGDRM_GET_FRAME_NOWAIT.
	 */
	__u64 seq;
	/** @output: in, 0 to DXGDRM_MAX_OUTPUTS - 1. */
	__u32 output;
	/** @timeout_ms: in, give up with -ETIME after this long; 0 waits forever. */
	__u32 timeout_ms;
	/** @flags: in, DXGDRM_GET_FRAME_*; out, DXGDRM_FRAME_*. */
	__u32 flags;
	__u32 pad0;

	/**
	 * @buffer_id: out, identifies the buffer behind the primary plane for
	 * as long as it exists, so the presenter can cache its import. Unique
	 * across outputs.
	 */
	__u64 buffer_id;
	/** @primary_seq: out, bumped when the primary plane's content changes. */
	__u64 primary_seq;
	/** @cursor_seq: out, bumped when the cursor image changes (not on moves). */
	__u64 cursor_seq;

	__u32 width;
	__u32 height;
	__u32 format;	/* DRM_FORMAT_* */
	__u32 pitch;

	/**
	 * @fd: out, a new fd for the shared handle if DXGDRM_FRAME_SHARED,
	 * otherwise -1. The caller closes it.
	 */
	__s32 fd;
	/** @num_damage: out, rects in @damage, accumulated since the last call. */
	__u32 num_damage;
	struct drm_dxgdrm_rect damage[DXGDRM_MAX_DAMAGE_RECTS];

	/* Cursor plane: top-left position on the CRTC and image size. */
	__s32 cursor_x;
	__s32 cursor_y;
	__u32 cursor_width;
	__u32 cursor_height;
	/**
	 * @cursor_hot_x: the point inside the image that is the pointer
	 * position, as the compositor set it through HOTSPOT_X/HOTSPOT_Y. Zero
	 * if it sets none.
	 */
	__s32 cursor_hot_x;
	__s32 cursor_hot_y;
	__u32 cursor_format;
	__u32 cursor_pitch;
	/** @cursor_buffer_id: like @buffer_id, for the cursor plane. */
	__u64 cursor_buffer_id;
	/** @cursor_fd: like @fd, if DXGDRM_FRAME_CURSOR_SHARED. */
	__s32 cursor_fd;
	__u32 pad;

	/**
	 * @luid_low: the LUID of the Windows adapter the primary plane's
	 * shared handle lives on, if DXGDRM_FRAME_SHARED and the adapter is
	 * known (it may be gone, or dxgdrm unable to look); otherwise 0. This is
	 * the host's own adapter LUID, the one DXGI reports on Windows, not the
	 * one the VM sees. Since driver version 1.3.
	 */
	__u32 luid_low;
	__s32 luid_high;

	/**
	 * @colorspace: out, the connector's "Colorspace" property for this
	 * frame, a DRM_MODE_COLORIMETRY_* value: 0 default, 9 BT2020_RGB.
	 * A change counts as a new frame with DXGDRM_FRAME_DAMAGE_FULL. Since
	 * driver version 1.5.
	 */
	__u32 colorspace;
	/**
	 * @eotf: out, the transfer curve from the connector's
	 * "HDR_OUTPUT_METADATA" property, as in CTA-861: 0 SDR, 2 PQ; 0
	 * without a metadata blob. Like @colorspace. Since driver version 1.5.
	 */
	__u32 eotf;
};

#define DXGDRM_PLANE_PRIMARY	0
#define DXGDRM_PLANE_CURSOR	1

struct drm_dxgdrm_read_pixels {
	/** @output: in, 0 to DXGDRM_MAX_OUTPUTS - 1. */
	__u32 output;
	/** @plane: DXGDRM_PLANE_*. Its framebuffer must be a dumb buffer. */
	__u32 plane;
	/** @size: bytes available at @data. */
	__u32 size;
	__u32 pad;
	/** @data: user pointer the pixels are copied to, pitch * height bytes. */
	__u64 data;
	/* out */
	__u32 width;
	__u32 height;
	__u32 format;
	__u32 pitch;
};

/**
 * struct drm_dxgdrm_ack_frame - the presenter has taken a frame
 *
 * While a presenter is attached to an output (a file that has called
 * DXGDRM_GET_FRAME for it is open), the page flip that brought a new frame to
 * that output completes only when this is called with that frame's
 * primary_seq or a later one, or after the module's flip_timeout_ms (default
 * 100). The compositor does not start its next frame for that output before
 * that, which is how it is held to the presenter's pace.
 *
 * "Taken" means the readback has been issued, not that it has finished: the
 * buffer is not rendered to again before the flip after the next one, and the
 * presenter acknowledges the next one only once this readback is done.
 */
struct drm_dxgdrm_ack_frame {
	/** @primary_seq: in, as DXGDRM_GET_FRAME returned it for @output. */
	__u64 primary_seq;
	/** @output: in, 0 to DXGDRM_MAX_OUTPUTS - 1. */
	__u32 output;
	__u32 pad;
};

/* The output is connected. Without it, the other fields are ignored. */
#define DXGDRM_MODE_CONNECTED		(1 << 0)

/**
 * struct drm_dxgdrm_set_mode - connect, disconnect or resize an output
 *
 * A connected output's connector offers exactly one mode, of this size, and a
 * hotplug event tells the compositor to look. It is the compositor that
 * switches; the presenter sees the new size in the frames that follow.
 */
struct drm_dxgdrm_set_mode {
	/** @output: in, 0 to DXGDRM_MAX_OUTPUTS - 1. */
	__u32 output;
	/** @flags: in, DXGDRM_MODE_*. */
	__u32 flags;
	__u32 width;
	__u32 height;
	/**
	 * @refresh_mhz: the mode's refresh rate in millihertz, 1 to 1000 Hz;
	 * 0 for the module's refresh parameter. The compositor's frame clock
	 * runs at this rate; frames are still held to the presenter's pace by
	 * DXGDRM_ACK_FRAME.
	 */
	__u32 refresh_mhz;
	/**
	 * @x: the connector's "suggested X" and "suggested Y" properties,
	 * where the output sits in the client's layout. Compositors that
	 * follow hotplug_mode_update (mutter) place it there.
	 */
	__u32 x;
	__u32 y;
	/** @width_mm: the physical size, 0 if unknown. */
	__u32 width_mm;
	__u32 height_mm;
	/**
	 * @edid_size: bytes at @edid: 0 for no EDID, or 128 to 512 in steps
	 * of 128. The connector's EDID property and display info come from
	 * it; the modes do not. Ignored when disconnecting. Different bytes
	 * count as a change. Since driver version 1.5.
	 */
	__u32 edid_size;
	/** @edid: user pointer to the EDID. Since driver version 1.5. */
	__u64 edid;
};

/**
 * struct drm_dxgdrm_shift_vblank - move an output's virtual vblank in time
 *
 * Moves the vblank by @shift_ns, later if positive. A presenter uses it to
 * line the compositor's frames up with the client's monitor. The vblank moves
 * by at most a 32nd of a frame per vblank until the whole shift is applied;
 * a later call replaces what is not applied yet.
 */
struct drm_dxgdrm_shift_vblank {
	/** @shift_ns: in, -1 s to 1 s. */
	__s64 shift_ns;
	/** @output: in, 0 to DXGDRM_MAX_OUTPUTS - 1. */
	__u32 output;
	/**
	 * @period_ns: in, the time from one vblank to the next from now on,
	 * to run at the client's monitor's real rate rather than the mode's;
	 * within 1% of the mode's period. 0 for the mode's period. Since
	 * driver version 1.4; before, this was padding that had to be 0.
	 */
	__u32 period_ns;
};
#define DXGDRM_SHIFT_VBLANK_PERIOD 1

#define DRM_DXGDRM_FENCE_FROM_EVENTFD	0x00
#define DRM_DXGDRM_GET_FRAME		0x01
#define DRM_DXGDRM_READ_PIXELS		0x02
#define DRM_DXGDRM_ACK_FRAME		0x03
#define DRM_DXGDRM_SET_MODE		0x04
#define DRM_DXGDRM_SHIFT_VBLANK		0x05
#define DRM_DXGDRM_DMABUF_TO_SHARED	0x06
#define DRM_DXGDRM_CLAIM_HOST_RESOURCE	0x07

#define DRM_IOCTL_DXGDRM_FENCE_FROM_EVENTFD				\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_DXGDRM_FENCE_FROM_EVENTFD,	\
		 struct drm_dxgdrm_fence_from_eventfd)
#define DRM_IOCTL_DXGDRM_GET_FRAME					\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_DXGDRM_GET_FRAME,		\
		 struct drm_dxgdrm_get_frame)
#define DRM_IOCTL_DXGDRM_READ_PIXELS					\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_DXGDRM_READ_PIXELS,		\
		 struct drm_dxgdrm_read_pixels)
#define DRM_IOCTL_DXGDRM_ACK_FRAME					\
	DRM_IOW(DRM_COMMAND_BASE + DRM_DXGDRM_ACK_FRAME,		\
		struct drm_dxgdrm_ack_frame)
#define DRM_IOCTL_DXGDRM_SET_MODE					\
	DRM_IOW(DRM_COMMAND_BASE + DRM_DXGDRM_SET_MODE,			\
		struct drm_dxgdrm_set_mode)
#define DRM_IOCTL_DXGDRM_SHIFT_VBLANK					\
	DRM_IOW(DRM_COMMAND_BASE + DRM_DXGDRM_SHIFT_VBLANK,		\
		struct drm_dxgdrm_shift_vblank)
#define DRM_IOCTL_DXGDRM_DMABUF_TO_SHARED				\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_DXGDRM_DMABUF_TO_SHARED,	\
		 struct drm_dxgdrm_dmabuf_to_shared)
#define DRM_IOCTL_DXGDRM_CLAIM_HOST_RESOURCE				\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_DXGDRM_CLAIM_HOST_RESOURCE,	\
		 struct drm_dxgdrm_claim_host_resource)

#if defined(__cplusplus)
}
#endif

#endif /* _DXGDRM_DRM_H_ */
