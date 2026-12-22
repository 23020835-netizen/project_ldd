// SPDX-License-Identifier: GPL-2.0
/*
 * Phiên bản cố ý gây lỗi (TC16): BỎ mutex_lock / mutex_unlock trong read() và write()
 * để chứng minh bộ test phát hiện được lỗi đồng thời thật (mất/trùng/trộn byte).
 * Lưu trong thư mục buggy/ để vẫn biên dịch thành sbpipe.ko mà không ảnh hưởng bản chính.
 */
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>

#define DEVICE_NAME        "sbpipe"
#define NUM_DEVICES        2
#define SBPIPE_ATOMIC_SIZE 64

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

static ssize_t sbpipe_ring_read(struct sbpipe_dev *dev,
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

static ssize_t sbpipe_ring_write(struct sbpipe_dev *dev,
				 const char __user *ubuf, size_t len)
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

	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		if (dev->writers > 0)
			dev->writers--;
		if (dev->writers == 0)
			wake_up_interruptible(&dev->read_wq);
		mutex_unlock(&dev->lock);
	}

	return 0;
}

/* BUG CỐ Ý: Không khóa dev->lock trong sbpipe_read() */
static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t to_read;
	ssize_t ret;

	if (count == 0)
		return 0;

	while (1) {
		if (dev->count > 0) {
			to_read = min(min(count, dev->count), dev->capacity);
			ret = sbpipe_ring_read(dev, ubuf, to_read);
			if (ret > 0)
				wake_up_interruptible(&dev->write_wq);
			return ret;
		}

		if (dev->writers == 0)
			return 0;

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible(dev->read_wq,
					     dev->count > 0 || dev->writers == 0))
			return -ERESTARTSYS;
	}
}

/* BUG CỐ Ý: Không khóa dev->lock trong sbpipe_write_atomic() */
static ssize_t sbpipe_write_atomic(struct file *filp, struct sbpipe_dev *dev,
				   const char __user *ubuf, size_t count)
{
	size_t free_space;
	ssize_t ret;

	while (1) {
		if (dev->count <= dev->capacity) {
			free_space = dev->capacity - dev->count;
			if (free_space >= count) {
				ret = sbpipe_ring_write(dev, ubuf, count);
				if (ret > 0)
					wake_up_interruptible(&dev->read_wq);
				return ret;
			}
		}

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible(dev->write_wq,
					     dev->count <= dev->capacity &&
					     dev->capacity - dev->count >= count))
			return -ERESTARTSYS;
	}
}

/* BUG CỐ Ý: Không khóa dev->lock trong sbpipe_write_normal() */
static ssize_t sbpipe_write_normal(struct file *filp, struct sbpipe_dev *dev,
				   const char __user *ubuf, size_t count)
{
	size_t free_space, to_write;
	ssize_t ret;

	while (1) {
		if (dev->count < dev->capacity) {
			free_space = dev->capacity - dev->count;
			to_write = min(count, free_space);
			ret = sbpipe_ring_write(dev, ubuf, to_write);
			if (ret > 0)
				wake_up_interruptible(&dev->read_wq);
			return ret;
		}

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible(dev->write_wq,
					     dev->count < dev->capacity))
			return -ERESTARTSYS;
	}
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;

	if (count == 0)
		return 0;

	if (count <= SBPIPE_ATOMIC_SIZE && count <= dev->capacity)
		return sbpipe_write_atomic(filp, dev, ubuf, count);

	return sbpipe_write_normal(filp, dev, ubuf, count);
}

static __poll_t sbpipe_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_wq, wait);
	poll_wait(filp, &dev->write_wq, wait);

	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	else if (dev->writers == 0)
		mask |= EPOLLHUP;

	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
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

	pr_warn("sbpipe (BUGGY NO-LOCK): registered %d devices (capacity=%u)\n",
		NUM_DEVICES, capacity);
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

	pr_info("sbpipe (BUGGY NO-LOCK): unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Student");
MODULE_DESCRIPTION("sbpipe (buggy version without mutex lock for TC16)");
