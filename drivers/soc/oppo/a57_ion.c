// SPDX-License-Identifier: GPL-2.0-only
/* A.35 QSEECom's pre-4.12 ION allocation ABI, backed by A57's CMA heap. */
#include <linux/compat.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

struct a57_ion_alloc64 {
	__u64 len, align;
	__u32 mask, flags;
	__s32 handle;
	__u32 padding;
};
struct a57_ion_alloc32 {
	__u32 len, align, mask, flags;
	__s32 handle;
};
struct a57_ion_fd {
	__s32 handle, fd;
};
struct a57_ion_client {
	struct idr handles;
	struct mutex lock;
};

static long a57_ion_alloc(struct a57_ion_client *client, unsigned int cmd,
			 void __user *arg)
{
	struct a57_ion_alloc64 req;
	struct a57_ion_alloc32 small;
	s32 __user *result;
	struct dma_heap *heap;
	struct dma_buf *buf;
	int id;

	if (cmd == _IOWR('I', 0, struct a57_ion_alloc32)) {
		if (copy_from_user(&small, arg, sizeof(small)))
			return -EFAULT;
		req.len = small.len;
		req.align = small.align;
		req.mask = small.mask;
		req.flags = small.flags;
		result = &((struct a57_ion_alloc32 __user *)arg)->handle;
	} else {
		if (copy_from_user(&req, arg, sizeof(req)))
			return -EFAULT;
		result = &((struct a57_ion_alloc64 __user *)arg)->handle;
	}
	if (req.mask != BIT(27) || req.flags || !req.len || req.len > SZ_16M ||
	    req.align > PAGE_SIZE || (req.align && !is_power_of_2(req.align)))
		return -EINVAL;
	heap = dma_heap_find("a57-qsee-shm");
	if (!heap)
		return -ENODEV;
	buf = dma_heap_buffer_alloc(heap, req.len, O_RDWR | O_CLOEXEC, 0);
	dma_heap_put(heap);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	id = idr_alloc(&client->handles, buf, 1, 0, GFP_KERNEL);
	if (id >= 0 && put_user(id, result)) {
		idr_remove(&client->handles, id);
		id = -EFAULT;
	}
	if (id < 0)
		dma_buf_put(buf);
	return id < 0 ? id : 0;
}

static long a57_ion_ioctl(struct file *file, unsigned int cmd, unsigned long addr)
{
	struct a57_ion_client *client = file->private_data;
	void __user *arg = (void __user *)addr;
	struct a57_ion_fd __user *pair = arg;
	struct dma_buf *buf;
	int handle, fd;

	guard(mutex)(&client->lock);
	switch (cmd) {
	case _IOWR('I', 0, struct a57_ion_alloc64):
	case _IOWR('I', 0, struct a57_ion_alloc32):
		return a57_ion_alloc(client, cmd, arg);
	case _IOWR('I', 1, __s32):
		if (get_user(handle, (__s32 __user *)arg))
			return -EFAULT;
		buf = idr_remove(&client->handles, handle);
		if (!buf)
			return -EINVAL;
		dma_buf_put(buf);
		return 0;
	case _IOWR('I', 2, struct a57_ion_fd):
	case _IOWR('I', 4, struct a57_ion_fd):
		if (get_user(handle, &pair->handle))
			return -EFAULT;
		buf = idr_find(&client->handles, handle);
		if (!buf)
			return -EINVAL;
		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0)
			return fd;
		if (put_user(fd, &pair->fd)) {
			put_unused_fd(fd);
			return -EFAULT;
		}
		fd_install(fd, get_file(buf->file));
		return 0;
	default:
		return -ENOTTY;
	}
}

static int a57_ion_open(struct inode *inode, struct file *file)
{
	struct a57_ion_client *client = kzalloc_obj(*client);

	if (!client)
		return -ENOMEM;
	idr_init(&client->handles);
	mutex_init(&client->lock);
	file->private_data = client;
	return nonseekable_open(inode, file);
}

static int a57_ion_release(struct inode *inode, struct file *file)
{
	struct a57_ion_client *client = file->private_data;
	struct dma_buf *buf;
	int id;

	idr_for_each_entry(&client->handles, buf, id)
		dma_buf_put(buf);
	idr_destroy(&client->handles);
	kfree(client);
	return 0;
}

static const struct file_operations a57_ion_fops = {
	.owner = THIS_MODULE,
	.open = a57_ion_open,
	.release = a57_ion_release,
	.unlocked_ioctl = a57_ion_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice a57_ion = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &a57_ion_fops,
};

static int __init a57_ion_init(void)
{
	if (!of_machine_is_compatible("oppo,pbam00"))
		return 0;
	return misc_register(&a57_ion);
}
late_initcall(a57_ion_init);
MODULE_IMPORT_NS("DMA_BUF");
