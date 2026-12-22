// SPDX-License-Identifier: GPL-2.0
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/wait.h>

#define SBPIPE_NAME     "sbpipe"
#define SBPIPE_NUM_DEVS 2

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes for each device (default: 4096)");

struct sbpipe_dev {
	char *buf;
	size_t capacity;
	size_t head;
	size_t tail;
	size_t count;
	unsigned int writers;
	struct mutex lock;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;
	struct cdev cdev;
};

static dev_t sbpipe_dev_num;
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[SBPIPE_NUM_DEVS];

/* Sẽ bổ sung open, release, read, write, poll ở các Issue #2 - #6 */
static const struct file_operations sbpipe_fops = {
	.owner = THIS_MODULE,
};

static void sbpipe_cleanup_dev(int idx)
{
	struct sbpipe_dev *dev = &sbpipe_devs[idx];

	device_destroy(sbpipe_class, MKDEV(MAJOR(sbpipe_dev_num), idx));
	cdev_del(&dev->cdev);
	kfree(dev->buf);
	dev->buf = NULL;
	mutex_destroy(&dev->lock);
}

static int __init sbpipe_init(void)
{
	int ret;
	int i;

	if (capacity == 0) {
		pr_err("capacity must be greater than 0\n");
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_dev_num, 0, SBPIPE_NUM_DEVS, SBPIPE_NAME);
	if (ret < 0) {
		pr_err("failed to allocate chrdev region: %d\n", ret);
		return ret;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbpipe_class = class_create(SBPIPE_NAME);
#else
	sbpipe_class = class_create(THIS_MODULE, SBPIPE_NAME);
#endif
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		pr_err("failed to create class: %d\n", ret);
		goto err_unregister;
	}

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		struct sbpipe_dev *dev = &sbpipe_devs[i];
		dev_t devt = MKDEV(MAJOR(sbpipe_dev_num), i);
		struct device *d;

		dev->buf = kmalloc(capacity, GFP_KERNEL);
		if (!dev->buf) {
			ret = -ENOMEM;
			goto err_devices;
		}

		dev->capacity = capacity;
		dev->head = 0;
		dev->tail = 0;
		dev->count = 0;
		dev->writers = 0;
		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->read_wq);
		init_waitqueue_head(&dev->write_wq);

		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;

		ret = cdev_add(&dev->cdev, devt, 1);
		if (ret < 0) {
			pr_err("failed to add cdev for %s%d: %d\n", SBPIPE_NAME, i, ret);
			kfree(dev->buf);
			dev->buf = NULL;
			mutex_destroy(&dev->lock);
			goto err_devices;
		}

		d = device_create(sbpipe_class, NULL, devt, NULL, "%s%d", SBPIPE_NAME, i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			pr_err("failed to create device %s%d: %d\n", SBPIPE_NAME, i, ret);
			cdev_del(&dev->cdev);
			kfree(dev->buf);
			dev->buf = NULL;
			mutex_destroy(&dev->lock);
			goto err_devices;
		}
	}

	pr_info("loaded: major=%d, devices=%d, capacity=%u\n",
		MAJOR(sbpipe_dev_num), SBPIPE_NUM_DEVS, capacity);
	return 0;

err_devices:
	while (--i >= 0)
		sbpipe_cleanup_dev(i);
	class_destroy(sbpipe_class);
err_unregister:
	unregister_chrdev_region(sbpipe_dev_num, SBPIPE_NUM_DEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = SBPIPE_NUM_DEVS - 1; i >= 0; i--)
		sbpipe_cleanup_dev(i);

	class_destroy(sbpipe_class);
	unregister_chrdev_region(sbpipe_dev_num, SBPIPE_NUM_DEVS);
	pr_info("unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Student");
MODULE_DESCRIPTION("sbpipe - concurrent pipe-like character device driver");
