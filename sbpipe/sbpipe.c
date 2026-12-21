#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/jiffies.h>
#include <linux/string.h>
#include <linux/sched/signal.h>

#define DEVICE_NAME "sbpipe"
#define DEVICE_COUNT 2
#define ATOMIC_BYTES 64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "FIFO size in bytes, at least 64 (default 4096)");

struct sbpipe_device {
	struct cdev cdev;
	dev_t devt;
	u8 *buffer;
	u8 *stage;
	size_t head;
	size_t tail;
	size_t count;
	unsigned int writers;
	struct mutex lock;
	wait_queue_head_t readq;
	wait_queue_head_t writeq;
};

static dev_t dev_num;
static struct sbpipe_device sbpipe_devices[DEVICE_COUNT];
static struct class *sbpipe_class;
static int registered_cdevs;
static int created_devices;
static bool ready;

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_device *dev;
	int ret;

	if (!smp_load_acquire(&ready))
		return -ENODEV;
	dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);
	ret = stream_open(inode, file);
	if (ret)
		return ret;
	file->private_data = dev;
	if (file->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		WRITE_ONCE(dev->writers, dev->writers + 1);
		mutex_unlock(&dev->lock);
	}
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_device *dev = file->private_data;
	bool last;

	if (file->f_mode & FMODE_WRITE) {
		mutex_lock(&dev->lock);
		WRITE_ONCE(dev->writers, dev->writers - 1);
		last = !dev->writers;
		mutex_unlock(&dev->lock);
		if (last)
			wake_up_interruptible(&dev->readq);
	}
	return 0;
}

static bool readable_or_eof(struct sbpipe_device *dev)
{
	return READ_ONCE(dev->count) != 0 || READ_ONCE(dev->writers) == 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = file->private_data;
	size_t n, first;
	int ret;

	if (!len)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		if (dev->count)
			break;
		if (!dev->writers) {
			mutex_unlock(&dev->lock);
			return 0;
		}
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

#ifdef SBPIPE_BAD_WAIT
		ret = wait_event_interruptible_timeout(dev->readq,
				readable_or_eof(dev), msecs_to_jiffies(2000));
		mutex_unlock(&dev->lock);
		if (!ret)
			return -ETIMEDOUT;
#else
		mutex_unlock(&dev->lock);
		ret = wait_event_interruptible(dev->readq, readable_or_eof(dev));
#endif
		if (ret < 0)
			return -ERESTARTSYS;
	}

	n = min(len, dev->count);
	first = min(n, capacity - dev->head);
	if (copy_to_user(buf, dev->buffer + dev->head, first) ||
	    (first < n && copy_to_user(buf + first, dev->buffer, n - first))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	dev->head = (dev->head + n) % capacity;
	WRITE_ONCE(dev->count, dev->count - n);
	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->writeq);
	return n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = file->private_data;
	size_t n, first, need;
	int ret;

	if (!len)
		return 0;
	need = len <= ATOMIC_BYTES ? len : 1;
	for (;;) {
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
		if (capacity - dev->count >= need)
			break;
		mutex_unlock(&dev->lock);
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(dev->writeq,
				capacity - READ_ONCE(dev->count) >= need);
		if (ret)
			return -ERESTARTSYS;
	}

	n = min(len, capacity - dev->count);
	if (copy_from_user(dev->stage, buf, n)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	first = min(n, capacity - dev->tail);
	memcpy(dev->buffer + dev->tail, dev->stage, first);
	if (first < n)
		memcpy(dev->buffer, dev->stage + first, n - first);
	dev->tail = (dev->tail + n) % capacity;
	WRITE_ONCE(dev->count, dev->count + n);
	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->readq);
	return n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_device *dev = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dev->readq, wait);
	poll_wait(file, &dev->writeq, wait);
	mutex_lock(&dev->lock);
	if (dev->count)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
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

static void sbpipe_cleanup(void)
{
	int i;

	while (created_devices > 0) {
		created_devices--;
		device_destroy(sbpipe_class, sbpipe_devices[created_devices].devt);
	}
	if (!IS_ERR_OR_NULL(sbpipe_class))
		class_destroy(sbpipe_class);
	while (registered_cdevs > 0) {
		registered_cdevs--;
		cdev_del(&sbpipe_devices[registered_cdevs].cdev);
	}
	for (i = 0; i < DEVICE_COUNT; i++) {
		kvfree(sbpipe_devices[i].stage);
		kvfree(sbpipe_devices[i].buffer);
	}
	unregister_chrdev_region(dev_num, DEVICE_COUNT);
}

static int __init sbpipe_init(void)
{
	int ret, i;
	struct sbpipe_device *dev;
	struct device *node;

	if (capacity < ATOMIC_BYTES || capacity > MAX_RW_COUNT)
		return -EINVAL;
	ret = alloc_chrdev_region(&dev_num, 0, DEVICE_COUNT, DEVICE_NAME);
	if (ret < 0)
		return ret;

	for (i = 0; i < DEVICE_COUNT; i++) {
		dev = &sbpipe_devices[i];
		dev->devt = MKDEV(MAJOR(dev_num), MINOR(dev_num) + i);
		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->readq);
		init_waitqueue_head(&dev->writeq);
		dev->buffer = kvmalloc(capacity, GFP_KERNEL);
		dev->stage = kvmalloc(capacity, GFP_KERNEL);
		if (!dev->buffer || !dev->stage) {
			ret = -ENOMEM;
			goto rollback;
		}
		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;
		ret = cdev_add(&dev->cdev, dev->devt, 1);
		if (ret < 0)
			goto rollback;
		registered_cdevs++;
	}
	sbpipe_class = class_create(DEVICE_NAME);
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		goto rollback;
	}
	for (i = 0; i < DEVICE_COUNT; i++) {
		dev = &sbpipe_devices[i];
		node = device_create(sbpipe_class, NULL, dev->devt, dev,
				     DEVICE_NAME "%d", i);
		if (IS_ERR(node)) {
			ret = PTR_ERR(node);
			goto rollback;
		}
		created_devices++;
	}
	smp_store_release(&ready, true);
	pr_info("sbpipe: major=%u minors=0,1 capacity=%u\n",
		MAJOR(dev_num), capacity);
	return 0;

rollback:
	sbpipe_cleanup();
	return ret;
}

static void __exit sbpipe_exit(void)
{
	sbpipe_cleanup();
	pr_info("sbpipe: unregistered\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Minh Chien");
MODULE_DESCRIPTION("Lab 5.3 simplebuf extended to two independent FIFO streams");
