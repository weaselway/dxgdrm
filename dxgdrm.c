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
 * it to Windows. See "Virtual display" below.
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

#include <linux/dma-fence.h>
#include <linux/eventfd.h>
#include <linux/anon_inodes.h>
#include <linux/file.h>
#include <linux/irq_work.h>
#include <linux/kallsyms.h>
#include <linux/kprobes.h>
#include <linux/magic.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/static_call.h>
#include <linux/sync_file.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

#include <linux/dma-buf.h>
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_prime.h>
#include <drm/drm_vblank.h>
#include <drm/drm_vblank_helper.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vma_manager.h>

#include "dxgdrm_drm.h"

/* dxgkrnl's internal headers, from the kernel tree (see the Makefile). */
#include "dxgkrnl.h"
#include "dxgvmbus.h"

#define DRIVER_NAME	"dxgdrm"
#define DRIVER_DESC	"Render node and virtual display for the WSL d3d12 Mesa driver"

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

	/* Whether the connector is connected, and the one mode it offers and
	 * where it sits, see dxgdrm_set_mode_ioctl(). Under frame_lock. */
	bool connected;
	unsigned int mode_width, mode_height, mode_refresh_mhz;
	unsigned int x, y, width_mm, height_mm;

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
 * A dma_fence that signals when an eventfd does.
 *
 * D3D12 reports completion by signalling an eventfd, and that is all the signal
 * we have: there is no dma_fence anywhere in the WSL GPU stack to borrow. But
 * everything downstream wants one -- drm_syncobj will only import a sync_file,
 * and Chromium's explicit-sync path discards the frame outright when the import
 * fails (wayland_surface.cc:444), so "poll works on it" is not good enough.
 *
 * The mechanism is the one KVM's irqfd uses: attach a wait queue entry to the
 * eventfd via vfs_poll() and signal the fence from the wakeup. Nothing here
 * reads the eventfd -- a read would consume the count that Mesa's own waiter is
 * looking for -- so this only ever observes.
 *
 * The fence holds its own reference on the eventfd file, so the caller may close
 * its fd right away. dxgkrnl keeps only the eventfd_ctx, not the file: without
 * our reference, closing the last fd would run eventfd_release(), which wakes
 * us with EPOLLHUP and would signal a fence whose GPU work never finished.
 *
 * Each fence gets its own fence context. They are not ordered with respect to
 * each other, and sync_file_merge()/dma_resv keep only the newest fence per
 * context, so a shared context would let a merged fence signal early.
 *
 * The fence is never signalled from inside the eventfd wakeup: that runs with
 * current->in_eventfd set, and a drm_syncobj eventfd chained off this fence
 * would then hit the recursion check in eventfd_signal() and be dropped. The
 * wakeup queues an irq_work instead.
 */

static unsigned int fence_timeout_ms = 10000;
module_param(fence_timeout_ms, uint, 0644);
MODULE_PARM_DESC(fence_timeout_ms,
		 "Signal an exported fence with -ETIMEDOUT if its eventfd has not fired after this many ms (0 = never)");

static struct workqueue_struct *dxgdrm_wq;

static const char *dxgdrm_fence_get_name(struct dma_fence *fence)
{
	return "dxgdrm";
}

static void dxgdrm_fence_release_work(struct work_struct *work);

struct dxgdrm_fence {
	struct dma_fence	base;
	spinlock_t		lock;
	struct file		*efile;
	wait_queue_head_t	*wqh;
	wait_queue_entry_t	wait;
	poll_table		pt;
	struct irq_work		signal_work;
	struct delayed_work	watchdog;
	struct work_struct	release_work;
};

static void dxgdrm_fence_release(struct dma_fence *fence)
{
	struct dxgdrm_fence *f = container_of(fence, struct dxgdrm_fence, base);

	/* remove_wait_queue(), the *_sync() calls and fput() can all sleep,
	 * and a fence may be put from atomic context. */
	INIT_WORK(&f->release_work, dxgdrm_fence_release_work);
	queue_work(dxgdrm_wq, &f->release_work);
}

static void dxgdrm_fence_release_work(struct work_struct *work)
{
	struct dxgdrm_fence *f =
		container_of(work, struct dxgdrm_fence, release_work);

	/* Unhook first so the wakeup can't queue signal_work again. */
	if (f->wqh)
		remove_wait_queue(f->wqh, &f->wait);
	irq_work_sync(&f->signal_work);
	cancel_delayed_work_sync(&f->watchdog);

	fput(f->efile);

	/* drm_syncobj and dma_resv look at fences under RCU. */
	kfree_rcu(f, base.rcu);

	/* dxgdrm_exit() drains dxgdrm_wq, so this function finishes before
	 * the module text goes away. */
	module_put(THIS_MODULE);
}

static const struct dma_fence_ops dxgdrm_fence_ops = {
	.get_driver_name	= dxgdrm_fence_get_name,
	.get_timeline_name	= dxgdrm_fence_get_name,
	.release		= dxgdrm_fence_release,
};

static void dxgdrm_fence_signal_work(struct irq_work *work)
{
	struct dxgdrm_fence *f =
		container_of(work, struct dxgdrm_fence, signal_work);

	dma_fence_signal(&f->base);
	cancel_delayed_work(&f->watchdog);
}

static void dxgdrm_fence_watchdog(struct work_struct *work)
{
	struct dxgdrm_fence *f =
		container_of(to_delayed_work(work), struct dxgdrm_fence, watchdog);
	unsigned long flags;

	/* A fence that never signals hangs whoever waits on it. Better to
	 * signal it with an error, which consumers can at least see. */
	spin_lock_irqsave(&f->lock, flags);
	if (!dma_fence_is_signaled_locked(&f->base)) {
		dma_fence_set_error(&f->base, -ETIMEDOUT);
		dma_fence_signal_locked(&f->base);
	}
	spin_unlock_irqrestore(&f->lock, flags);
}

static int dxgdrm_fence_wakeup(wait_queue_entry_t *wait, unsigned int mode,
			       int sync, void *key)
{
	struct dxgdrm_fence *f = container_of(wait, struct dxgdrm_fence, wait);
	__poll_t flags = key_to_poll(key);

	/* No EPOLLHUP: that only comes from eventfd_release(), and we hold a
	 * file reference until the fence is gone. */
	if (flags & EPOLLIN)
		irq_work_queue(&f->signal_work);

	return 0;
}

static void dxgdrm_fence_queue_proc(struct file *file, wait_queue_head_t *wqh,
				    poll_table *pt)
{
	struct dxgdrm_fence *f = container_of(pt, struct dxgdrm_fence, pt);

	f->wqh = wqh;
	add_wait_queue(wqh, &f->wait);
}

static int dxgdrm_fence_from_eventfd(struct drm_device *dev, void *data,
				     struct drm_file *file)
{
	struct drm_dxgdrm_fence_from_eventfd *args = data;
	struct dxgdrm_fence *f;
	struct eventfd_ctx *ctx;
	struct sync_file *sync_file;
	struct file *efile;
	__poll_t events;
	int fd, ret;

	if (args->flags || args->pad)
		return -EINVAL;

	/* One lookup for both the ctx and the poll, so the fd can't be swapped
	 * for another file in between. */
	efile = fget(args->eventfd);
	if (!efile)
		return -EBADF;

	/* Reject anything that is not an eventfd up front: vfs_poll() would
	 * happily watch some other pollable fd and produce a fence that signals
	 * on unrelated readability. */
	ctx = eventfd_ctx_fileget(efile);
	if (IS_ERR(ctx)) {
		fput(efile);
		return PTR_ERR(ctx);
	}
	eventfd_ctx_put(ctx);

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f) {
		fput(efile);
		return -ENOMEM;
	}

	/* Dropped by dxgdrm_fence_release_work(). Can't fail: we are running
	 * this module's ioctl. */
	__module_get(THIS_MODULE);

	/* Our efile reference now belongs to the fence. */
	f->efile = efile;
	spin_lock_init(&f->lock);
	dma_fence_init(&f->base, &dxgdrm_fence_ops, &f->lock,
		       dma_fence_context_alloc(1), 1);

	init_irq_work(&f->signal_work, dxgdrm_fence_signal_work);
	INIT_DELAYED_WORK(&f->watchdog, dxgdrm_fence_watchdog);
	init_waitqueue_func_entry(&f->wait, dxgdrm_fence_wakeup);
	init_poll_funcptr(&f->pt, dxgdrm_fence_queue_proc);

	/* Queues f->wait on the eventfd's wait queue as a side effect, and
	 * reports whether it is signalled already. */
	events = vfs_poll(efile, &f->pt);

	sync_file = sync_file_create(&f->base);
	if (!sync_file) {
		ret = -ENOMEM;
		goto err_put_fence;
	}

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0) {
		ret = fd;
		goto err_put_file;
	}

	/* Only now that nothing can fail: if the eventfd was already signalled
	 * the wakeup never comes, so settle the fence by hand. */
	if (events & EPOLLIN)
		dma_fence_signal(&f->base);
	else if (fence_timeout_ms)
		queue_delayed_work(dxgdrm_wq, &f->watchdog,
				   msecs_to_jiffies(fence_timeout_ms));

	fd_install(fd, sync_file->file);
	dma_fence_put(&f->base);

	args->fd = fd;
	return 0;

err_put_file:
	fput(sync_file->file);
err_put_fence:
	dma_fence_put(&f->base);
	return ret;
}

/*
 * GEM objects.
 *
 * Either a wrapped D3D12 shared handle (@shared) or a dumb buffer (@vaddr),
 * never both.
 */

/* A shared handle has no size the kernel could know. The framebuffer helper
 * checks the object against the framebuffer's size, so claim one that is
 * large enough for any mode this device accepts. Nothing maps these. */
#define DXGDRM_SHARED_SIZE	SZ_1G
#define DXGDRM_DUMB_MAX_SIZE	SZ_256M

struct dxgdrm_gem {
	struct drm_gem_object base;
	struct file *shared;
	void *vaddr;
	/* For the presenter's import cache. */
	u64 id;
};

#define to_dxgdrm_gem(obj) container_of(obj, struct dxgdrm_gem, base)

static atomic64_t dxgdrm_buffer_ids;

static void dxgdrm_gem_free(struct drm_gem_object *obj)
{
	struct dxgdrm_gem *gem = to_dxgdrm_gem(obj);

	if (gem->shared)
		fput(gem->shared);
	vfree(gem->vaddr);
	drm_gem_object_release(obj);
	kfree(gem);
}

static vm_fault_t dxgdrm_gem_fault(struct vm_fault *vmf)
{
	struct dxgdrm_gem *gem = to_dxgdrm_gem(vmf->vma->vm_private_data);
	struct page *page;

	if (vmf->pgoff >= gem->base.size >> PAGE_SHIFT)
		return VM_FAULT_SIGBUS;

	page = vmalloc_to_page(gem->vaddr + (vmf->pgoff << PAGE_SHIFT));
	if (!page)
		return VM_FAULT_SIGBUS;

	get_page(page);
	vmf->page = page;
	return 0;
}

static const struct vm_operations_struct dxgdrm_gem_vm_ops = {
	.fault	= dxgdrm_gem_fault,
	.open	= drm_gem_vm_open,
	.close	= drm_gem_vm_close,
};

static int dxgdrm_gem_mmap(struct drm_gem_object *obj,
			   struct vm_area_struct *vma)
{
	struct dxgdrm_gem *gem = to_dxgdrm_gem(obj);

	if (!gem->vaddr)
		return -ENODEV;

	/* Drop the fake offset, so the fault handler sees page indices. */
	vma->vm_pgoff -= drm_vma_node_start(&obj->vma_node);
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	return 0;
}

/* Nothing here has pages: a shared handle is opaque and dumb buffers are
 * vmalloc memory. Saying so keeps drm_gem_map_dma_buf() from WARNing when
 * another device attaches to one of our dma-bufs. */
static struct sg_table *dxgdrm_gem_get_sg_table(struct drm_gem_object *obj)
{
	return ERR_PTR(-EOPNOTSUPP);
}

static const struct drm_gem_object_funcs dxgdrm_gem_funcs = {
	.free	= dxgdrm_gem_free,
	.get_sg_table = dxgdrm_gem_get_sg_table,
	.mmap	= dxgdrm_gem_mmap,
	.vm_ops	= &dxgdrm_gem_vm_ops,
};

static struct dxgdrm_gem *dxgdrm_gem_create(struct drm_device *dev, size_t size)
{
	struct dxgdrm_gem *gem;

	gem = kzalloc(sizeof(*gem), GFP_KERNEL);
	if (!gem)
		return NULL;

	gem->base.funcs = &dxgdrm_gem_funcs;
	gem->id = atomic64_inc_return(&dxgdrm_buffer_ids);
	drm_gem_private_object_init(dev, &gem->base, size);
	return gem;
}

static int dxgdrm_dumb_create(struct drm_file *file, struct drm_device *dev,
			      struct drm_mode_create_dumb *args)
{
	struct dxgdrm_gem *gem;
	u64 pitch, size;
	int ret;

	pitch = DIV_ROUND_UP((u64)args->width * args->bpp, 8);
	size = PAGE_ALIGN(pitch * args->height);
	if (!size || size > DXGDRM_DUMB_MAX_SIZE)
		return -EINVAL;

	gem = dxgdrm_gem_create(dev, size);
	if (!gem)
		return -ENOMEM;

	gem->vaddr = vzalloc(size);
	if (!gem->vaddr) {
		ret = -ENOMEM;
		goto out;
	}

	ret = drm_gem_handle_create(file, &gem->base, &args->handle);
	if (!ret) {
		args->pitch = pitch;
		args->size = size;
	}
out:
	/* The handle holds the reference now, or nothing does. */
	drm_gem_object_put(&gem->base);
	return ret;
}

/*
 * PRIME import that also takes D3D12 shared handles.
 *
 * A compositor makes a framebuffer by exporting its buffer and importing the
 * fd here (KWin does exactly that; mutter asks gbm for the handle, and Mesa
 * does the import on its behalf). With d3d12 that fd is a shared handle from
 * dxgkrnl, which dma_buf_get() rejects. dxgkrnl exports no symbol to identify
 * its files, but they are anon_inode files named "dxgresource" (get_object_fd()
 * in drivers/hv/dxgkrnl/ioctl.c), and only those are accepted. Taking any file
 * would let a client wrap something that holds a reference back to us, such as
 * its own fd of this device, and the pair would never be freed. The presenter
 * still finds out whether the resource opens when it tries.
 *
 * Every import makes a new object and handle. That is deliberate: a compositor
 * closes the handle once it has its framebuffer, and with core PRIME's
 * one-handle-per-buffer rule that would close Mesa's handle for the same
 * buffer along with it.
 */
static bool dxgdrm_is_shared_resource(struct file *file)
{
	return file->f_path.mnt->mnt_sb->s_magic == ANON_INODE_FS_MAGIC &&
	       !strcmp(file->f_path.dentry->d_name.name, "dxgresource");
}

static int dxgdrm_prime_fd_to_handle(struct drm_device *dev,
				     struct drm_file *file_priv, int prime_fd,
				     uint32_t *handle)
{
	struct dma_buf *dmabuf;
	struct dxgdrm_gem *gem;
	struct file *shared;
	int ret;

	dmabuf = dma_buf_get(prime_fd);
	if (!IS_ERR(dmabuf)) {
		dma_buf_put(dmabuf);
		return drm_gem_prime_fd_to_handle(dev, file_priv, prime_fd,
						  handle);
	}

	shared = fget(prime_fd);
	if (!shared)
		return -EBADF;
	if (!dxgdrm_is_shared_resource(shared)) {
		fput(shared);
		return -EINVAL;
	}

	gem = dxgdrm_gem_create(dev, DXGDRM_SHARED_SIZE);
	if (!gem) {
		fput(shared);
		return -ENOMEM;
	}
	gem->shared = shared;

	ret = drm_gem_handle_create(file_priv, &gem->base, handle);
	drm_gem_object_put(&gem->base);
	return ret;
}

/*
 * Such an object exports as a real dma-buf through core PRIME, so a producer
 * can put its fences in the reservation object and a compositor can poll for
 * them. A D3D12 device cannot open that dma-buf, though; this gives the
 * importer the shared handle inside. It takes fds, not GEM handles, so it
 * never touches a handle the caller's compositor holds for the same object.
 */
static int dxgdrm_dmabuf_to_shared_ioctl(struct drm_device *dev, void *data,
					 struct drm_file *file)
{
	struct drm_dxgdrm_dmabuf_to_shared *args = data;
	struct drm_gem_object *obj;
	struct dma_buf *dmabuf;
	struct dxgdrm_gem *gem;
	int fd;

	dmabuf = dma_buf_get(args->dmabuf_fd);
	if (IS_ERR(dmabuf))
		return -EINVAL;

	/* Our own dma-buf gives back its object; we have no
	 * gem_prime_import_sg_table, so anything else is -EINVAL. */
	obj = drm_gem_prime_import(dev, dmabuf);
	dma_buf_put(dmabuf);
	if (IS_ERR(obj))
		return -EINVAL;

	gem = to_dxgdrm_gem(obj);
	if (!gem->shared) {
		fd = -EINVAL;
		goto out;
	}

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		goto out;
	fd_install(fd, get_file(gem->shared));
	args->shared_fd = fd;
out:
	drm_gem_object_put(obj);
	return fd < 0 ? fd : 0;
}

/*
 * Host resources.
 *
 * A Windows process can give a D3D shared resource to the VM with
 * D3DKMTDuplicateHandle, at Medium integrity, with no elevation. The
 * Windows dxgkrnl sends DXGK_VMBCOMMAND_DUPLICATEHANDLE_HOST (5) on the global
 * VMBus channel and waits up to 5 s for a COMPLETETRANSACTION reply. Its
 * 64-bit payload is what the Windows caller gets back as the handle. The
 * Linux dxgkrnl does not know command 5: it logs "unexpected host message"
 * and never replies, so the call fails after 5 s.
 *
 * So this module sees each packet of the channel right before dxgkrnl does,
 * through return probes on the VMBus packet iterator. It copies each command
 * 5 to a work item and turns dxgkrnl's copy of the packet into a
 * SENDWNFNOTIFICATION, which dxgkrnl ignores. The work item builds a
 * dxgsharedresource the way dxgkrnl's own open-by-NT-handle path would, wraps
 * it in a "dxgresource" file with dxgkrnl's file operations, and replies with
 * a random token for it. The token reaches a Linux process by other means
 * (the viewer sends it over RDP), which trades it for an fd with
 * DXGDRM_CLAIM_HOST_RESOURCE. To everything on Linux that fd is a shared
 * handle like the ones dxgkrnl makes.
 *
 * dxgkrnl is built into the kernel and exports none of this, so its symbols
 * come from kallsyms. If anything is missing, host sharing stays off and the
 * rest of the module works as before.
 *
 * The packet layout was found by disassembling the Windows dxgkrnl.sys; see
 * docs/adr/0024-resources-shared-by-the-host.md.
 */

#define DXGDRM_DUPLICATEHANDLE_HOST	5
#define DXGDRM_HOST_SLOTS		32
#define DXGDRM_HOST_TTL			(10 * HZ)
#define DXGDRM_HOST_MAX_PACKET		SZ_64K

/* Command 5, host to VM. Followed by the resource's private data, its
 * runtime data, and per allocation a dxgdrm_host_alloc and its private
 * data. */
struct dxgdrm_host_dup {
	struct dxgkvmb_command_host_to_vm hdr;
	struct winluid host_adapter_luid;
	u64 transaction_id;
	u64 target_process;
	u32 desired_access;
	u32 host_shared_handle;
	u32 host_keyed_mutex_handle;
	u32 host_sync_object_handle;
	u32 resource_priv_data_size;
	u32 runtime_data_size;
	u32 num_allocations;
	u32 pad0;
	u32 shared_res_flags;
	u32 runtime_data_size2;
	u32 resource_priv_data_size2;
} __packed;

struct dxgdrm_host_alloc {
	u32 alloc_flags;
	u32 priv_data_size;
	u8 describe_alloc[0x30];
} __packed;

/* COMPLETETRANSACTION, VM to host. */
struct dxgdrm_host_complete {
	struct dxgkvmb_command_vm_to_host hdr;
	s32 status;
	u32 pad;
	u64 transaction_id;
	u32 data_size;
	u32 pad2;
	u64 token;
} __packed;

/* dxgvmb_ext_header, which dxgkrnl keeps in dxgvmbus.c. */
struct dxgdrm_host_ext_header {
	u32 command_offset;
	u32 reserved;
	struct winluid vgpu_luid;
};

struct dxgdrm_host_work {
	struct work_struct work;
	u32 len;
	u8 data[];
};

struct dxgdrm_host_slot {
	u64 token;
	struct file *file;
	unsigned long expires;
};

/*
 * The functions found through kallsyms are called through static calls, not
 * function pointers. With kernel IBT an indirect call must land on an ENDBR
 * instruction. objtool removes it from functions whose address the kernel
 * never takes, and the kprobe gives kallsyms_lookup_name's address past it.
 * A static call patches in a direct jump, which IBT does not check.
 */
DEFINE_STATIC_CALL_NULL(dxgdrm_lookup, kallsyms_lookup_name);
DEFINE_STATIC_CALL_NULL(dxgdrm_sr_create, dxgsharedresource_create);
DEFINE_STATIC_CALL_NULL(dxgdrm_sr_destroy, dxgsharedresource_destroy);
DEFINE_STATIC_CALL_NULL(dxgdrm_send_sync_msg, dxgvmb_send_sync_msg);
DEFINE_STATIC_CALL_NULL(dxgdrm_channel_lock, dxgglobal_acquire_channel_lock);
DEFINE_STATIC_CALL_NULL(dxgdrm_channel_unlock, dxgglobal_release_channel_lock);
DEFINE_STATIC_CALL_NULL(dxgdrm_adapters_lock, dxgglobal_acquire_adapter_list_lock);
DEFINE_STATIC_CALL_NULL(dxgdrm_adapters_unlock, dxgglobal_release_adapter_list_lock);

/* Points a static call at a kallsyms symbol; zero if there is none. */
#define dxgdrm_host_bind(call, sym) ({				\
	unsigned long __a = static_call(dxgdrm_lookup)(sym);		\
	if (__a)							\
		static_call_update(call, (void *)__a);			\
	__a; })

/* kref_put() calls the release function indirectly, so it gets ours. */
static void dxgdrm_host_sr_release(struct kref *kref)
{
	static_call(dxgdrm_sr_destroy)(kref);
}

static struct {
	struct dxgdriver *drv;
	const struct file_operations *resource_fops;

	struct vmbus_channel *channel;

	struct mutex lock;
	struct dxgdrm_host_slot slots[DXGDRM_HOST_SLOTS];
} host = {
	.lock = __MUTEX_INITIALIZER(host.lock),
};

static void dxgdrm_host_complete(u64 transaction_id, s32 status, u64 token)
{
	struct dxgglobal *g = host.drv->dxgglobal;
	struct {
		struct dxgdrm_host_ext_header ext;
		struct dxgdrm_host_complete cmd;
	} __packed msg = {};
	struct dxgdrm_host_complete *cmd = &msg.cmd;
	struct ntstatus result = {};
	void *buf = cmd;
	u32 size = sizeof(*cmd);
	int ret;

	if (g->vmbus_ver >= DXGK_VMBUS_INTERFACE_VERSION) {
		msg.ext.command_offset = sizeof(msg.ext);
		buf = &msg;
		size = sizeof(msg);
	}
	cmd->hdr.channel_type = DXGKVMB_VM_TO_HOST;
	cmd->hdr.command_type = DXGK_VMBCOMMAND_COMPLETETRANSACTION;
	cmd->status = status;
	cmd->transaction_id = transaction_id;
	cmd->data_size = sizeof(cmd->token);
	cmd->token = token;

	ret = static_call(dxgdrm_channel_lock)();
	if (ret < 0)
		return;
	ret = static_call(dxgdrm_send_sync_msg)(&g->channel, buf, size,
						&result, sizeof(result));
	static_call(dxgdrm_channel_unlock)();
	if (ret < 0 || result.v)
		pr_warn("dxgdrm: host share reply failed: %d, 0x%x\n", ret,
			result.v);
}

/* Takes out the slots whose time is up; the caller fputs them, outside
 * host.lock. Called with host.lock held. */
static unsigned int dxgdrm_host_expire(struct file **expired)
{
	unsigned int i, n = 0;

	for (i = 0; i < DXGDRM_HOST_SLOTS; i++) {
		struct dxgdrm_host_slot *s = &host.slots[i];

		if (s->file && time_after(jiffies, s->expires)) {
			expired[n++] = s->file;
			s->file = NULL;
		}
	}
	return n;
}

static void dxgdrm_host_put_files(struct file **files, unsigned int n)
{
	while (n--)
		fput(files[n]);
}

/* Drops the slots nobody claimed in time, and runs again while any are
 * left, so that a texture does not wait for the next share to be freed. */
static void dxgdrm_host_reap(struct work_struct *work)
{
	struct file *expired[DXGDRM_HOST_SLOTS];
	unsigned long next = 0;
	bool pending = false;
	unsigned int i, n;

	mutex_lock(&host.lock);
	n = dxgdrm_host_expire(expired);
	for (i = 0; i < DXGDRM_HOST_SLOTS; i++) {
		struct dxgdrm_host_slot *s = &host.slots[i];

		if (s->file && (!pending || time_before(s->expires, next))) {
			next = s->expires;
			pending = true;
		}
	}
	mutex_unlock(&host.lock);
	dxgdrm_host_put_files(expired, n);

	if (pending)
		schedule_delayed_work(to_delayed_work(work),
				      max_t(long, next - jiffies, 0) + 1);
}

static DECLARE_DELAYED_WORK(dxgdrm_host_reaper, dxgdrm_host_reap);

/* Returns the token, or 0 if all slots are taken. Consumes @file. */
static u64 dxgdrm_host_add(struct file *file)
{
	struct file *expired[DXGDRM_HOST_SLOTS];
	unsigned int i, n;
	u64 token;

	do
		token = get_random_u64();
	while (!token);

	mutex_lock(&host.lock);
	n = dxgdrm_host_expire(expired);
	for (i = 0; i < DXGDRM_HOST_SLOTS; i++) {
		struct dxgdrm_host_slot *s = &host.slots[i];

		if (!s->file) {
			s->token = token;
			s->file = file;
			s->expires = jiffies + DXGDRM_HOST_TTL;
			file = NULL;
			break;
		}
	}
	mutex_unlock(&host.lock);

	dxgdrm_host_put_files(expired, n);
	if (file) {
		fput(file);
		return 0;
	}
	/* A no-op while the reaper is queued for an earlier slot. */
	schedule_delayed_work(&dxgdrm_host_reaper, DXGDRM_HOST_TTL + 1);
	return token;
}

/* dxgsharedresource_destroy() vfree()s what it holds. */
static void *dxgdrm_vdup(const void *src, size_t len)
{
	void *p = vmalloc(len);

	if (p)
		memcpy(p, src, len);
	return p;
}

/* Copies the data after the packet header into @sr. Called with the adapter
 * list lock held, which keeps @sr->adapter alive. */
static s32 dxgdrm_host_fill(struct dxgsharedresource *sr,
			    const struct dxgdrm_host_dup *pkt, u32 len)
{
	const u8 *p = (const u8 *)(pkt + 1), *end = (const u8 *)pkt + len;
	size_t alloc_priv = 0;
	const u8 *allocs;
	u8 *dst;
	u32 i;

	if (pkt->resource_priv_data_size > end - p ||
	    pkt->runtime_data_size > end - p - pkt->resource_priv_data_size)
		return STATUS_INVALID_PARAMETER;

	/* Size the allocations' private data first. */
	allocs = p + pkt->resource_priv_data_size + pkt->runtime_data_size;
	for (i = 0, dst = (u8 *)allocs; i < pkt->num_allocations; i++) {
		const struct dxgdrm_host_alloc *a = (const void *)dst;

		if (sizeof(*a) > end - dst ||
		    a->priv_data_size > end - dst - sizeof(*a))
			return STATUS_INVALID_PARAMETER;
		alloc_priv += a->priv_data_size;
		dst += sizeof(*a) + a->priv_data_size;
	}

	sr->host_shared_handle_nt.v = pkt->host_shared_handle;
	sr->host_shared_handle_nt_reference = 1;
	sr->sealed = 1;
	sr->resource_private_data_size = pkt->resource_priv_data_size;
	sr->runtime_private_data_size = pkt->runtime_data_size;
	sr->allocation_count = pkt->num_allocations;
	sr->alloc_private_data_size = alloc_priv;

	if (pkt->resource_priv_data_size) {
		sr->resource_private_data =
			dxgdrm_vdup(p, pkt->resource_priv_data_size);
		if (!sr->resource_private_data)
			return STATUS_NO_MEMORY;
		p += pkt->resource_priv_data_size;
	}
	if (pkt->runtime_data_size) {
		sr->runtime_private_data = dxgdrm_vdup(p, pkt->runtime_data_size);
		if (!sr->runtime_private_data)
			return STATUS_NO_MEMORY;
		p += pkt->runtime_data_size;
	}
	if (!pkt->num_allocations)
		return 0;

	sr->alloc_info = vzalloc(array_size(pkt->num_allocations,
					    sizeof(*sr->alloc_info)));
	if (!sr->alloc_info)
		return STATUS_NO_MEMORY;
	if (alloc_priv) {
		sr->alloc_private_data = vzalloc(alloc_priv);
		if (!sr->alloc_private_data)
			return STATUS_NO_MEMORY;
	}
	for (i = 0, dst = sr->alloc_private_data; i < pkt->num_allocations; i++) {
		const struct dxgdrm_host_alloc *a = (const void *)p;

		p += sizeof(*a);
		sr->alloc_info[i].private_data_size = a->priv_data_size;
		memcpy(dst, p, a->priv_data_size);
		dst += a->priv_data_size;
		p += a->priv_data_size;
	}
	return 0;
}

static void dxgdrm_host_work(struct work_struct *work)
{
	struct dxgdrm_host_work *w =
		container_of(work, struct dxgdrm_host_work, work);
	const struct dxgdrm_host_dup *pkt = (const void *)w->data;
	struct dxgglobal *g = host.drv->dxgglobal;
	struct dxgsharedresource *sr = NULL;
	struct dxgadapter *adapter;
	struct file *file = NULL;
	s32 status = STATUS_INVALID_PARAMETER;
	u64 token = 0;

	if (w->len < sizeof(*pkt))
		goto out;

	static_call(dxgdrm_adapters_lock)(DXGLOCK_SHARED);
	list_for_each_entry(adapter, &g->adapter_list_head, adapter_list_entry) {
		if (adapter->host_adapter_luid.a != pkt->host_adapter_luid.a ||
		    adapter->host_adapter_luid.b != pkt->host_adapter_luid.b)
			continue;

		sr = static_call(dxgdrm_sr_create)(adapter);
		if (!sr) {
			status = STATUS_NO_MEMORY;
			break;
		}
		status = dxgdrm_host_fill(sr, pkt, w->len);
		break;
	}
	static_call(dxgdrm_adapters_unlock)(DXGLOCK_SHARED);

	if (!sr) {
		pr_warn("dxgdrm: host shared a resource of an unknown adapter %x:%x\n",
			pkt->host_adapter_luid.b, pkt->host_adapter_luid.a);
		goto out;
	}
	if (status)
		goto out;

	/* The file takes over our reference on sr. */
	file = anon_inode_getfile("dxgresource", host.resource_fops, sr, 0);
	if (IS_ERR(file)) {
		status = STATUS_NO_MEMORY;
		goto out;
	}
	sr = NULL;

	token = dxgdrm_host_add(file);
	if (!token)
		status = STATUS_NO_MEMORY;
out:
	if (sr)
		kref_put(&sr->sresource_kref, dxgdrm_host_sr_release);
	if (w->len >= sizeof(*pkt))
		dxgdrm_host_complete(pkt->transaction_id, status, token);
	kfree(w);
}

/*
 * dxgkrnl reads the global channel with foreach_vmbus_pkt(), which gets each
 * packet from hv_pkt_iter_first() or __hv_pkt_iter_next(). Both return a
 * private copy of the packet (up to the channel's 128 KiB max_pkt_size), so
 * a return probe on each sees the packet right before dxgkrnl does and can
 * change the copy. __hv_pkt_iter_next() ends in hv_pkt_iter_first(), so a
 * packet may pass both probes; the second sees it rewritten and skips it.
 */
static int dxgdrm_host_entry(struct kretprobe_instance *ri,
			     struct pt_regs *regs)
{
	/* Non-zero skips the return probe, for every other channel. */
	return (void *)regs_get_kernel_argument(regs, 0) != host.channel;
}

static int dxgdrm_host_packet(struct kretprobe_instance *ri,
			      struct pt_regs *regs)
{
	struct vmpacket_descriptor *desc = (void *)regs_return_value(regs);
	struct dxgkvmb_command_host_to_vm *hdr;
	struct dxgdrm_host_work *w;
	u32 len, offset;

	if (!desc)
		return 0;
	len = desc->len8 << 3;
	offset = desc->offset8 << 3;
	hdr = (void *)desc + offset;
	if (desc->type != VM_PKT_DATA_INBAND || offset > len ||
	    len - offset < sizeof(*hdr) ||
	    hdr->command_type != DXGDRM_DUPLICATEHANDLE_HOST ||
	    len - offset > DXGDRM_HOST_MAX_PACKET)
		return 0;

	w = kmalloc(struct_size(w, data, len - offset), GFP_ATOMIC);
	if (w) {
		INIT_WORK(&w->work, dxgdrm_host_work);
		w->len = len - offset;
		memcpy(w->data, hdr, w->len);
		queue_work(dxgdrm_wq, &w->work);
	}
	hdr->command_type = DXGK_VMBCOMMAND_SENDWNFNOTIFICATION;
	return 0;
}

static struct kretprobe dxgdrm_host_first = {
	.kp.symbol_name = "hv_pkt_iter_first",
	.entry_handler = dxgdrm_host_entry,
	.handler = dxgdrm_host_packet,
};

static struct kretprobe dxgdrm_host_next = {
	.kp.symbol_name = "__hv_pkt_iter_next",
	.entry_handler = dxgdrm_host_entry,
	.handler = dxgdrm_host_packet,
};

static struct kretprobe *dxgdrm_host_probes[] = {
	&dxgdrm_host_first,
	&dxgdrm_host_next,
};

static void dxgdrm_host_init(void)
{
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };
	struct dxgglobal *g;

	if (register_kprobe(&kp) < 0) {
		pr_info("dxgdrm: no kprobes, host sharing is off\n");
		return;
	}
	static_call_update(dxgdrm_lookup, (void *)kp.addr);
	unregister_kprobe(&kp);

	host.drv = (void *)static_call(dxgdrm_lookup)("dxgdrv");
	host.resource_fops = (void *)static_call(dxgdrm_lookup)("dxg_resource_fops");

	/* The calls stay unused unless all are bound and the probes are in. */
	if (!host.drv || !host.resource_fops ||
	    !dxgdrm_host_bind(dxgdrm_sr_create, "dxgsharedresource_create") ||
	    !dxgdrm_host_bind(dxgdrm_sr_destroy, "dxgsharedresource_destroy") ||
	    !dxgdrm_host_bind(dxgdrm_send_sync_msg, "dxgvmb_send_sync_msg") ||
	    !dxgdrm_host_bind(dxgdrm_channel_lock, "dxgglobal_acquire_channel_lock") ||
	    !dxgdrm_host_bind(dxgdrm_channel_unlock, "dxgglobal_release_channel_lock") ||
	    !dxgdrm_host_bind(dxgdrm_adapters_lock, "dxgglobal_acquire_adapter_list_lock") ||
	    !dxgdrm_host_bind(dxgdrm_adapters_unlock, "dxgglobal_release_adapter_list_lock")) {
		pr_info("dxgdrm: dxgkrnl symbols missing, host sharing is off\n");
		return;
	}

	/* shortcut: the channel is set up long before udev loads us; if it
	 * is not, sharing stays off until the module is reloaded. */
	g = host.drv->dxgglobal;
	if (!g || !g->global_channel_initialized || !g->channel.channel) {
		pr_info("dxgdrm: dxgkrnl channel not ready, host sharing is off\n");
		return;
	}

	host.channel = g->channel.channel;
	if (register_kretprobes(dxgdrm_host_probes,
				ARRAY_SIZE(dxgdrm_host_probes)) < 0) {
		pr_info("dxgdrm: cannot probe the VMBus ring, host sharing is off\n");
		host.channel = NULL;
	}
}

/* Before dxgdrm_wq is destroyed, which runs the work items left. */
static void dxgdrm_host_unhook(void)
{
	if (!host.channel)
		return;
	/* Waits for handlers still running. */
	unregister_kretprobes(dxgdrm_host_probes, ARRAY_SIZE(dxgdrm_host_probes));
}

/* After the work items are done. */
static void dxgdrm_host_exit(void)
{
	unsigned int i;

	/* Nothing adds slots any more; the reaper may still re-arm itself. */
	cancel_delayed_work_sync(&dxgdrm_host_reaper);
	for (i = 0; i < DXGDRM_HOST_SLOTS; i++) {
		if (host.slots[i].file)
			fput(host.slots[i].file);
	}
}

static int dxgdrm_claim_host_resource_ioctl(struct drm_device *dev,
					    void *data, struct drm_file *file)
{
	struct drm_dxgdrm_claim_host_resource *args = data;
	struct file *expired[DXGDRM_HOST_SLOTS];
	struct file *shared = NULL;
	unsigned int i, n;
	int fd;

	if (args->pad)
		return -EINVAL;
	if (!host.channel)
		return -ENODEV;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;

	mutex_lock(&host.lock);
	n = dxgdrm_host_expire(expired);
	for (i = 0; args->token && i < DXGDRM_HOST_SLOTS; i++) {
		struct dxgdrm_host_slot *s = &host.slots[i];

		if (s->file && s->token == args->token) {
			shared = s->file;
			s->file = NULL;
			break;
		}
	}
	mutex_unlock(&host.lock);
	dxgdrm_host_put_files(expired, n);

	if (!shared) {
		put_unused_fd(fd);
		return -ENOENT;
	}
	fd_install(fd, shared);
	args->fd = fd;
	return 0;
}

/* The host adapter of a shared handle, or 0 for an unknown file. */
static void dxgdrm_shared_luid(struct file *shared, u32 *low, s32 *high)
{
	struct dxgsharedresource *sr;

	*low = 0;
	*high = 0;
	if (!host.resource_fops || shared->f_op != host.resource_fops)
		return;
	sr = shared->private_data;
	*low = sr->adapter->host_adapter_luid.a;
	*high = sr->adapter->host_adapter_luid.b;
}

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

static unsigned int width = 1920;
module_param(width, uint, 0444);
MODULE_PARM_DESC(width, "Width of the first output's mode until a presenter sets one");

static unsigned int height = 1080;
module_param(height, uint, 0444);
MODULE_PARM_DESC(height, "Height of the first output's mode until a presenter sets one");

static unsigned int refresh = 60;
module_param(refresh, uint, 0444);
MODULE_PARM_DESC(refresh, "Refresh rate in Hz of the outputs' modes until a presenter sets one");

static unsigned int flip_timeout_ms = 100;
module_param(flip_timeout_ms, uint, 0644);
MODULE_PARM_DESC(flip_timeout_ms,
		 "Complete a page flip after this many ms if the presenter has not acknowledged the frame (0 = do not wait for it)");

#define DXGDRM_MAX_DIMENSION	8192
#define DXGDRM_MAX_REFRESH_MHZ	1000000
/* Where an output may sit in the layout: far enough for every output side by side. */
#define DXGDRM_MAX_POSITION	(DXGDRM_MAX_DIMENSION * DXGDRM_MAX_OUTPUTS)

static unsigned int dxgdrm_default_refresh_mhz(void)
{
	return clamp(refresh, 1U, DXGDRM_MAX_REFRESH_MHZ / 1000) * 1000;
}

#define DXGDRM_CURSOR_SIZE	256

static const u32 dxgdrm_primary_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
};

static const u32 dxgdrm_cursor_formats[] = {
	DRM_FORMAT_ARGB8888,
};

#define crtc_to_output(c) container_of(c, struct dxgdrm_output, crtc)
#define connector_to_output(c) container_of(c, struct dxgdrm_output, connector)

static struct dxgdrm_output *dxgdrm_output(struct drm_device *dev, u32 index)
{
	if (index >= DXGDRM_MAX_OUTPUTS)
		return NULL;
	return &to_dxgdrm(dev)->outputs[index];
}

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
	 * framebuffers have no .dirty); neither mutter nor KWin uses it. */
	mutex_lock(&dxg->frame_lock);
	if (dxg->master && !dxg->owned) {
		/* The master's first commit, maybe of the frame it left up
		 * before a VT switch: the presenter has to hear of it. */
		dxg->owned = true;
		dxgdrm_bump_all_locked(dxg);
		wake_up_interruptible_all(&dxg->frame_wq);
	}
	if (fb && fb == out->primary_fb &&
	    !drm_plane_get_damage_clips_count(new_state)) {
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
static void dxgdrm_release_flip_locked(struct dxgdrm_output *out, u64 seq)
{
	if (!out->held_event || out->held_seq > seq)
		return;

	dxgdrm_complete_flip_locked(&out->crtc, out->held_event);
	out->held_event = NULL;
	timer_delete(&out->flip_timer);
}

static void dxgdrm_flip_timeout(struct timer_list *timer)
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
	struct dxgdrm_output *out = crtc_to_output(crtc);
	struct drm_pending_vblank_event *event = crtc->state->event;
	u64 flip_seq = out->flip_seq;

	out->flip_seq = 0;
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
 * and its timestamp (expiry minus interval) moves with it. At most a quarter
 * of a frame per vblank, so the vblank core still counts one vblank per tick.
 *
 * @vblank_anchor remembers the next vblank, so that the vblank keeps its phase
 * when it is turned off and on again, see dxgdrm_crtc_enable_vblank().
 */
static bool dxgdrm_crtc_handle_vblank_timeout(struct drm_crtc *crtc)
{
	struct dxgdrm_output *out = crtc_to_output(crtc);
	struct drm_vblank_crtc *vblank = drm_crtc_vblank_crtc(crtc);
	struct hrtimer *timer = &vblank->vblank_timer.timer;
	s64 max = vblank->framedur_ns / 4;
	s64 pending = atomic64_read(&out->vblank_shift_ns);
	s64 shift;

	if (!drm_crtc_handle_vblank(crtc))
		return false;

	do {
		shift = clamp(pending, -max, max);
	} while (!atomic64_try_cmpxchg(&out->vblank_shift_ns, &pending,
				       pending - shift));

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
 * Also sets the physical size and the suggested position, which a compositor
 * reads after probing. Runs with mode_config.mutex held.
 */
static int dxgdrm_connector_get_modes(struct drm_connector *connector)
{
	struct drm_device *dev = connector->dev;
	struct dxgdrm_device *dxg = to_dxgdrm(dev);
	struct dxgdrm_output *out = connector_to_output(connector);
	struct drm_display_mode *mode;
	unsigned int w, h, mhz, x, y;

	mutex_lock(&dxg->frame_lock);
	w = out->mode_width;
	h = out->mode_height;
	mhz = out->mode_refresh_mhz;
	x = out->x;
	y = out->y;
	connector->display_info.width_mm = out->width_mm;
	connector->display_info.height_mm = out->height_mm;
	mutex_unlock(&dxg->frame_lock);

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

	drm_object_attach_property(&out->connector.base,
				   dxg->hotplug_mode_update, 1);
	drm_object_attach_property(&out->connector.base,
				   dev->mode_config.suggested_x_property, 0);
	drm_object_attach_property(&out->connector.base,
				   dev->mode_config.suggested_y_property, 0);
	return 0;
}

static int dxgdrm_modeset_init(struct dxgdrm_device *dxg)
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
static void dxgdrm_master_set(struct drm_device *dev, struct drm_file *file,
			      bool from_open)
{
	struct dxgdrm_device *dxg = to_dxgdrm(dev);

	mutex_lock(&dxg->frame_lock);
	dxg->master = true;
	mutex_unlock(&dxg->frame_lock);
}

static void dxgdrm_master_drop(struct drm_device *dev, struct drm_file *file)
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

/*
 * The presenter's side.
 *
 * The presenter's ioctls are allowed on the render node, so anything that can
 * render can also read the screen, see docs/adr/0014. Closing that needs a
 * node or a capability of its own.
 */

/* What poll() needs to know about an open file: the outputs it has called
 * DXGDRM_GET_FRAME for, and the sequence number that call last left it with
 * for each. */
struct dxgdrm_file {
	unsigned long presenting;	/* bit i: output i */
	u64 seen_seq[DXGDRM_MAX_OUTPUTS];
};
static_assert(DXGDRM_MAX_OUTPUTS <= BITS_PER_LONG);

static int dxgdrm_open(struct drm_device *dev, struct drm_file *file)
{
	struct dxgdrm_file *priv = kzalloc(sizeof(*priv), GFP_KERNEL);

	if (!priv)
		return -ENOMEM;
	file->driver_priv = priv;
	return 0;
}

static void dxgdrm_postclose(struct drm_device *dev, struct drm_file *file)
{
	struct dxgdrm_device *dxg = to_dxgdrm(dev);
	struct dxgdrm_file *priv = file->driver_priv;
	unsigned int i;

	/* Nobody is left to acknowledge the frame a flip is waiting for. */
	for (i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
		struct dxgdrm_output *out = &dxg->outputs[i];

		if (!test_bit(i, &priv->presenting) ||
		    !atomic_dec_and_test(&out->presenters))
			continue;
		spin_lock_irq(&dev->event_lock);
		dxgdrm_release_flip_locked(out, U64_MAX);
		spin_unlock_irq(&dev->event_lock);
	}

	kfree(priv);
	file->driver_priv = NULL;
}

static int dxgdrm_get_frame_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file)
{
	struct dxgdrm_device *dxg = to_dxgdrm(dev);
	struct dxgdrm_file *priv = file->driver_priv;
	struct drm_dxgdrm_get_frame *args = data;
	struct dxgdrm_output *out = dxgdrm_output(dev, args->output);
	struct drm_framebuffer *fb;
	u64 seen = args->seq;
	long timeout = MAX_SCHEDULE_TIMEOUT;
	long ret;
	int fd = -1, cursor_fd = -1;
	u32 index;

	if (!out || (args->flags & ~DXGDRM_GET_FRAME_NOWAIT) || args->pad0)
		return -EINVAL;
	index = out->index;

	if (args->timeout_ms)
		timeout = msecs_to_jiffies(args->timeout_ms);

	/* From here on the file polls readable whenever there is something
	 * this call has not returned yet. */
	WRITE_ONCE(priv->seen_seq[index], seen);
	if (!test_and_set_bit(index, &priv->presenting))
		atomic_inc(&out->presenters);

	if (args->flags & DXGDRM_GET_FRAME_NOWAIT) {
		if (READ_ONCE(out->seq) == seen)
			return -EAGAIN;
	} else {
		ret = wait_event_interruptible_timeout(dxg->frame_wq,
						       READ_ONCE(out->seq) != seen,
						       timeout);
		if (ret < 0)
			return ret;
		if (!ret)
			return -ETIME;
	}

	memset(args, 0, sizeof(*args));
	args->output = index;
	args->fd = -1;
	args->cursor_fd = -1;

	mutex_lock(&dxg->frame_lock);

	/* Reserve the fds before the damage is consumed, so running out of
	 * fds leaves it for the next call. */
	if (out->primary_fb && to_dxgdrm_gem(out->primary_fb->obj[0])->shared) {
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0) {
			ret = fd;
			goto err_unlock;
		}
	}
	if (out->cursor_fb && to_dxgdrm_gem(out->cursor_fb->obj[0])->shared) {
		cursor_fd = get_unused_fd_flags(O_CLOEXEC);
		if (cursor_fd < 0) {
			ret = cursor_fd;
			goto err_put_fd;
		}
	}

	fb = out->primary_fb;
	if (fb) {
		struct dxgdrm_gem *gem = to_dxgdrm_gem(fb->obj[0]);

		if (gem->shared) {
			fd_install(fd, get_file(gem->shared));
			args->fd = fd;
			args->flags |= DXGDRM_FRAME_SHARED;
			dxgdrm_shared_luid(gem->shared, &args->luid_low,
					   &args->luid_high);
		} else {
			args->flags |= DXGDRM_FRAME_DUMB;
		}

		args->flags |= DXGDRM_FRAME_PRIMARY;
		args->buffer_id = gem->id;
		args->width = fb->width;
		args->height = fb->height;
		args->format = fb->format->format;
		args->pitch = fb->pitches[0];
	}

	if (dxg->owned)
		args->flags |= DXGDRM_FRAME_OWNED;
	if (out->damage_full)
		args->flags |= DXGDRM_FRAME_DAMAGE_FULL;
	args->num_damage = out->num_damage;
	memcpy(args->damage, out->damage,
	       out->num_damage * sizeof(out->damage[0]));
	out->num_damage = 0;
	out->damage_full = false;

	fb = out->cursor_fb;
	if (fb) {
		struct dxgdrm_gem *gem = to_dxgdrm_gem(fb->obj[0]);

		/* KWin renders the cursor on the GPU like any other layer. */
		if (gem->shared) {
			fd_install(cursor_fd, get_file(gem->shared));
			args->cursor_fd = cursor_fd;
			args->flags |= DXGDRM_FRAME_CURSOR_SHARED;
		}

		args->flags |= DXGDRM_FRAME_CURSOR;
		args->cursor_buffer_id = gem->id;
		args->cursor_x = out->cursor_x;
		args->cursor_y = out->cursor_y;
		args->cursor_hot_x = out->cursor_hot_x;
		args->cursor_hot_y = out->cursor_hot_y;
		args->cursor_width = fb->width;
		args->cursor_height = fb->height;
		args->cursor_format = fb->format->format;
		args->cursor_pitch = fb->pitches[0];
	}

	args->seq = out->seq;
	WRITE_ONCE(priv->seen_seq[index], out->seq);
	args->primary_seq = out->primary_seq;
	args->cursor_seq = out->cursor_seq;

	mutex_unlock(&dxg->frame_lock);
	return 0;

err_put_fd:
	if (fd >= 0)
		put_unused_fd(fd);
err_unlock:
	mutex_unlock(&dxg->frame_lock);
	return ret;
}

static int dxgdrm_read_pixels_ioctl(struct drm_device *dev, void *data,
				    struct drm_file *file)
{
	struct dxgdrm_device *dxg = to_dxgdrm(dev);
	struct drm_dxgdrm_read_pixels *args = data;
	struct dxgdrm_output *out = dxgdrm_output(dev, args->output);
	struct drm_framebuffer *fb;
	struct dxgdrm_gem *gem;
	u64 size;
	int ret = 0;

	if (!out || args->pad)
		return -EINVAL;

	mutex_lock(&dxg->frame_lock);
	switch (args->plane) {
	case DXGDRM_PLANE_PRIMARY:
		fb = out->primary_fb;
		break;
	case DXGDRM_PLANE_CURSOR:
		fb = out->cursor_fb;
		break;
	default:
		fb = NULL;
		ret = -EINVAL;
		break;
	}
	if (fb)
		drm_framebuffer_get(fb);
	mutex_unlock(&dxg->frame_lock);

	if (!fb)
		return ret ?: -ENOENT;

	gem = to_dxgdrm_gem(fb->obj[0]);
	size = (u64)fb->pitches[0] * fb->height;
	if (!gem->vaddr || fb->offsets[0] || size > gem->base.size) {
		ret = -EINVAL;
	} else if (size > args->size) {
		ret = -ENOSPC;
	} else if (copy_to_user(u64_to_user_ptr(args->data), gem->vaddr, size)) {
		ret = -EFAULT;
	}

	args->width = fb->width;
	args->height = fb->height;
	args->format = fb->format->format;
	args->pitch = fb->pitches[0];

	drm_framebuffer_put(fb);
	return ret;
}

static int dxgdrm_ack_frame_ioctl(struct drm_device *dev, void *data,
				  struct drm_file *file)
{
	struct drm_dxgdrm_ack_frame *args = data;
	struct dxgdrm_output *out = dxgdrm_output(dev, args->output);

	if (!out || args->pad)
		return -EINVAL;

	spin_lock_irq(&dev->event_lock);
	if (args->primary_seq > out->acked_seq)
		out->acked_seq = args->primary_seq;
	dxgdrm_release_flip_locked(out, out->acked_seq);
	spin_unlock_irq(&dev->event_lock);
	return 0;
}

static int dxgdrm_set_mode_ioctl(struct drm_device *dev, void *data,
				 struct drm_file *file)
{
	struct dxgdrm_device *dxg = to_dxgdrm(dev);
	struct drm_dxgdrm_set_mode *args = data;
	struct dxgdrm_output *out = dxgdrm_output(dev, args->output);
	bool connected = args->flags & DXGDRM_MODE_CONNECTED;
	unsigned int mhz = args->refresh_mhz;
	bool changed;

	if (!out || (args->flags & ~DXGDRM_MODE_CONNECTED))
		return -EINVAL;
	if (connected &&
	    (args->width < 64 || args->width > DXGDRM_MAX_DIMENSION ||
	     args->height < 64 || args->height > DXGDRM_MAX_DIMENSION ||
	     args->x > DXGDRM_MAX_POSITION || args->y > DXGDRM_MAX_POSITION ||
	     (mhz && (mhz < 1000 || mhz > DXGDRM_MAX_REFRESH_MHZ))))
		return -EINVAL;
	if (!mhz)
		mhz = dxgdrm_default_refresh_mhz();

	mutex_lock(&dxg->frame_lock);
	if (!connected) {
		changed = out->connected;
		out->connected = false;
	} else {
		changed = !out->connected ||
			  out->mode_width != args->width ||
			  out->mode_height != args->height ||
			  out->mode_refresh_mhz != mhz ||
			  out->x != args->x || out->y != args->y ||
			  out->width_mm != args->width_mm ||
			  out->height_mm != args->height_mm;
		out->connected = true;
		out->mode_width = args->width;
		out->mode_height = args->height;
		out->mode_refresh_mhz = mhz;
		out->x = args->x;
		out->y = args->y;
		out->width_mm = args->width_mm;
		out->height_mm = args->height_mm;
	}
	mutex_unlock(&dxg->frame_lock);

	/* The compositor probes the connectors again and finds the change. */
	if (changed)
		drm_kms_helper_hotplug_event(dev);
	return 0;
}

static int dxgdrm_shift_vblank_ioctl(struct drm_device *dev, void *data,
				     struct drm_file *file)
{
	struct drm_dxgdrm_shift_vblank *args = data;
	struct dxgdrm_output *out = dxgdrm_output(dev, args->output);

	if (!out || args->pad ||
	    args->shift_ns < -NSEC_PER_SEC || args->shift_ns > NSEC_PER_SEC)
		return -EINVAL;

	atomic64_set(&out->vblank_shift_ns, args->shift_ns);
	return 0;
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

/* A presenter waits for the next commit in poll(), next to its sockets, and
 * then fetches it with DXGDRM_GET_FRAME. Everyone else gets drm_poll() as it
 * is: the compositor's page-flip events arrive through it. */
static __poll_t dxgdrm_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct drm_file *file = filp->private_data;
	struct dxgdrm_device *dxg = to_dxgdrm(file->minor->dev);
	struct dxgdrm_file *priv = file->driver_priv;
	__poll_t mask = drm_poll(filp, wait);
	unsigned int i;

	if (!READ_ONCE(priv->presenting))
		return mask;

	poll_wait(filp, &dxg->frame_wq, wait);
	for (i = 0; i < DXGDRM_MAX_OUTPUTS; i++) {
		if (test_bit(i, &priv->presenting) &&
		    READ_ONCE(dxg->outputs[i].seq) !=
		    READ_ONCE(priv->seen_seq[i]))
			mask |= EPOLLIN | EPOLLRDNORM;
	}
	return mask;
}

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
	 * 1.3: DXGDRM_CLAIM_HOST_RESOURCE, the adapter LUID in GET_FRAME */
	.minor			= 3,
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
