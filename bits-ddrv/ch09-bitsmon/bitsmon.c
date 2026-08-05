// SPDX-License-Identifier: GPL-2.0
/*
 * Kernel-thread sampler with deferred (workqueue) statistics.
 *
 * A kthread producer appends timestamped sample records to a
 * spinlock-protected list at a configurable interval. A delayed work
 * item periodically drains the list, computes min/max/average
 * inter-sample gap, and publishes the result through /dev/bitsmon
 * (read()) and takes its sampling interval from a sysfs attribute
 * (/sys/class/bitsmon/bitsmon/interval_ms).
 *
 * Assignment 2, Question 1 - "bitsmon" (BITS DDA course)
 */

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#define BITSMON_DEVICE_NAME	"bitsmon"
#define BITSMON_CLASS_NAME	"bitsmon"
#define BITSMON_STATS_PERIOD_MS	5000
#define BITSMON_INTERVAL_MIN_MS	100
#define BITSMON_INTERVAL_MAX_MS	5000
#define BITSMON_INTERVAL_DEFAULT_MS	1000

struct bitsmon_sample {
	struct list_head list;
	u64 seq;
	unsigned long jiffies_val;
	s64 ktime_ns;
};

struct bitsmon_stats {
	u64 n;
	u64 min_gap_ms;
	u64 max_gap_ms;
	u64 avg_gap_ms;
	unsigned long updated_jiffies;
};

/* Producer-side state: list of pending samples, spinlock-protected. */
static LIST_HEAD(bitsmon_sample_list);
static DEFINE_SPINLOCK(bitsmon_list_lock);
static u64 bitsmon_seq;

/* Consumer-side state: last computed stats snapshot, mutex-protected. */
static struct bitsmon_stats bitsmon_stats;
static DEFINE_MUTEX(bitsmon_stats_lock);

/* Sampling interval, read by the kthread every iteration. */
static atomic_t bitsmon_interval_ms = ATOMIC_INIT(BITSMON_INTERVAL_DEFAULT_MS);

static struct task_struct *bitsmon_task;
static struct workqueue_struct *bitsmon_wq;
static struct delayed_work bitsmon_dwork;

static dev_t bitsmon_devt;
static struct cdev bitsmon_cdev;
static struct class *bitsmon_class;
static struct device *bitsmon_device;

/*
 * bitsmon_thread_fn() - kthread producer.
 *
 * Every bitsmon_interval_ms milliseconds, allocate a sample record and
 * append it to the shared list. kmalloc() is called with GFP_KERNEL
 * *before* the spinlock is taken, since GFP_KERNEL allocation may
 * sleep and spinlocks must never be held across a sleeping call.
 */
static int bitsmon_thread_fn(void *data)
{
	pr_info("bitsmon: worker thread started (pid %d)\n", current->pid);

	while (!kthread_should_stop()) {
		struct bitsmon_sample *s;
		unsigned long flags;
		unsigned int ms;

		s = kmalloc(sizeof(*s), GFP_KERNEL);
		if (s) {
			s->jiffies_val = jiffies;
			s->ktime_ns = ktime_get_ns();

			spin_lock_irqsave(&bitsmon_list_lock, flags);
			s->seq = ++bitsmon_seq;
			list_add_tail(&s->list, &bitsmon_sample_list);
			spin_unlock_irqrestore(&bitsmon_list_lock, flags);
		}

		ms = (unsigned int)atomic_read(&bitsmon_interval_ms);
		msleep_interruptible(ms);
	}

	pr_info("bitsmon: worker thread stopping\n");
	return 0;
}

/*
 * bitsmon_work_fn() - deferred stats computation.
 *
 * Moves every pending sample onto a private, on-stack list under the
 * spinlock (list_splice_init() is O(1)), then releases the lock before
 * touching a single sample. This keeps the spinlock critical section
 * to "unlink a couple of pointers" instead of "walk N records and do
 * division", and lets the kthread keep enqueueing new samples with no
 * contention while this function is busy computing statistics.
 */
static void bitsmon_work_fn(struct work_struct *work)
{
	LIST_HEAD(private_list);
	struct bitsmon_sample *s, *tmp;
	unsigned long flags;
	u64 count = 0;
	u64 min_gap = U64_MAX, max_gap = 0, sum_gap = 0;
	u64 gap_samples = 0;
	bool have_prev = false;
	s64 prev_ns = 0;

	spin_lock_irqsave(&bitsmon_list_lock, flags);
	list_splice_init(&bitsmon_sample_list, &private_list);
	spin_unlock_irqrestore(&bitsmon_list_lock, flags);

	list_for_each_entry(s, &private_list, list) {
		count++;
		if (have_prev) {
			u64 gap_ms;
			s64 gap_ns = s->ktime_ns - prev_ns;

			gap_ms = div_s64(gap_ns, NSEC_PER_MSEC);
			min_gap = min(min_gap, gap_ms);
			max_gap = max(max_gap, gap_ms);
			sum_gap += gap_ms;
			gap_samples++;
		}
		prev_ns = s->ktime_ns;
		have_prev = true;
	}

	mutex_lock(&bitsmon_stats_lock);
	bitsmon_stats.n = count;
	if (gap_samples) {
		bitsmon_stats.min_gap_ms = min_gap;
		bitsmon_stats.max_gap_ms = max_gap;
		bitsmon_stats.avg_gap_ms = div_u64(sum_gap, gap_samples);
	} else {
		bitsmon_stats.min_gap_ms = 0;
		bitsmon_stats.max_gap_ms = 0;
		bitsmon_stats.avg_gap_ms = 0;
	}
	bitsmon_stats.updated_jiffies = jiffies;
	mutex_unlock(&bitsmon_stats_lock);

	pr_info("bitsmon: stats n=%llu min=%llums max=%llums avg=%llums\n",
		bitsmon_stats.n, bitsmon_stats.min_gap_ms,
		bitsmon_stats.max_gap_ms, bitsmon_stats.avg_gap_ms);

	list_for_each_entry_safe(s, tmp, &private_list, list) {
		list_del(&s->list);
		kfree(s);
	}

	queue_delayed_work(bitsmon_wq, &bitsmon_dwork,
			    msecs_to_jiffies(BITSMON_STATS_PERIOD_MS));
}

/*
 * bitsmon_read() - /dev/bitsmon read(): publish the latest stats
 * snapshot as text. The snapshot is formatted under the stats mutex
 * into a small kernel buffer, then copied to userspace via
 * simple_read_from_buffer() (which itself uses copy_to_user()) after
 * the lock is released.
 */
static ssize_t bitsmon_read(struct file *filp, char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	char kbuf[160];
	ssize_t len;

	mutex_lock(&bitsmon_stats_lock);
	len = scnprintf(kbuf, sizeof(kbuf),
			 "n=%llu min_ms=%llu max_ms=%llu avg_ms=%llu age_ms=%u\n",
			 bitsmon_stats.n, bitsmon_stats.min_gap_ms,
			 bitsmon_stats.max_gap_ms, bitsmon_stats.avg_gap_ms,
			 jiffies_to_msecs(jiffies - bitsmon_stats.updated_jiffies));
	mutex_unlock(&bitsmon_stats_lock);

	return simple_read_from_buffer(ubuf, count, ppos, kbuf, len);
}

static const struct file_operations bitsmon_fops = {
	.owner = THIS_MODULE,
	.read = bitsmon_read,
};

/* sysfs: /sys/class/bitsmon/bitsmon/interval_ms (rw, clamped 100-5000) */
static ssize_t interval_ms_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n",
			  atomic_read(&bitsmon_interval_ms));
}

static ssize_t interval_ms_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	int val, ret;

	ret = kstrtoint(buf, 10, &val);
	if (ret)
		return ret;

	if (val < BITSMON_INTERVAL_MIN_MS || val > BITSMON_INTERVAL_MAX_MS)
		return -EINVAL;

	atomic_set(&bitsmon_interval_ms, val);
	return count;
}
static DEVICE_ATTR_RW(interval_ms);

static void bitsmon_free_all_samples(void)
{
	struct bitsmon_sample *s, *tmp;
	unsigned long flags;
	LIST_HEAD(private_list);

	spin_lock_irqsave(&bitsmon_list_lock, flags);
	list_splice_init(&bitsmon_sample_list, &private_list);
	spin_unlock_irqrestore(&bitsmon_list_lock, flags);

	list_for_each_entry_safe(s, tmp, &private_list, list) {
		list_del(&s->list);
		kfree(s);
	}
}

static int __init bitsmon_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&bitsmon_devt, 0, 1, BITSMON_DEVICE_NAME);
	if (ret) {
		pr_err("bitsmon: alloc_chrdev_region failed: %d\n", ret);
		return ret;
	}

	cdev_init(&bitsmon_cdev, &bitsmon_fops);
	bitsmon_cdev.owner = THIS_MODULE;
	ret = cdev_add(&bitsmon_cdev, bitsmon_devt, 1);
	if (ret) {
		pr_err("bitsmon: cdev_add failed: %d\n", ret);
		goto err_chrdev;
	}

	/*
	 * class_create() dropped its "owner" argument in Linux 6.4
	 * (commit 1aaba11da9aa). Kernels before that require the
	 * 2-argument form; this covers both so the same source builds
	 * against WSL2's kernel tree and a stock Ubuntu 6.x kernel.
	 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
	bitsmon_class = class_create(THIS_MODULE, BITSMON_CLASS_NAME);
#else
	bitsmon_class = class_create(BITSMON_CLASS_NAME);
#endif
	if (IS_ERR(bitsmon_class)) {
		ret = PTR_ERR(bitsmon_class);
		pr_err("bitsmon: class_create failed: %d\n", ret);
		goto err_cdev;
	}

	bitsmon_device = device_create(bitsmon_class, NULL, bitsmon_devt,
					NULL, BITSMON_DEVICE_NAME);
	if (IS_ERR(bitsmon_device)) {
		ret = PTR_ERR(bitsmon_device);
		pr_err("bitsmon: device_create failed: %d\n", ret);
		goto err_class;
	}

	ret = device_create_file(bitsmon_device, &dev_attr_interval_ms);
	if (ret) {
		pr_err("bitsmon: device_create_file failed: %d\n", ret);
		goto err_device;
	}

	bitsmon_wq = alloc_ordered_workqueue("bitsmon_wq", 0);
	if (!bitsmon_wq) {
		ret = -ENOMEM;
		pr_err("bitsmon: alloc_ordered_workqueue failed\n");
		goto err_attr;
	}

	INIT_DELAYED_WORK(&bitsmon_dwork, bitsmon_work_fn);
	queue_delayed_work(bitsmon_wq, &bitsmon_dwork,
			    msecs_to_jiffies(BITSMON_STATS_PERIOD_MS));

	bitsmon_task = kthread_run(bitsmon_thread_fn, NULL, "bitsmon-worker");
	if (IS_ERR(bitsmon_task)) {
		ret = PTR_ERR(bitsmon_task);
		pr_err("bitsmon: kthread_run failed: %d\n", ret);
		goto err_wq;
	}

	pr_info("bitsmon: loaded, major=%d minor=%d, interval_ms=%d\n",
		MAJOR(bitsmon_devt), MINOR(bitsmon_devt),
		atomic_read(&bitsmon_interval_ms));
	return 0;

err_wq:
	cancel_delayed_work_sync(&bitsmon_dwork);
	destroy_workqueue(bitsmon_wq);
err_attr:
	device_remove_file(bitsmon_device, &dev_attr_interval_ms);
err_device:
	device_destroy(bitsmon_class, bitsmon_devt);
err_class:
	class_destroy(bitsmon_class);
err_cdev:
	cdev_del(&bitsmon_cdev);
err_chrdev:
	unregister_chrdev_region(bitsmon_devt, 1);
	return ret;
}

static void __exit bitsmon_exit(void)
{
	/*
	 * kthread_stop() sets the stop flag and wakes the task; since the
	 * producer sleeps in msleep_interruptible(), it wakes immediately,
	 * re-checks kthread_should_stop() and returns, so the thread exits
	 * promptly instead of waiting out its current sleep interval.
	 */
	if (bitsmon_task)
		kthread_stop(bitsmon_task);

	cancel_delayed_work_sync(&bitsmon_dwork);
	destroy_workqueue(bitsmon_wq);

	device_remove_file(bitsmon_device, &dev_attr_interval_ms);
	device_destroy(bitsmon_class, bitsmon_devt);
	class_destroy(bitsmon_class);
	cdev_del(&bitsmon_cdev);
	unregister_chrdev_region(bitsmon_devt, 1);

	/* Free any samples produced since the last drain. */
	bitsmon_free_all_samples();

	pr_info("bitsmon: unloaded\n");
}

module_init(bitsmon_init);
module_exit(bitsmon_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Madesh <BITS ID: FILL_IN_YOUR_ID>");
MODULE_DESCRIPTION("bitsmon: kthread sampler with workqueue-deferred statistics");
