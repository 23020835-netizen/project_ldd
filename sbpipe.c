// SPDX-License-Identifier: GPL-2.0
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>

#define DEVICE_NAME "sbpipe"
#define NUM_DEVICES 2

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (default: 4096)");

struct sbpipe_dev {
	dev_t devt;
	struct cdev cdev;
	char *buf;
	size_t capacity;
	size_t head;
	size_t tail;
	size_t count;
	unsigned int writers;
	struct mutex lock;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
};

static dev_t base_devt;
static struct class *sbclass;
static struct sbpipe_dev sbdevs[NUM_DEVICES];

/* Ring buffer helpers (caller must hold dev->lock) */

/*
 * Đọc đúng len byte (len <= dev->count) từ ring buffer ra user space.
 * Nếu copy_to_user lỗi -> trả -EFAULT, giữ nguyên head/tail/count.
 */
static __maybe_unused ssize_t sbpipe_ring_read(struct sbpipe_dev *dev,
					       char __user *ubuf, size_t len)
{
	size_t first, second;

	if (len == 0)
		return 0;

	first = min(len, dev->capacity - dev->head);
	second = len - first;

	if (copy_to_user(ubuf, dev->buf + dev->head, first))
		return -EFAULT;

	if (second > 0 && copy_to_user(ubuf + first, dev->buf, second))
		return -EFAULT;

	dev->head = (dev->head + len) % dev->capacity;
	dev->count -= len;
	return (ssize_t)len;
}

/*
 * Ghi đúng len byte (len <= dev->capacity - dev->count) từ user space vào ring buffer.
 * Nếu copy_from_user lỗi -> trả -EFAULT, giữ nguyên head/tail/count và dữ liệu cũ.
 */
static __maybe_unused ssize_t sbpipe_ring_write(struct sbpipe_dev *dev,
						const char __user *ubuf,
						size_t len)
{
	size_t first, second;

	if (len == 0)
		return 0;

	first = min(len, dev->capacity - dev->tail);
	second = len - first;

	if (copy_from_user(dev->buf + dev->tail, ubuf, first))
		return -EFAULT;

	if (second > 0 && copy_from_user(dev->buf, ubuf + first, second))
		return -EFAULT;

	dev->tail = (dev->tail + len) % dev->capacity;
	dev->count += len;
	return (ssize_t)len;
}

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev;

	dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);
	filp->private_data = dev;

	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		dev->writers++;
		mutex_unlock(&dev->lock);
	}

	return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;
	bool wake_readers = false;

	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		if (dev->writers > 0)
			dev->writers--;
		if (dev->writers == 0)
			wake_readers = true;
		mutex_unlock(&dev->lock);

		if (wake_readers)
			wake_up_interruptible(&dev->read_wq);
	}

	return 0;
}

/* Sẽ bổ sung read, write, poll ở các Issue #3 - #6 */
static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
};

static int __init sbpipe_init(void)
{
	struct device *dev;
	int ret, i;

	if (capacity == 0)
		return -EINVAL;

	ret = alloc_chrdev_region(&base_devt, 0, NUM_DEVICES, DEVICE_NAME);
	if (ret < 0)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbclass = class_create(DEVICE_NAME);
#else
	sbclass = class_create(THIS_MODULE, DEVICE_NAME);
#endif
	if (IS_ERR(sbclass)) {
		ret = PTR_ERR(sbclass);
		goto err_region;
	}

	for (i = 0; i < NUM_DEVICES; i++) {
		sbdevs[i].devt = MKDEV(MAJOR(base_devt), MINOR(base_devt) + i);
		sbdevs[i].buf = kmalloc(capacity, GFP_KERNEL);
		if (!sbdevs[i].buf) {
			ret = -ENOMEM;
			goto err_loop;
		}

		sbdevs[i].capacity = capacity;
		sbdevs[i].head = 0;
		sbdevs[i].tail = 0;
		sbdevs[i].count = 0;
		sbdevs[i].writers = 0;
		mutex_init(&sbdevs[i].lock);
		init_waitqueue_head(&sbdevs[i].read_wq);
		init_waitqueue_head(&sbdevs[i].write_wq);

		cdev_init(&sbdevs[i].cdev, &sbpipe_fops);
		sbdevs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&sbdevs[i].cdev, sbdevs[i].devt, 1);
		if (ret < 0) {
			kfree(sbdevs[i].buf);
			mutex_destroy(&sbdevs[i].lock);
			goto err_loop;
		}

		dev = device_create(sbclass, NULL, sbdevs[i].devt, NULL,
				    "sbpipe%d", i);
		if (IS_ERR(dev)) {
			cdev_del(&sbdevs[i].cdev);
			kfree(sbdevs[i].buf);
			mutex_destroy(&sbdevs[i].lock);
			ret = PTR_ERR(dev);
			goto err_loop;
		}
	}

	pr_info("sbpipe: registered %d independent devices (major=%u, minor=%u..%u, capacity=%u)\n",
		NUM_DEVICES, MAJOR(base_devt),
		MINOR(base_devt), MINOR(base_devt) + NUM_DEVICES - 1,
		capacity);

	return 0;

err_loop:
	while (--i >= 0) {
		device_destroy(sbclass, sbdevs[i].devt);
		cdev_del(&sbdevs[i].cdev);
		kfree(sbdevs[i].buf);
		mutex_destroy(&sbdevs[i].lock);
	}
	class_destroy(sbclass);
err_region:
	unregister_chrdev_region(base_devt, NUM_DEVICES);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = NUM_DEVICES - 1; i >= 0; i--) {
		device_destroy(sbclass, sbdevs[i].devt);
		cdev_del(&sbdevs[i].cdev);
		kfree(sbdevs[i].buf);
		mutex_destroy(&sbdevs[i].lock);
	}
	class_destroy(sbclass);
	unregister_chrdev_region(base_devt, NUM_DEVICES);

	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Student");
MODULE_DESCRIPTION("sbpipe - concurrent pipe-like character device driver");
