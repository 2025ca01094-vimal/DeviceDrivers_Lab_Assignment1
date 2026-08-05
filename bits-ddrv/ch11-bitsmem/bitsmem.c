// SPDX-License-Identifier: GPL-2.0
/*
 * Slab-cache playground and kmalloc-vs-vmalloc allocator benchmark.
 *
 * A private kmem_cache holds 64-byte "bits_rec" records on a tracked
 * list. Text commands written to /dev/bitsmem drive allocation,
 * release, and a timed comparison of kmalloc(GFP_KERNEL) against
 * vmalloc() at two sizes. read() reports current state and the most
 * recent benchmark.
 *
 * Assignment 2, Question 2 - "bitsmem" (BITS DDA course)
 */

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/vmalloc.h>

#define BITSMEM_DEVICE_NAME	"bitsmem"
#define BITSMEM_CLASS_NAME	"bitsmem"
#define BITS_REC_SIZE		64
#define BENCH_ITERATIONS	100
#define BENCH_SMALL_SIZE	(64 * 1024)
#define BENCH_LARGE_SIZE	(1024 * 1024)
#define CMD_BUF_LEN		64
#define BITS_MAX_ALLOC_PER_CMD	1000000UL

/*
 * Exactly 64 bytes: sizeof(struct list_head) is 16 bytes on a 64-bit
 * kernel, so a 48-byte payload rounds the whole record to 64 with no
 * padding, matching the object size requested from kmem_cache_create().
 */
struct bits_rec {
	struct list_head list;
	char payload[BITS_REC_SIZE - sizeof(struct list_head)];
};

struct bench_result {
	s64 kmalloc_64k_ns;
	s64 kmalloc_1m_ns;
	s64 vmalloc_64k_ns;
	s64 vmalloc_1m_ns;
	bool valid;
};

static struct kmem_cache *bits_cache;

/* Tracked record list and its accounting; one mutex covers all three
 * since every access happens from write()/read() in process context.
 */
static LIST_HEAD(bits_rec_list);
static DEFINE_MUTEX(bits_lock);
static u64 bits_outstanding;
static u64 bits_hwm;
static struct bench_result last_bench;

static dev_t bitsmem_devt;
static struct cdev bitsmem_cdev;
static struct class *bitsmem_class;
static struct device *bitsmem_device;

/*
 * bits_alloc_records() - allocate n records into a private batch list
 * first, and only splice the whole batch onto the shared list (and
 * update accounting) once every allocation in the batch has
 * succeeded. If any kmem_cache_alloc() fails partway through, the
 * partial batch is freed and -ENOMEM is returned, leaving the shared
 * list and counters completely untouched - the "all or nothing"
 * behaviour the assignment asks for.
 */
static int bits_alloc_records(unsigned long n)
{
	LIST_HEAD(batch);
	struct bits_rec *r, *tmp;
	unsigned long allocated = 0;

	while (allocated < n) {
		r = kmem_cache_alloc(bits_cache, GFP_KERNEL);
		if (!r) {
			list_for_each_entry_safe(r, tmp, &batch, list) {
				list_del(&r->list);
				kmem_cache_free(bits_cache, r);
			}
			return -ENOMEM;
		}
		list_add_tail(&r->list, &batch);
		allocated++;
	}

	mutex_lock(&bits_lock);
	list_splice_tail(&batch, &bits_rec_list);
	bits_outstanding += n;
	if (bits_outstanding > bits_hwm)
		bits_hwm = bits_outstanding;
	mutex_unlock(&bits_lock);

	return 0;
}

/*
 * bits_free_records() - release up to n records from the front of the
 * tracked list. Freeing more than are outstanding simply clamps to
 * however many exist rather than erroring, since "free everything
 * there is" is a reasonable, non-destructive reading of an oversized
 * free request.
 */
static void bits_free_records(unsigned long n)
{
	struct bits_rec *r, *tmp;
	unsigned long freed = 0;

	mutex_lock(&bits_lock);
	if (n > bits_outstanding)
		n = bits_outstanding;

	list_for_each_entry_safe(r, tmp, &bits_rec_list, list) {
		if (freed >= n)
			break;
		list_del(&r->list);
		kmem_cache_free(bits_cache, r);
		freed++;
	}
	bits_outstanding -= freed;
	mutex_unlock(&bits_lock);
}

/*
 * bits_bench_one() - time BENCH_ITERATIONS rounds of alloc-then-free
 * at the given size, using either kmalloc(GFP_KERNEL) or vmalloc().
 * Each iteration's ktime_get() window covers both the allocation and
 * the matching free, per the assignment's "alloc+free cost". A failed
 * allocation is excluded from the average rather than counted as a
 * near-zero sample.
 */
static s64 bits_bench_one(size_t size, bool use_vmalloc)
{
	ktime_t start, end;
	void *p;
	s64 total = 0;
	int i, ok = 0;

	for (i = 0; i < BENCH_ITERATIONS; i++) {
		start = ktime_get();
		p = use_vmalloc ? vmalloc(size) : kmalloc(size, GFP_KERNEL);
		if (p) {
			if (use_vmalloc)
				vfree(p);
			else
				kfree(p);
		}
		end = ktime_get();

		if (p) {
			ok++;
			total += ktime_to_ns(ktime_sub(end, start));
		}
	}

	return ok ? div_s64(total, ok) : 0;
}

static void bits_run_benchmark(void)
{
	struct bench_result res;

	res.kmalloc_64k_ns = bits_bench_one(BENCH_SMALL_SIZE, false);
	res.kmalloc_1m_ns  = bits_bench_one(BENCH_LARGE_SIZE, false);
	res.vmalloc_64k_ns = bits_bench_one(BENCH_SMALL_SIZE, true);
	res.vmalloc_1m_ns  = bits_bench_one(BENCH_LARGE_SIZE, true);
	res.valid = true;

	mutex_lock(&bits_lock);
	last_bench = res;
	mutex_unlock(&bits_lock);

	pr_info("bitsmem: bench kmalloc_64k=%lldns kmalloc_1m=%lldns vmalloc_64k=%lldns vmalloc_1m=%lldns\n",
		res.kmalloc_64k_ns, res.kmalloc_1m_ns,
		res.vmalloc_64k_ns, res.vmalloc_1m_ns);
}

/*
 * bitsmem_write() - parse one text command per write() call:
 *   "alloc N", "free N", or "bench". Anything else, a missing/
 *   non-numeric N, or a command longer than the buffer is -EINVAL.
 */
static ssize_t bitsmem_write(struct file *filp, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	char kbuf[CMD_BUF_LEN];
	char *cmd, *arg;
	unsigned long n;
	int ret;

	if (count == 0 || count >= sizeof(kbuf))
		return -EINVAL;

	if (copy_from_user(kbuf, ubuf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	cmd = strim(kbuf);
	if (!*cmd)
		return -EINVAL;

	if (!strcmp(cmd, "bench")) {
		bits_run_benchmark();
		return count;
	}

	arg = strchr(cmd, ' ');
	if (!arg)
		return -EINVAL;
	*arg = '\0';
	arg = skip_spaces(arg + 1);

	ret = kstrtoul(arg, 10, &n);
	if (ret || n > BITS_MAX_ALLOC_PER_CMD)
		return -EINVAL;

	if (!strcmp(cmd, "alloc")) {
		ret = bits_alloc_records(n);
		if (ret)
			return ret;
	} else if (!strcmp(cmd, "free")) {
		bits_free_records(n);
	} else {
		return -EINVAL;
	}

	return count;
}

/*
 * bitsmem_read() - report outstanding/high-water-mark/object size and
 * the latest benchmark (or "not run yet"), formatted under the mutex
 * and copied to userspace via simple_read_from_buffer().
 */
static ssize_t bitsmem_read(struct file *filp, char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	char kbuf[320];
	ssize_t len;

	mutex_lock(&bits_lock);
	if (last_bench.valid) {
		len = scnprintf(kbuf, sizeof(kbuf),
			"outstanding=%llu hwm=%llu obj_size=%u\n"
			"bench_ns: kmalloc_64k=%lld kmalloc_1m=%lld vmalloc_64k=%lld vmalloc_1m=%lld\n",
			bits_outstanding, bits_hwm,
			kmem_cache_size(bits_cache),
			last_bench.kmalloc_64k_ns, last_bench.kmalloc_1m_ns,
			last_bench.vmalloc_64k_ns, last_bench.vmalloc_1m_ns);
	} else {
		len = scnprintf(kbuf, sizeof(kbuf),
			"outstanding=%llu hwm=%llu obj_size=%u\n"
			"bench_ns: not run yet\n",
			bits_outstanding, bits_hwm,
			kmem_cache_size(bits_cache));
	}
	mutex_unlock(&bits_lock);

	return simple_read_from_buffer(ubuf, count, ppos, kbuf, len);
}

static const struct file_operations bitsmem_fops = {
	.owner = THIS_MODULE,
	.read  = bitsmem_read,
	.write = bitsmem_write,
};

static int __init bitsmem_init(void)
{
	int ret;

	bits_cache = kmem_cache_create("bits_rec", sizeof(struct bits_rec),
					0, SLAB_HWCACHE_ALIGN, NULL);
	if (!bits_cache) {
		pr_err("bitsmem: kmem_cache_create failed\n");
		return -ENOMEM;
	}

	ret = alloc_chrdev_region(&bitsmem_devt, 0, 1, BITSMEM_DEVICE_NAME);
	if (ret) {
		pr_err("bitsmem: alloc_chrdev_region failed: %d\n", ret);
		goto err_cache;
	}

	cdev_init(&bitsmem_cdev, &bitsmem_fops);
	bitsmem_cdev.owner = THIS_MODULE;
	ret = cdev_add(&bitsmem_cdev, bitsmem_devt, 1);
	if (ret) {
		pr_err("bitsmem: cdev_add failed: %d\n", ret);
		goto err_chrdev;
	}

	/*
	 * class_create() dropped its "owner" argument in Linux 6.4
	 * (commit 1aaba11da9aa); guard both forms so the same source
	 * builds on older and newer kernel trees.
	 */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
	bitsmem_class = class_create(THIS_MODULE, BITSMEM_CLASS_NAME);
#else
	bitsmem_class = class_create(BITSMEM_CLASS_NAME);
#endif
	if (IS_ERR(bitsmem_class)) {
		ret = PTR_ERR(bitsmem_class);
		pr_err("bitsmem: class_create failed: %d\n", ret);
		goto err_cdev;
	}

	bitsmem_device = device_create(bitsmem_class, NULL, bitsmem_devt,
					NULL, BITSMEM_DEVICE_NAME);
	if (IS_ERR(bitsmem_device)) {
		ret = PTR_ERR(bitsmem_device);
		pr_err("bitsmem: device_create failed: %d\n", ret);
		goto err_class;
	}

	pr_info("bitsmem: loaded, major=%d minor=%d, obj_size=%u\n",
		MAJOR(bitsmem_devt), MINOR(bitsmem_devt),
		kmem_cache_size(bits_cache));
	return 0;

err_class:
	class_destroy(bitsmem_class);
err_cdev:
	cdev_del(&bitsmem_cdev);
err_chrdev:
	unregister_chrdev_region(bitsmem_devt, 1);
err_cache:
	kmem_cache_destroy(bits_cache);
	return ret;
}

static void __exit bitsmem_exit(void)
{
	struct bits_rec *r, *tmp;
	unsigned int freed = 0;

	device_destroy(bitsmem_class, bitsmem_devt);
	class_destroy(bitsmem_class);
	cdev_del(&bitsmem_cdev);
	unregister_chrdev_region(bitsmem_devt, 1);

	/* Free every record still outstanding before destroying the
	 * cache - kmem_cache_destroy() on a cache with live objects is
	 * a bug (and would either warn loudly or leak).
	 */
	mutex_lock(&bits_lock);
	list_for_each_entry_safe(r, tmp, &bits_rec_list, list) {
		list_del(&r->list);
		kmem_cache_free(bits_cache, r);
		freed++;
	}
	bits_outstanding = 0;
	mutex_unlock(&bits_lock);

	kmem_cache_destroy(bits_cache);

	pr_info("bitsmem: unloaded, freed %u outstanding record(s)\n", freed);
}

module_init(bitsmem_init);
module_exit(bitsmem_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Madesh <BITS ID: FILL_IN_YOUR_ID>");
MODULE_DESCRIPTION("bitsmem: slab-cache playground and kmalloc/vmalloc benchmark");
