// SPDX-License-Identifier: GPL-2.0
#include <linux/dma-fence.h>
#include <linux/eventfd.h>
#include <linux/file.h>
#include <linux/irq_work.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/workqueue.h>

#include "dxgdrm_drv.h"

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

int dxgdrm_fence_from_eventfd(struct drm_device *dev, void *data,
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
