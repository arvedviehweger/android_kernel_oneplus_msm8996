// SPDX-License-Identifier: GPL-2.0
/*
 * Legacy (pre-4.12) ION userspace ABI on top of the dma-buf based ION.
 *
 * Old vendor blobs (camera, GPU, audio calibration, OMX, QSEECom on the
 * OnePlus 3) still allocate through handles: ALLOC returns a handle that is
 * turned into a dma-buf fd with SHARE/MAP, IMPORT turns an fd back into a
 * handle, FREE drops it, and the msm cache maintenance runs through
 * ION_IOC_CUSTOM. This file keeps a handle table per open /dev/ion and maps
 * those ioctls onto dma-bufs. The new ABI (ALLOC returning an fd,
 * HEAP_QUERY) is left alone.
 *
 * libion detects the ABI with ION_IOC_FREE on handle 0: -ENOTTY means a
 * modern kernel. Handles start at 1 here and FREE(0) still returns -ENOTTY,
 * so libion based userspace keeps using the new ABI and only blobs with raw
 * legacy ioctls end up in this file.
 */

#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "ion.h"
#include "ion_legacy.h"

/* Legacy uapi, as in the 4.4 drivers/staging/android/uapi/ion.h */
typedef int ion_legacy_handle_t;

struct ion_legacy_allocation_data {
	size_t len;
	size_t align;
	unsigned int heap_id_mask;
	unsigned int flags;
	ion_legacy_handle_t handle;
};

struct ion_legacy_fd_data {
	ion_legacy_handle_t handle;
	int fd;
};

struct ion_legacy_handle_data {
	ion_legacy_handle_t handle;
};

struct ion_legacy_custom_data {
	unsigned int cmd;
	unsigned long arg;
};

/* msm cache maintenance, as in the 4.4 include/uapi/linux/msm_ion.h */
struct ion_legacy_flush_data {
	ion_legacy_handle_t handle;
	int fd;
	void __user *vaddr;
	unsigned int offset;
	unsigned int length;
};

#define ION_LEGACY_IOC_ALLOC	_IOWR(ION_IOC_MAGIC, 0, \
				      struct ion_legacy_allocation_data)
#define ION_LEGACY_IOC_FREE	_IOWR(ION_IOC_MAGIC, 1, \
				      struct ion_legacy_handle_data)
#define ION_LEGACY_IOC_MAP	_IOWR(ION_IOC_MAGIC, 2, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_SHARE	_IOWR(ION_IOC_MAGIC, 4, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_IMPORT	_IOWR(ION_IOC_MAGIC, 5, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_CUSTOM	_IOWR(ION_IOC_MAGIC, 6, \
				      struct ion_legacy_custom_data)
#define ION_LEGACY_IOC_SYNC	_IOWR(ION_IOC_MAGIC, 7, struct ion_legacy_fd_data)

#define ION_LEGACY_IOC_MSM_MAGIC	'M'
#define ION_LEGACY_IOC_CLEAN_CACHES	_IOWR(ION_LEGACY_IOC_MSM_MAGIC, 0, \
					      struct ion_legacy_flush_data)
#define ION_LEGACY_IOC_INV_CACHES	_IOWR(ION_LEGACY_IOC_MSM_MAGIC, 1, \
					      struct ion_legacy_flush_data)
#define ION_LEGACY_IOC_CLEAN_INV_CACHES	_IOWR(ION_LEGACY_IOC_MSM_MAGIC, 2, \
					      struct ion_legacy_flush_data)

#ifdef CONFIG_COMPAT
/* 32-bit userspace, as in the 4.4 compat_ion.c */
struct compat_ion_legacy_allocation_data {
	compat_size_t len;
	compat_size_t align;
	compat_uint_t heap_id_mask;
	compat_uint_t flags;
	compat_int_t handle;
};

struct compat_ion_legacy_custom_data {
	compat_uint_t cmd;
	compat_ulong_t arg;
};

struct compat_ion_legacy_flush_data {
	compat_int_t handle;
	compat_int_t fd;
	compat_uptr_t vaddr;
	compat_uint_t offset;
	compat_uint_t length;
};

#define COMPAT_ION_LEGACY_IOC_ALLOC	_IOWR(ION_IOC_MAGIC, 0, \
				struct compat_ion_legacy_allocation_data)
#define COMPAT_ION_LEGACY_IOC_CUSTOM	_IOWR(ION_IOC_MAGIC, 6, \
				struct compat_ion_legacy_custom_data)
#define COMPAT_ION_LEGACY_IOC_CLEAN_CACHES \
	_IOWR(ION_LEGACY_IOC_MSM_MAGIC, 0, struct compat_ion_legacy_flush_data)
#define COMPAT_ION_LEGACY_IOC_INV_CACHES \
	_IOWR(ION_LEGACY_IOC_MSM_MAGIC, 1, struct compat_ion_legacy_flush_data)
#define COMPAT_ION_LEGACY_IOC_CLEAN_INV_CACHES \
	_IOWR(ION_LEGACY_IOC_MSM_MAGIC, 2, struct compat_ion_legacy_flush_data)
#endif

/* Flag bits that moved between the 4.4 and the 4.14 msm_ion.h */
#define ION_LEGACY_FLAG_CP_HLOS_FREE		BIT(23)
#define ION_LEGACY_FLAG_ALLOW_NON_CONTIG	BIT(24)
#define ION_LEGACY_FLAG_FORCE_CONTIGUOUS	BIT(30)
#define ION_LEGACY_FLAG_CACHED_NEEDS_SYNC	BIT(1)
#define ION_NEW_FLAG_ALLOW_NON_CONTIG		BIT(28)

struct ion_legacy_client {
	struct mutex lock;
	struct idr idr;
	struct rb_root bufs;	/* handles by dma_buf, for IMPORT */
};

struct ion_legacy_handle {
	struct dma_buf *dmabuf;	/* one reference, held by the handle */
	unsigned int refcount;	/* under client->lock */
	int id;
	struct rb_node node;
};

static unsigned int ion_legacy_flags(unsigned int flags)
{
	unsigned int new = flags & ~(ION_LEGACY_FLAG_CP_HLOS_FREE |
				     ION_LEGACY_FLAG_ALLOW_NON_CONTIG |
				     ION_LEGACY_FLAG_FORCE_CONTIGUOUS |
				     ION_LEGACY_FLAG_CACHED_NEEDS_SYNC);

	if (flags & ION_LEGACY_FLAG_ALLOW_NON_CONTIG)
		new |= ION_NEW_FLAG_ALLOW_NON_CONTIG;
	return new;
}

int ion_legacy_open(struct inode *inode, struct file *filp)
{
	struct ion_legacy_client *client;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;

	mutex_init(&client->lock);
	idr_init(&client->idr);
	client->bufs = RB_ROOT;
	filp->private_data = client;
	return 0;
}

int ion_legacy_release(struct inode *inode, struct file *filp)
{
	struct ion_legacy_client *client = filp->private_data;
	struct ion_legacy_handle *handle;
	int id;

	if (!client)
		return 0;

	/* like the 4.4 client destroy: drop whatever the process kept */
	idr_for_each_entry(&client->idr, handle, id) {
		dma_buf_put(handle->dmabuf);
		kfree(handle);
	}
	idr_destroy(&client->idr);
	kfree(client);
	filp->private_data = NULL;
	return 0;
}

static struct ion_legacy_handle *
ion_legacy_find_buf(struct ion_legacy_client *client, struct dma_buf *dmabuf)
{
	struct rb_node *n = client->bufs.rb_node;

	while (n) {
		struct ion_legacy_handle *h =
			rb_entry(n, struct ion_legacy_handle, node);

		if (dmabuf < h->dmabuf)
			n = n->rb_left;
		else if (dmabuf > h->dmabuf)
			n = n->rb_right;
		else
			return h;
	}
	return NULL;
}

static void ion_legacy_insert_buf(struct ion_legacy_client *client,
				  struct ion_legacy_handle *handle)
{
	struct rb_node **p = &client->bufs.rb_node, *parent = NULL;

	while (*p) {
		struct ion_legacy_handle *h =
			rb_entry(*p, struct ion_legacy_handle, node);

		parent = *p;
		if (handle->dmabuf < h->dmabuf)
			p = &(*p)->rb_left;
		else
			p = &(*p)->rb_right;
	}
	rb_link_node(&handle->node, parent, p);
	rb_insert_color(&handle->node, &client->bufs);
}

/*
 * Return a handle for @dmabuf, taking over the caller's reference. An
 * existing handle of the same buffer is reused (refcount++), as IMPORT did
 * on 4.4, and the extra reference is dropped.
 */
static int ion_legacy_handle_get(struct ion_legacy_client *client,
				 struct dma_buf *dmabuf)
{
	struct ion_legacy_handle *handle;
	int id;

	mutex_lock(&client->lock);
	handle = ion_legacy_find_buf(client, dmabuf);
	if (handle) {
		/* Match the 4.4 ion_handle_get_check_overflow() protection. */
		if (handle->refcount + 1 == 0) {
			id = -EOVERFLOW;
		} else {
			handle->refcount++;
			id = handle->id;
		}
		mutex_unlock(&client->lock);
		dma_buf_put(dmabuf);
		return id;
	}

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle) {
		mutex_unlock(&client->lock);
		dma_buf_put(dmabuf);
		return -ENOMEM;
	}

	/* handle 0 must stay invalid, libion probes the ABI with it */
	id = idr_alloc(&client->idr, handle, 1, 0, GFP_KERNEL);
	if (id < 0) {
		mutex_unlock(&client->lock);
		kfree(handle);
		dma_buf_put(dmabuf);
		return id;
	}

	handle->dmabuf = dmabuf;
	handle->refcount = 1;
	handle->id = id;
	ion_legacy_insert_buf(client, handle);
	mutex_unlock(&client->lock);
	return id;
}

/* Get a referenced dma_buf for a handle, or NULL */
static struct dma_buf *ion_legacy_handle_buf(struct ion_legacy_client *client,
					     int id)
{
	struct ion_legacy_handle *handle;
	struct dma_buf *dmabuf = NULL;

	mutex_lock(&client->lock);
	handle = idr_find(&client->idr, id);
	if (handle) {
		dmabuf = handle->dmabuf;
		get_dma_buf(dmabuf);
	}
	mutex_unlock(&client->lock);
	return dmabuf;
}

static int ion_legacy_free(struct ion_legacy_client *client, int id)
{
	struct ion_legacy_handle *handle;

	/* libion's ABI probe: answer like a modern kernel */
	if (id == 0)
		return -ENOTTY;

	mutex_lock(&client->lock);
	handle = idr_find(&client->idr, id);
	if (!handle) {
		mutex_unlock(&client->lock);
		return -EINVAL;
	}
	if (--handle->refcount) {
		mutex_unlock(&client->lock);
		return 0;
	}
	idr_remove(&client->idr, id);
	rb_erase(&handle->node, &client->bufs);
	mutex_unlock(&client->lock);

	dma_buf_put(handle->dmabuf);
	kfree(handle);
	return 0;
}

static int ion_legacy_alloc(struct ion_legacy_client *client, size_t len,
			    unsigned int heap_id_mask, unsigned int flags)
{
	struct dma_buf *dmabuf;

	/* the 4.14 allocator has no alignment parameter, align is dropped */
	dmabuf = ion_alloc_dmabuf(len, heap_id_mask, ion_legacy_flags(flags));
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	return ion_legacy_handle_get(client, dmabuf);
}

static int ion_legacy_share(struct ion_legacy_client *client, int id)
{
	struct dma_buf *dmabuf;
	int fd;

	dmabuf = ion_legacy_handle_buf(client, id);
	if (!dmabuf)
		return -EINVAL;

	fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (fd < 0)
		dma_buf_put(dmabuf);
	return fd;
}

static int ion_legacy_import(struct ion_legacy_client *client, int fd)
{
	struct dma_buf *dmabuf;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	if (!ion_dma_buf_is_ion(dmabuf)) {
		dma_buf_put(dmabuf);
		return -EINVAL;
	}

	return ion_legacy_handle_get(client, dmabuf);
}

static int ion_legacy_sync(int fd)
{
	struct dma_buf *dmabuf;
	int ret;

	dmabuf = dma_buf_get(fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	/* 4.4: dma_sync_sg_for_device(DMA_BIDIRECTIONAL) on the buffer */
	ret = dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	dma_buf_put(dmabuf);
	return ret == -EPERM ? 0 : ret;
}

static int ion_legacy_cache_op(struct ion_legacy_client *client,
			       unsigned int op, int id, int fd,
			       unsigned int offset, unsigned int length)
{
	struct dma_buf *dmabuf;
	int ret = 0;

	if (id > 0)
		dmabuf = ion_legacy_handle_buf(client, id);
	else
		dmabuf = dma_buf_get(fd);
	if (IS_ERR_OR_NULL(dmabuf))
		return -EINVAL;

	if (!ion_dma_buf_is_ion(dmabuf) || offset > dmabuf->size ||
	    length > dmabuf->size - offset) {
		ret = -EINVAL;
		goto out;
	}
	if (!length)
		goto out;

	/*
	 * 4.4 cleaned/invalidated [vaddr + offset, + length] of the mapping;
	 * the buffer offset is the same. ION_FORCE_DMA_SYNC makes 4.14 do
	 * the maintenance even without a device mapping, like 4.4 did.
	 */
	switch (op) {
	case 0:	/* clean */
		ret = dma_buf_end_cpu_access_partial(dmabuf, DMA_TO_DEVICE,
						     offset, length);
		break;
	case 1:	/* invalidate */
		ret = dma_buf_begin_cpu_access_partial(dmabuf, DMA_FROM_DEVICE,
						       offset, length);
		break;
	case 2:	/* clean + invalidate */
		ret = dma_buf_end_cpu_access_partial(dmabuf, DMA_BIDIRECTIONAL,
						     offset, length);
		if (!ret)
			ret = dma_buf_begin_cpu_access_partial(dmabuf,
						DMA_BIDIRECTIONAL,
						offset, length);
		break;
	}
	/* secure buffers: 4.4 silently skipped them */
	if (ret == -EPERM)
		ret = 0;
out:
	dma_buf_put(dmabuf);
	return ret;
}

static int ion_legacy_custom(struct ion_legacy_client *client,
			     unsigned int cmd, unsigned long arg)
{
	struct ion_legacy_flush_data flush;
	unsigned int op;

	switch (cmd) {
	case ION_LEGACY_IOC_CLEAN_CACHES:
	case ION_LEGACY_IOC_INV_CACHES:
	case ION_LEGACY_IOC_CLEAN_INV_CACHES:
		op = _IOC_NR(cmd);
		if (copy_from_user(&flush, (void __user *)arg, sizeof(flush)))
			return -EFAULT;
		return ion_legacy_cache_op(client, op, flush.handle, flush.fd,
					   flush.offset, flush.length);
#ifdef CONFIG_COMPAT
	case COMPAT_ION_LEGACY_IOC_CLEAN_CACHES:
	case COMPAT_ION_LEGACY_IOC_INV_CACHES:
	case COMPAT_ION_LEGACY_IOC_CLEAN_INV_CACHES:
	{
		struct compat_ion_legacy_flush_data flush32;

		op = _IOC_NR(cmd);
		if (copy_from_user(&flush32, compat_ptr(arg), sizeof(flush32)))
			return -EFAULT;
		return ion_legacy_cache_op(client, op, flush32.handle,
					   flush32.fd, flush32.offset,
					   flush32.length);
	}
#endif
	default:
		pr_warn_ratelimited("%s: unsupported custom ioctl 0x%x\n",
				    __func__, cmd);
		return -ENOTTY;
	}
}

static bool ion_legacy_is_compat(void)
{
#ifdef CONFIG_COMPAT
	return in_compat_syscall();
#else
	return false;
#endif
}

static void __user *ion_legacy_uarg(unsigned long arg)
{
#ifdef CONFIG_COMPAT
	if (in_compat_syscall())
		return compat_ptr(arg);
#endif
	return (void __user *)arg;
}

/*
 * Returns -ENOIOCTLCMD for anything that is not a legacy ioctl, so that
 * ion_ioctl() handles it as before.
 */
long ion_legacy_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct ion_legacy_client *client = filp->private_data;
	void __user *uarg = ion_legacy_uarg(arg);
	int ret;

	if (_IOC_TYPE(cmd) != ION_IOC_MAGIC || !client)
		return -ENOIOCTLCMD;

	switch (cmd) {
	case ION_LEGACY_IOC_ALLOC:
	{
		struct ion_legacy_allocation_data data;

		if (ion_legacy_is_compat())
			return -ENOIOCTLCMD;
		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		ret = ion_legacy_alloc(client, data.len, data.heap_id_mask,
				       data.flags);
		if (ret < 0)
			return ret;
		data.handle = ret;
		if (copy_to_user(uarg, &data, sizeof(data))) {
			ion_legacy_free(client, data.handle);
			return -EFAULT;
		}
		return 0;
	}
#ifdef CONFIG_COMPAT
	case COMPAT_ION_LEGACY_IOC_ALLOC:
	{
		struct compat_ion_legacy_allocation_data data;

		if (!ion_legacy_is_compat())
			return -ENOIOCTLCMD;
		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		ret = ion_legacy_alloc(client, data.len, data.heap_id_mask,
				       data.flags);
		if (ret < 0)
			return ret;
		data.handle = ret;
		if (copy_to_user(uarg, &data, sizeof(data))) {
			ion_legacy_free(client, data.handle);
			return -EFAULT;
		}
		return 0;
	}
#endif
	case ION_LEGACY_IOC_FREE:
	{
		struct ion_legacy_handle_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		return ion_legacy_free(client, data.handle);
	}
	case ION_LEGACY_IOC_SHARE:
	case ION_LEGACY_IOC_MAP:
	{
		struct ion_legacy_fd_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		ret = ion_legacy_share(client, data.handle);
		if (ret < 0)
			return ret;
		data.fd = ret;
		if (copy_to_user(uarg, &data, sizeof(data)))
			return -EFAULT;
		return 0;
	}
	case ION_LEGACY_IOC_IMPORT:
	{
		struct ion_legacy_fd_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		ret = ion_legacy_import(client, data.fd);
		if (ret < 0)
			return ret;
		data.handle = ret;
		if (copy_to_user(uarg, &data, sizeof(data))) {
			ion_legacy_free(client, data.handle);
			return -EFAULT;
		}
		return 0;
	}
	case ION_LEGACY_IOC_SYNC:
	{
		struct ion_legacy_fd_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		return ion_legacy_sync(data.fd);
	}
	case ION_LEGACY_IOC_CUSTOM:
	{
		struct ion_legacy_custom_data data;

		if (ion_legacy_is_compat())
			return -ENOIOCTLCMD;
		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		return ion_legacy_custom(client, data.cmd, data.arg);
	}
#ifdef CONFIG_COMPAT
	case COMPAT_ION_LEGACY_IOC_CUSTOM:
	{
		struct compat_ion_legacy_custom_data data;

		if (!ion_legacy_is_compat())
			return -ENOIOCTLCMD;
		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		return ion_legacy_custom(client, data.cmd, data.arg);
	}
#endif
	default:
		return -ENOIOCTLCMD;
	}
}
