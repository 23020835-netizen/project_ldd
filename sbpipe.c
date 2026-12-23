// SPDX-License-Identifier: GPL-2.0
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
#include <linux/wait.h>

#define DEVICE_NAME        "sbpipe"
#define NUM_DEVICES        2
#define SBPIPE_ATOMIC_SIZE 64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (default: 4096)");

struct sbpipe_dev {
	dev_t devt;                 /* Số hiệu thiết bị (major, minor) */
	struct cdev cdev;           
	char *buf;                  /* Mảng cấp phát động làm ring buffer */
	size_t capacity;            /* Dung lượng tối đa của ring buffer (byte) */
	size_t head;                /* Vị trí byte cũ nhất chuẩn bị đọc ra */
	size_t tail;                /* Vị trí trống kế tiếp chuẩn bị ghi vào */
	size_t count;               /* Số byte dữ liệu hiện có trong buffer */
	unsigned int writers;       /* Số file đang mở có quyền ghi (để biết EOF) */
	struct mutex lock;          /* Khóa bảo vệ toàn bộ các biến buf, capacity, head, tail, count */
	wait_queue_head_t read_wq;  /* Hàng đợi các reader đang ngủ chờ dữ liệu/EOF */
	wait_queue_head_t write_wq; /* Hàng đợi các writer đang ngủ chờ chỗ trống */
};

static dev_t base_devt;
static struct class *sbclass;
static struct sbpipe_dev sbdevs[NUM_DEVICES];

/* Ring buffer helpers (caller must hold dev->lock) */

/*
 * Đọc đúng len byte (len <= dev->count) từ ring buffer ra user space.
 * Nếu copy_to_user lỗi -> trả -EFAULT, giữ nguyên head/tail/count.
 */
static ssize_t sbpipe_ring_read(struct sbpipe_dev *dev,
				char __user *ubuf, size_t len)
{
	size_t first, second;

	if (len == 0)
		return 0;

	/* Chia làm tối đa 2 đoạn nếu dữ liệu bọc từ cuối mảng về đầu mảng */
	first = min(len, dev->capacity - dev->head);
	second = len - first;

	/* Copy ra user space trước; nếu lỗi trả -EFAULT mà chưa sửa head/count */
	if (copy_to_user(ubuf, dev->buf + dev->head, first))
		return -EFAULT;

	if (second > 0 && copy_to_user(ubuf + first, dev->buf, second))
		return -EFAULT;

	/* Copy thành công 100% mới dịch head và xóa dữ liệu khỏi buffer */
	dev->head = (dev->head + len) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count - len);
	return (ssize_t)len;
}

/*
 * Ghi đúng len byte (len <= dev->capacity - dev->count) từ user space vào ring buffer.
 * Nếu copy_from_user lỗi -> trả -EFAULT, giữ nguyên head/tail/count và dữ liệu cũ.
 */
static ssize_t sbpipe_ring_write(struct sbpipe_dev *dev,
				 const char __user *ubuf, size_t len)
{
	size_t first, second;

	if (len == 0)
		return 0;

	/* Chia làm tối đa 2 đoạn nếu vùng trống bọc qua cuối mảng */
	first = min(len, dev->capacity - dev->tail);
	second = len - first;

	/* Copy từ user space vào vùng trống; lỗi thì trả -EFAULT, chưa sửa tail/count */
	if (copy_from_user(dev->buf + dev->tail, ubuf, first))
		return -EFAULT;

	if (second > 0 && copy_from_user(dev->buf, ubuf + first, second))
		return -EFAULT;

	/* Copy thành công 100% mới cập nhật tail và tăng count */
	dev->tail = (dev->tail + len) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count + len);
	return (ssize_t)len;
}

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev;

	/* Tìm đúng struct sbpipe_dev của sbpipe0 hoặc sbpipe1 và lưu vào filp */
	dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);
	filp->private_data = dev;

	/* Nếu mở có quyền ghi (O_WRONLY/O_RDWR) thì tăng số writer */
	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		WRITE_ONCE(dev->writers, dev->writers + 1);
		mutex_unlock(&dev->lock);
	}

	/* Báo VFS đây là thiết bị dạng stream -> lseek() tự trả về -ESPIPE */
	return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;
	bool wake_readers = false;

	if (filp->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		if (dev->writers > 0)
			WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			wake_readers = true;
		mutex_unlock(&dev->lock);

		/* Đánh thức các reader đang ngủ sau khi đã nhả mutex */
		if (wake_readers)
			wake_up_interruptible(&dev->read_wq);
	}

	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t to_read;
	ssize_t ret;

	if (count == 0)
		return 0;

	while (1) {
		/* 1. Lấy khóa */
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;

		/* 2. Có dữ liệu -> đọc luôn rồi thoát */
		if (dev->count > 0) {
			to_read = min(count, dev->count);
			ret = sbpipe_ring_read(dev, ubuf, to_read);
			mutex_unlock(&dev->lock);
			if (ret > 0)
				wake_up_interruptible(&dev->write_wq);
			return ret;
		}

		/* 3. Buffer rỗng & hết writer -> EOF */
		if (dev->writers == 0) {
			mutex_unlock(&dev->lock);
			return 0;
		}

		/* 4. Buffer rỗng & O_NONBLOCK -> báo thử lại sau */
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

		/* 5. Nhả khóa rồi đi ngủ */
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->read_wq,
					     READ_ONCE(dev->count) > 0 ||
					     READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS; /* Đang ngủ mà bị signal -> báo mã lỗi */
	}
}

/*
 * Ghi nguyên tử (atomic): dùng khi count <= 64 byte (và count <= capacity).
 * Phải chờ đến khi đủ chỗ cho TOÀN BỘ count byte rồi mới ghi 1 lần duy nhất.
 */
static ssize_t sbpipe_write_atomic(struct file *filp, struct sbpipe_dev *dev,
				   const char __user *ubuf, size_t count)
{
	size_t free_space;
	ssize_t ret;

	while (1) {
		/* 1. Lấy khóa */
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;

		/* 2. Đủ chỗ cho toàn bộ count byte -> ghi trọn 1 lần rồi thoát */
		free_space = dev->capacity - dev->count;
		if (free_space >= count) {
			ret = sbpipe_ring_write(dev, ubuf, count);
			mutex_unlock(&dev->lock);
			if (ret > 0)
				wake_up_interruptible(&dev->read_wq);
			return ret;
		}

		/* 3. Chưa đủ chỗ cho cả gói & O_NONBLOCK -> báo thử lại sau */
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

		/* 4. Nhả khóa rồi đi ngủ chờ đủ chỗ cho cả count byte */
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->write_wq,
					     dev->capacity - READ_ONCE(dev->count) >= count))
			return -ERESTARTSYS;
	}
}

/*
 * Ghi thường (nhiều byte nhất có thể): dùng khi count > 64 byte (hoặc count > capacity).
 * Chỉ cần còn ít nhất 1 byte trống là ghi tối đa số byte vừa chỗ trống.
 */
static ssize_t sbpipe_write_normal(struct file *filp, struct sbpipe_dev *dev,
				   const char __user *ubuf, size_t count)
{
	size_t free_space, to_write;
	ssize_t ret;

	while (1) {
		/* 1. Lấy khóa */
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;

		/* 2. Còn chỗ trống -> ghi nhiều byte nhất có thể rồi thoát */
		free_space = dev->capacity - dev->count;
		if (free_space > 0) {
			to_write = min(count, free_space);
			ret = sbpipe_ring_write(dev, ubuf, to_write);
			mutex_unlock(&dev->lock);
			if (ret > 0)
				wake_up_interruptible(&dev->read_wq);
			return ret;
		}

		/* 3. Buffer đầy hoàn toàn & O_NONBLOCK -> báo thử lại sau */
		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

		/* 4. Nhả khóa rồi đi ngủ chờ buffer bớt đầy */
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->write_wq,
					     READ_ONCE(dev->count) < dev->capacity))
			return -ERESTARTSYS;
	}
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;

	if (count == 0)
		return 0;

	if (count <= SBPIPE_ATOMIC_SIZE)
		return sbpipe_write_atomic(filp, dev, ubuf, count);

	return sbpipe_write_normal(filp, dev, ubuf, count);
}

static __poll_t sbpipe_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	/* Đăng ký 2 hàng đợi chờ vào bảng poll (chỉ đăng ký, KHÔNG ngủ ở đây) */
	poll_wait(filp, &dev->read_wq, wait);
	poll_wait(filp, &dev->write_wq, wait);

	/* Kiểm tra trạng thái hiện tại của thiết bị dưới khóa mutex */
	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;   /* Có dữ liệu -> đọc được */
	else if (dev->writers == 0)
		mask |= EPOLLHUP;                /* Buffer rỗng và hết writer -> EOF */

	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;  /* Còn chỗ trống -> ghi được */
	mutex_unlock(&dev->lock);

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

	if (capacity < SBPIPE_ATOMIC_SIZE) {
		pr_err("sbpipe: capacity (%u) must be >= %u\n",
		       capacity, SBPIPE_ATOMIC_SIZE);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_devt, 0, NUM_DEVICES, DEVICE_NAME);
	if (ret < 0)
		return ret;

	sbclass = class_create(DEVICE_NAME);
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
