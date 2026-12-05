// SPDX-License-Identifier: GPL-2.0
#include <linux/dma-buf.h>
#include <linux/file.h>
#include <linux/magic.h>
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>

#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_prime.h>
#include <drm/drm_vma_manager.h>

#include "dxgdrm_drv.h"

/* A shared handle has no size the kernel could know. The framebuffer helper
 * checks the object against the framebuffer's size, so claim one that is
 * large enough for any mode this device accepts. Nothing maps these. */
#define DXGDRM_SHARED_SIZE	SZ_1G
#define DXGDRM_DUMB_MAX_SIZE	SZ_256M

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

int dxgdrm_dumb_create(struct drm_file *file, struct drm_device *dev,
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

int dxgdrm_prime_fd_to_handle(struct drm_device *dev,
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
	dxgdrm_shared_luid(shared, &gem->luid_low, &gem->luid_high);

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
int dxgdrm_dmabuf_to_shared_ioctl(struct drm_device *dev, void *data,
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
