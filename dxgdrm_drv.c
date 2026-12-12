// SPDX-License-Identifier: GPL-2.0
/*
 * dxgdrm - a DRM render node and virtual display for the d3d12 Mesa driver
 * under WSL.
 *
 * WSL exposes the GPU as /dev/dxg, a dxgkrnl channel, and never creates a DRM
 * node. Mesa is fine with that -- the d3d12 gallium driver talks to dxcore --
 * but userspace that allocates through GBM is not. Chromium's Ozone/Wayland
 * backend looks for a render node, and treats a node that cannot answer
 * DRM_IOCTL_VERSION as fatal:
 *
 *     drm_render_node_handle.cc:36]  Can't get version for device: '/dev/dxg'
 *
 * That was the original requirement: Chromium wants a path it can open,
 * identify and hand to gbm_create_device(). Every GPU buffer still comes from
 * d3d12 through CreateSharedHandle; the only memory this driver allocates is
 * dumb buffers (see below). It has since picked up two more jobs: carrying
 * drm_syncobjs (see the driver features below) and turning the eventfd behind
 * a d3d12 fence into a real sync_file (DXGDRM_FENCE_FROM_EVENTFD).
 *
 * The device is also a virtual display. It has DXGDRM_MAX_OUTPUTS outputs,
 * each a CRTC with a primary and a cursor plane, so an unmodified compositor
 * (mutter's or KWin's native backend) can scan out to it like to any other KMS
 * device. There is no hardware behind the planes: each commit is handed to a
 * userspace presenter (DXGDRM_GET_FRAME), which reads the frame back and gets
 * it to Windows. See dxgdrm_kms.c.
 *
 * That needs two kinds of GEM object, neither of which the kernel ever looks
 * into:
 *
 *   - Shared handles. A d3d12 buffer leaves Mesa as a D3D12 shared handle, an
 *     fd that is not a dma-buf. PRIME_FD_TO_HANDLE accepts those here and wraps
 *     the file, so the buffer has a GEM handle to make a framebuffer from. The
 *     presenter gets the same file back and opens it on its own device.
 *
 *   - Dumb buffers, for the cursor plane (and for anything that draws without
 *     the GPU). Mesa still ends up on d3d12 for this node: its pipe loader
 *     matches the driver name before dri_screen_create_sw() and kms_swrast are
 *     ever tried. An unpatched Mesa would get software rendering here.
 *
 * On the name. It must not be "vgem" -- Chromium skips that node by name
 * (drm_render_node_path_finder.cc:75) -- and beyond that Chromium does not care;
 * it prefers i915/amdgpu/virtio_gpu and otherwise takes the first survivor with
 * a warning. Mesa cares more: the name is what its pipe loader matches drivers
 * on. The weaselway mesa has a "dxgdrm" entry there that creates the d3d12
 * screen (which reaches the GPU through /dev/dxg and uses this node for fences
 * and, on the primary node, to import scanout buffers as GEM handles), so gbm
 * and EGL on this node end up on d3d12 rather than falling
 * back to kmsro, zink or software. "d3d12" itself would be wrong: that name
 * would send an unpatched mesa, and the installed d3d12_dri.so, down paths
 * that expect a d3d12 device behind the fd.
 */

#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>

#include "dxgdrm_drv.h"

#define DRIVER_NAME	"dxgdrm"
#define DRIVER_DESC	"Render node and virtual display for the WSL d3d12 Mesa driver"

struct workqueue_struct *dxgdrm_wq;

static unsigned int width = 1920;
module_param(width, uint, 0444);
MODULE_PARM_DESC(width, "Width of the first output's mode until a presenter sets one");

static unsigned int height = 1080;
module_param(height, uint, 0444);
MODULE_PARM_DESC(height, "Height of the first output's mode until a presenter sets one");

static unsigned int refresh = 60;
module_param(refresh, uint, 0444);
MODULE_PARM_DESC(refresh, "Refresh rate in Hz of the outputs' modes until a presenter sets one");

unsigned int dxgdrm_default_refresh_mhz(void)
{
	return clamp(refresh, 1U, DXGDRM_MAX_REFRESH_MHZ / 1000) * 1000;
}

static const struct drm_ioctl_desc dxgdrm_ioctls[] = {
	DRM_IOCTL_DEF_DRV(DXGDRM_FENCE_FROM_EVENTFD, dxgdrm_fence_from_eventfd,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(DXGDRM_GET_FRAME, dxgdrm_get_frame_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(DXGDRM_READ_PIXELS, dxgdrm_read_pixels_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(DXGDRM_ACK_FRAME, dxgdrm_ack_frame_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(DXGDRM_SET_MODE, dxgdrm_set_mode_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(DXGDRM_SHIFT_VBLANK, dxgdrm_shift_vblank_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(DXGDRM_DMABUF_TO_SHARED, dxgdrm_dmabuf_to_shared_ioctl,
			  DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(DXGDRM_CLAIM_HOST_RESOURCE,
			  dxgdrm_claim_host_resource_ioctl, DRM_RENDER_ALLOW),
};

static const struct file_operations dxgdrm_fops = {
	.owner		= THIS_MODULE,
	.open		= drm_open,
	.release	= drm_release,
	.unlocked_ioctl	= drm_ioctl,
	.compat_ioctl	= drm_compat_ioctl,
	.poll		= dxgdrm_poll,
	.read		= drm_read,
	.llseek		= noop_llseek,
	/* Dumb buffers only, see dxgdrm_gem_mmap(). */
	.mmap		= drm_gem_mmap,
	/* drm_open_helper() rejects the open with -EINVAL if this is unset
	 * (drm_file.c:329). DRM_GEM_FOPS sets it; a hand-rolled fops has to say
	 * so itself. */
	.fop_flags	= FOP_UNSIGNED_OFFSET,
};

/*
 * DRIVER_SYNCOBJ_TIMELINE is what mutter checks before advertising
 * wp_linux_drm_syncobj_v1 (meta-wayland-linux-drm-syncobj.c:521): it wants
 * drmGetCap(DRM_CAP_SYNCOBJ_TIMELINE) to be true and drmSyncobjEventfd() to be
 * present. Both are answered entirely by drm core -- every DRM_IOCTL_SYNCOBJ_*
 * lives in drm_syncobj.c behind nothing but these feature bits (drm_ioctl.c:698)
 * -- so timeline syncobjs, sync_file import/export and eventfd signalling all
 * come from setting two flags. The driver supplies no callbacks for any of it.
 */
static const struct drm_driver dxgdrm_driver = {
	.driver_features	= DRIVER_RENDER | DRIVER_GEM |
				  DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE |
				  DRIVER_MODESET | DRIVER_ATOMIC,
	.open			= dxgdrm_open,
	.postclose		= dxgdrm_postclose,
	.master_set		= dxgdrm_master_set,
	.master_drop		= dxgdrm_master_drop,
	.dumb_create		= dxgdrm_dumb_create,
	.prime_fd_to_handle	= dxgdrm_prime_fd_to_handle,
	.fops			= &dxgdrm_fops,
	.ioctls			= dxgdrm_ioctls,
	.num_ioctls		= ARRAY_SIZE(dxgdrm_ioctls),
	.name			= DRIVER_NAME,
	.desc			= DRIVER_DESC,
	.major			= 1,
	/* 1.1: DXGDRM_DMABUF_TO_SHARED
	 * 1.2: DXGDRM_MAX_OUTPUTS outputs; the presenter ioctls take one
	 * 1.3: DXGDRM_CLAIM_HOST_RESOURCE, the adapter LUID in GET_FRAME
	 * 1.4: the vblank period in DXGDRM_SHIFT_VBLANK
	 * 1.5: the EDID in DXGDRM_SET_MODE; Colorspace and
	 *      HDR_OUTPUT_METADATA, reported by DXGDRM_GET_FRAME */
	.minor			= 5,
	.patchlevel		= 0,
};

static int dxgdrm_probe(struct platform_device *pdev)
{
	struct dxgdrm_device *dxg;
	unsigned int i;
	int ret;

	dxg = devm_drm_dev_alloc(&pdev->dev, &dxgdrm_driver,
				 struct dxgdrm_device, base);
	if (IS_ERR(dxg))
		return PTR_ERR(dxg);

	platform_set_drvdata(pdev, dxg);

	mutex_init(&dxg->frame_lock);
	init_waitqueue_head(&dxg->frame_wq);
	for (i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
		struct dxgdrm_output *out = &dxg->outputs[i];

		out->index = i;
		timer_setup(&out->flip_timer, dxgdrm_flip_timeout, 0);
		out->mode_width = clamp(width, 64U, (unsigned int)DXGDRM_MAX_DIMENSION);
		out->mode_height = clamp(height, 64U, (unsigned int)DXGDRM_MAX_DIMENSION);
		out->mode_refresh_mhz = dxgdrm_default_refresh_mhz();
	}
	/* The first output stands for the client's screen until a presenter
	 * says what its screens are. */
	dxg->outputs[0].connected = true;

	ret = drm_vblank_init(&dxg->base, DXGDRM_MAX_OUTPUTS);
	if (ret)
		return ret;

	ret = dxgdrm_modeset_init(dxg);
	if (ret)
		return ret;

	ret = drm_dev_register(&dxg->base, 0);
	if (ret)
		return ret;

	drm_info(&dxg->base, "render node and virtual display (%u outputs, first %ux%u) registered for /dev/dxg\n",
		 DXGDRM_MAX_OUTPUTS, width, height);
	return 0;
}

static void dxgdrm_remove(struct platform_device *pdev)
{
	struct dxgdrm_device *dxg = platform_get_drvdata(pdev);
	unsigned int i;

	drm_dev_unregister(&dxg->base);
	/* Disables the planes, which drops the framebuffers we hold. */
	drm_atomic_helper_shutdown(&dxg->base);

	for (i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
		struct dxgdrm_output *out = &dxg->outputs[i];

		spin_lock_irq(&dxg->base.event_lock);
		dxgdrm_release_flip_locked(out, U64_MAX);
		spin_unlock_irq(&dxg->base.event_lock);
		timer_delete_sync(&out->flip_timer);
		kfree(out->edid);
	}
}

static struct platform_driver dxgdrm_platform_driver = {
	.probe	= dxgdrm_probe,
	.remove	= dxgdrm_remove,
	.driver	= {
		.name = "dxgdrm",
	},
};

static struct platform_device *dxgdrm_pdev;

static int __init dxgdrm_init(void)
{
	int ret;

	dxgdrm_wq = alloc_workqueue("dxgdrm", 0, 0);
	if (!dxgdrm_wq)
		return -ENOMEM;

	ret = platform_driver_register(&dxgdrm_platform_driver);
	if (ret)
		goto err_wq;

	dxgdrm_pdev = platform_device_register_simple("dxgdrm", -1, NULL, 0);
	if (IS_ERR(dxgdrm_pdev)) {
		ret = PTR_ERR(dxgdrm_pdev);
		goto err_driver;
	}

	dxgdrm_host_init();
	return 0;

err_driver:
	platform_driver_unregister(&dxgdrm_platform_driver);
err_wq:
	destroy_workqueue(dxgdrm_wq);
	return ret;
}

static void __exit dxgdrm_exit(void)
{
	dxgdrm_host_unhook();
	platform_device_unregister(dxgdrm_pdev);
	platform_driver_unregister(&dxgdrm_platform_driver);
	/* Every fence holds a module reference until its release work runs,
	 * so by now only the tail of those work items can be left. */
	destroy_workqueue(dxgdrm_wq);
	dxgdrm_host_exit();
	/* kfree_rcu() needs nothing from us, but be tidy. */
	rcu_barrier();
}

module_init(dxgdrm_init);
module_exit(dxgdrm_exit);

MODULE_IMPORT_NS("DMA_BUF");
MODULE_DESCRIPTION(DRIVER_DESC);
MODULE_LICENSE("GPL");
