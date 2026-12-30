/*
 * Compressed RAM block device
 *
 * Copyright (C) 2008, 2009, 2010  Nitin Gupta
 *               2012, 2013 Minchan Kim
 *
 * This code is released using a dual license strategy: BSD/GPL
 * You can choose the licence that better fits your requirements.
 *
 * Released under the terms of 3-clause BSD License
 * Released under the terms of GNU General Public License Version 2.0
 *
 */

#define KMSG_COMPONENT "zram"
#define pr_fmt(fmt) KMSG_COMPONENT ": " fmt

#include <linux/module.h>
#include <linux/ctype.h>
#include <linux/kernel.h>
#include <linux/bio.h>
#include <linux/bitops.h>
#include <linux/blkdev.h>
#include <linux/buffer_head.h>
#include <linux/device.h>
#include <linux/genhd.h>
#include <linux/highmem.h>
#include <linux/slab.h>
#include <linux/backing-dev.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <linux/mm.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/sysfs.h>
#include <linux/debugfs.h>
#include <linux/cpuhotplug.h>
#include <linux/swap.h>
#include <linux/sched.h>
#include <linux/kthread.h>
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/random.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <uapi/linux/zram.h>

#include "zram_drv.h"
#include <uapi/linux/zram_policy.h>

#ifdef CONFIG_ZRAM_POOL_POLICY
static void zram_policy_event(struct zram *zram);
#else
static inline void zram_policy_event(struct zram *zram) { }
#endif

static DEFINE_IDR(zram_index_idr);
/* idr index must be protected */
static DEFINE_MUTEX(zram_index_mutex);

static int zram_major;
static const char *default_compressor = CONFIG_ZRAM_DEF_COMP;

/* Module params (documentation at end) */
static unsigned int num_devices = 1;
/*
 * Pages that compress to sizes equals or greater than this are stored
 * uncompressed in memory.
 */
static size_t huge_class_size;
static unsigned int low_compress_ratio = 75;

static const struct block_device_operations zram_devops;
static const struct block_device_operations zram_wb_devops;

static void zram_free_page(struct zram *zram, size_t index);
static int zram_bvec_read(struct zram *zram, struct bio_vec *bvec,
				u32 index, int offset, struct bio *bio);
static int zram_read_from_zspool(struct zram *zram, struct page *page,
				 u32 index);


static int zram_slot_trylock(struct zram *zram, u32 index)
{
	return bit_spin_trylock(ZRAM_LOCK, &zram->table[index].flags);
}

static void zram_slot_lock(struct zram *zram, u32 index)
{
	bit_spin_lock(ZRAM_LOCK, &zram->table[index].flags);
}

static void zram_slot_unlock(struct zram *zram, u32 index)
{
	bit_spin_unlock(ZRAM_LOCK, &zram->table[index].flags);
}

static inline bool init_done(struct zram *zram)
{
	return zram->disksize;
}

static inline struct zram *dev_to_zram(struct device *dev)
{
	return (struct zram *)dev_to_disk(dev)->private_data;
}

#ifdef CONFIG_ZRAM_WRITEBACK_IOCTL
static void zram_wb_new_instance(struct zram *zram)
{
	u64 old = zram->wb_instance;

	do {
		zram->wb_instance = get_random_u64();
	} while (!zram->wb_instance || zram->wb_instance == old);
	zram->wb_generation = 1;
}

/* Caller holds init_lock exclusively, or the device is not yet published. */
static void zram_wb_generation_advance(struct zram *zram)
{
	if (!zram->wb_instance || !++zram->wb_generation)
		zram_wb_new_instance(zram);
#ifdef CONFIG_ZRAM_POOL_POLICY
	/* Lifecycle invalidation is required even with runtime policy disabled. */
	if (zram->disk && !READ_ONCE(zram->policy_removing))
		schedule_work(&zram->policy_work);
#endif
}
#else
static inline void zram_wb_generation_advance(struct zram *zram) { }
#endif

static unsigned long zram_get_handle(struct zram *zram, u32 index)
{
	return zram->table[index].handle;
}

static void zram_set_handle(struct zram *zram, u32 index, unsigned long handle)
{
	zram->table[index].handle = handle;
}

/* flag operations require table entry bit_spin_lock() being held */
static bool zram_test_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	return zram->table[index].flags & BIT(flag);
}

static void zram_set_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	zram->table[index].flags |= BIT(flag);
}

static void zram_clear_flag(struct zram *zram, u32 index,
			enum zram_pageflags flag)
{
	zram->table[index].flags &= ~BIT(flag);
}

static inline void zram_set_element(struct zram *zram, u32 index,
			unsigned long element)
{
	zram->table[index].element = element;
}

static unsigned long zram_get_element(struct zram *zram, u32 index)
{
	return zram->table[index].element;
}

static size_t zram_get_obj_size(struct zram *zram, u32 index)
{
	return zram->table[index].flags & (BIT(ZRAM_FLAG_SHIFT) - 1);
}

static void zram_set_obj_size(struct zram *zram,
					u32 index, size_t size)
{
	unsigned long flags = zram->table[index].flags >> ZRAM_FLAG_SHIFT;

	zram->table[index].flags = (flags << ZRAM_FLAG_SHIFT) | size;
}

/* Reclassify only the object being installed, under its slot lock. */
static void zram_update_low_compress(struct zram *zram, u32 index, size_t size)
{
	unsigned int ratio = READ_ONCE(low_compress_ratio);
	bool low = ratio && (100 * (PAGE_SIZE - size) / PAGE_SIZE) < ratio;

	if (low == zram_test_flag(zram, index, ZRAM_COMPRESS_LOW))
		return;

	if (low) {
		zram_set_flag(zram, index, ZRAM_COMPRESS_LOW);
		atomic64_inc(&zram->stats.lowratio_pages);
	} else {
		zram_clear_flag(zram, index, ZRAM_COMPRESS_LOW);
		atomic64_dec(&zram->stats.lowratio_pages);
	}
}

static inline void zram_set_priority(struct zram *zram, u32 index, u32 prio)
{
	prio &= ZRAM_COMP_PRIORITY_MASK;
	/*
	 * Clear previous priority value first, in case if we recompress
	 * further an already recompressed page
	 */
	zram->table[index].flags &= ~((unsigned long)ZRAM_COMP_PRIORITY_MASK <<
				      ZRAM_COMP_PRIORITY_BIT1);
	zram->table[index].flags |= ((unsigned long)prio <<
				      ZRAM_COMP_PRIORITY_BIT1);
}

static inline u32 zram_get_priority(struct zram *zram, u32 index)
{
	u32 prio = zram->table[index].flags >> ZRAM_COMP_PRIORITY_BIT1;

	return prio & ZRAM_COMP_PRIORITY_MASK;
}

static inline bool zram_allocated(struct zram *zram, u32 index)
{
	return zram_get_obj_size(zram, index) ||
			zram_test_flag(zram, index, ZRAM_SAME) ||
			zram_test_flag(zram, index, ZRAM_WB);
}

#if PAGE_SIZE != 4096
static inline bool is_partial_io(struct bio_vec *bvec)
{
	return bvec->bv_len != PAGE_SIZE;
}
#else
static inline bool is_partial_io(struct bio_vec *bvec)
{
	return false;
}
#endif

/*
 * Check if request is within bounds and aligned on zram logical blocks.
 */
static inline bool valid_io_request(struct zram *zram,
		sector_t start, unsigned int size)
{
	u64 end, bound;

	/*
	 * Unaligned and sub-page requests are handled by the is_partial_io()
	 * paths in zram_bvec_read()/zram_bvec_write() (read-modify-write),
	 * so only the request range needs to be validated here.
	 */

	end = start + (size >> SECTOR_SHIFT);
	bound = zram->disksize >> SECTOR_SHIFT;
	/* out of range range */
	if (unlikely(start >= bound || end > bound || start > end))
		return false;

	/* I/O request is valid */
	return true;
}

static void update_position(u32 *index, int *offset, struct bio_vec *bvec)
{
	*index  += (*offset + bvec->bv_len) / PAGE_SIZE;
	*offset = (*offset + bvec->bv_len) % PAGE_SIZE;
}

static inline void update_used_max(struct zram *zram,
					const unsigned long pages)
{
	unsigned long old_max, cur_max;

	old_max = atomic_long_read(&zram->stats.max_used_pages);

	do {
		cur_max = old_max;
		if (pages > cur_max)
			old_max = atomic_long_cmpxchg(
				&zram->stats.max_used_pages, cur_max, pages);
	} while (old_max != cur_max);
}

static inline void zram_fill_page(void *ptr, unsigned long len,
					unsigned long value)
{
	WARN_ON_ONCE(!IS_ALIGNED(len, sizeof(unsigned long)));
	memset_l(ptr, value, len / sizeof(unsigned long));
}

static bool page_same_filled(void *ptr, unsigned long *element)
{
	unsigned long *page;
	unsigned long val;
	unsigned int pos, last_pos = PAGE_SIZE / sizeof(*page) - 1;

	page = (unsigned long *)ptr;
	val = page[0];

	if (val != page[last_pos])
		return false;

	for (pos = 1; pos < last_pos; pos++) {
		if (val != page[pos])
			return false;
	}

	*element = val;

	return true;
}

static ssize_t initstate_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u32 val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	val = init_done(zram);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%u\n", val);
}

static ssize_t disksize_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", zram->disksize);
}

static ssize_t mem_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	u64 limit;
	char *tmp;
	struct zram *zram = dev_to_zram(dev);

	limit = memparse(buf, &tmp);
	if (buf == tmp) /* no chars parsed, invalid input */
		return -EINVAL;

	down_write(&zram->init_lock);
	zram->limit_pages = PAGE_ALIGN(limit) >> PAGE_SHIFT;
	up_write(&zram->init_lock);

	return len;
}

static ssize_t mem_used_max_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	int err;
	unsigned long val;
	struct zram *zram = dev_to_zram(dev);

	err = kstrtoul(buf, 10, &val);
	if (err || val != 0)
		return -EINVAL;

	down_read(&zram->init_lock);
	if (init_done(zram)) {
		atomic_long_set(&zram->stats.max_used_pages,
				zs_get_total_pages(zram->mem_pool));
	}
	up_read(&zram->init_lock);

	return len;
}

static ssize_t idle_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	int index;

	if (!sysfs_streq(buf, "all"))
		return -EINVAL;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}

	for (index = 0; index < nr_pages; index++) {
		/*
		 * Do not mark ZRAM_UNDER_WB slot as ZRAM_IDLE to close race.
		 * See the comment in writeback_store.
		 */
		zram_slot_lock(zram, index);
		if (zram_allocated(zram, index) &&
				!zram_test_flag(zram, index, ZRAM_UNDER_WB)) {
			zram_inc_idle_count(zram, index);
			zram_set_flag(zram, index, ZRAM_IDLE);
		}
		zram_slot_unlock(zram, index);

		cond_resched();
	}

	up_read(&zram->init_lock);

	return len;
}

#ifdef CONFIG_ZRAM_WRITEBACK
static ssize_t writeback_limit_enable_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	u64 val;
	ssize_t ret = -EINVAL;

	if (kstrtoull(buf, 10, &val))
		return ret;

	down_read(&zram->init_lock);
	if (mutex_lock_interruptible(&zram->wb_mutex)) {
		up_read(&zram->init_lock);
		return -EINTR;
	}
	spin_lock(&zram->wb_limit_lock);
	zram->wb_limit_enable = val;
	spin_unlock(&zram->wb_limit_lock);
	mutex_unlock(&zram->wb_mutex);
	up_read(&zram->init_lock);
	ret = len;

	return ret;
}

static ssize_t writeback_limit_enable_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	bool val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	val = zram->wb_limit_enable;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%d\n", val);
}

static ssize_t writeback_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	u64 val;
	ssize_t ret = -EINVAL;

	if (kstrtoull(buf, 10, &val))
		return ret;

	down_read(&zram->init_lock);
	if (mutex_lock_interruptible(&zram->wb_mutex)) {
		up_read(&zram->init_lock);
		return -EINTR;
	}
	spin_lock(&zram->wb_limit_lock);
	zram->bd_wb_limit = val;
	spin_unlock(&zram->wb_limit_lock);
	mutex_unlock(&zram->wb_mutex);
	up_read(&zram->init_lock);
	ret = len;

	return ret;
}

static ssize_t writeback_limit_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u64 val;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	spin_lock(&zram->wb_limit_lock);
	val = zram->bd_wb_limit;
	spin_unlock(&zram->wb_limit_lock);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", val);
}

static void reset_bdev(struct zram *zram)
{
	struct block_device *bdev;

	if (!zram->backing_dev)
		return;

	bdev = zram->bdev;
	blkdev_put(bdev, FMODE_READ|FMODE_WRITE|FMODE_EXCL);
	/* hope filp_close flush all of IO */
	filp_close(zram->backing_dev, NULL);
	zram->backing_dev = NULL;
	zram->bdev = NULL;
	zram->disk->fops = &zram_devops;
	kvfree(zram->bitmap);
	zram->bitmap = NULL;
	zram_wb_generation_advance(zram);
}

static ssize_t backing_dev_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct file *file;
	struct zram *zram = dev_to_zram(dev);
	char *p;
	ssize_t ret;

	down_read(&zram->init_lock);
	file = zram->backing_dev;
	if (!file) {
		memcpy(buf, "none\n", 5);
		up_read(&zram->init_lock);
		return 5;
	}

	p = file_path(file, buf, PAGE_SIZE - 1);
	if (IS_ERR(p)) {
		ret = PTR_ERR(p);
		goto out;
	}

	ret = strlen(p);
	memmove(buf, p, ret);
	buf[ret++] = '\n';
out:
	up_read(&zram->init_lock);
	return ret;
}

static ssize_t backing_dev_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	char *file_name;
	size_t sz;
	struct file *backing_dev = NULL;
	struct inode *inode;
	struct address_space *mapping;
	unsigned int bitmap_sz;
	unsigned long nr_pages, *bitmap = NULL;
	struct block_device *bdev = NULL;
	int err;
	struct zram *zram = dev_to_zram(dev);

	file_name = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!file_name)
		return -ENOMEM;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		pr_info("Can't setup backing device for initialized device\n");
		err = -EBUSY;
		goto out;
	}

	strlcpy(file_name, buf, PATH_MAX);
	/* ignore trailing newline */
	sz = strlen(file_name);
	if (sz > 0 && file_name[sz - 1] == '\n')
		file_name[sz - 1] = 0x00;

	backing_dev = filp_open(file_name, O_RDWR|O_LARGEFILE, 0);
	if (IS_ERR(backing_dev)) {
		err = PTR_ERR(backing_dev);
		backing_dev = NULL;
		goto out;
	}

	mapping = backing_dev->f_mapping;
	inode = mapping->host;

	/* Support only block device in this moment */
	if (!S_ISBLK(inode->i_mode)) {
		err = -ENOTBLK;
		goto out;
	}

	bdev = blkdev_get_by_dev(inode->i_rdev,
			FMODE_READ | FMODE_WRITE | FMODE_EXCL, zram);
	if (IS_ERR(bdev)) {
		err = PTR_ERR(bdev);
		bdev = NULL;
		goto out;
	}

	nr_pages = i_size_read(inode) >> PAGE_SHIFT;
	/* Refuse to use zero sized device (also prevents self reference) */
	if (!nr_pages) {
		err = -EINVAL;
		goto out;
	}

	bitmap_sz = BITS_TO_LONGS(nr_pages) * sizeof(long);
	bitmap = kvzalloc(bitmap_sz, GFP_KERNEL);
	if (!bitmap) {
		err = -ENOMEM;
		goto out;
	}

	reset_bdev(zram);

	zram->bdev = bdev;
	zram->backing_dev = backing_dev;
	zram->bitmap = bitmap;
	zram->nr_pages = nr_pages;
	/*
	 * With writeback feature, zram does asynchronous IO so it's no longer
	 * synchronous device so let's remove synchronous io flag. Othewise,
	 * upper layer(e.g., swap) could wait IO completion rather than
	 * (submit and return), which will cause system sluggish.
	 * Furthermore, when the IO function returns(e.g., swap_readpage),
	 * upper layer expects IO was done so it could deallocate the page
	 * freely but in fact, IO is going on so finally could cause
	 * use-after-free when the IO is really done.
	 */
	zram->disk->fops = &zram_wb_devops;
	zram_wb_generation_advance(zram);
	up_write(&zram->init_lock);

	pr_info("setup backing device %s\n", file_name);
	kfree(file_name);

	return len;
out:
	kvfree(bitmap);

	if (bdev)
		blkdev_put(bdev, FMODE_READ | FMODE_WRITE | FMODE_EXCL);

	if (backing_dev)
		filp_close(backing_dev, NULL);

	up_write(&zram->init_lock);

	kfree(file_name);

	return err;
}

static unsigned long alloc_block_bdev(struct zram *zram)
{
	unsigned long blk_idx = 1;
retry:
	/* skip 0 bit to confuse zram.handle = 0 */
	blk_idx = find_next_zero_bit(zram->bitmap, zram->nr_pages, blk_idx);
	if (blk_idx == zram->nr_pages)
		return 0;

	if (test_and_set_bit(blk_idx, zram->bitmap))
		goto retry;

	return blk_idx;
}

static void free_block_bdev(struct zram *zram, unsigned long blk_idx)
{
	int was_set;

	was_set = test_and_clear_bit(blk_idx, zram->bitmap);
	WARN_ON_ONCE(!was_set);
}

static void zram_page_end_io(struct bio *bio)
{
	struct page *page = bio->bi_io_vec[0].bv_page;

	page_endio(page, op_is_write(bio_op(bio)),
			bio->bi_error);
	bio_put(bio);
}

/*
 * Returns 1 if the submission is successful.
 */
static int read_from_bdev_async(struct zram *zram, struct bio_vec *bvec,
			unsigned long entry, struct bio *parent)
{
	struct bio *bio;

	bio = bio_alloc(GFP_ATOMIC, 1);
	if (!bio)
		return -ENOMEM;

	bio->bi_iter.bi_sector = entry * (PAGE_SIZE >> 9);
	bio->bi_bdev = zram->bdev;
	if (bio_add_page(bio, bvec->bv_page, bvec->bv_len,
			 bvec->bv_offset) != bvec->bv_len) {
		bio_put(bio);
		return -EIO;
	}

	if (!parent) {
		bio->bi_opf = REQ_OP_READ;
		bio->bi_end_io = zram_page_end_io;
	} else {
		bio->bi_opf = parent->bi_opf;
		bio_chain(bio, parent);
	}

	submit_bio(bio);
	return 1;
}

#define PAGE_WB_SIG "page_index="

#define PAGE_WRITEBACK 0
#define HUGE_WRITEBACK 1
#define IDLE_WRITEBACK 2
#define FILTERED_IDLE_WRITEBACK 3

/* Extended source syntax: idle <max_pages> [idle_count]. */
static int writeback_parse_filter(const char *buf, size_t len,
		unsigned long *max_pages, unsigned int *idle_count)
{
	char *args, *arg, *argbuf;
	int ret = -EINVAL;

	if (len && buf[len - 1] == '\n')
		len--;
	if (!len || memchr(buf, '\n', len) || memchr(buf, '\0', len))
		return -EINVAL;

	args = argbuf = kstrndup(buf, len, GFP_KERNEL);
	if (!argbuf)
		return -ENOMEM;

	arg = strsep(&args, " ");
	if (strcmp(arg, "idle"))
		goto out;
	arg = strsep(&args, " ");
	if (!arg || kstrtoul(arg, 10, max_pages))
		goto out;
	if (args) {
		arg = strsep(&args, " ");
		if (kstrtouint(arg, 10, idle_count) || args)
			goto out;
		*idle_count = min_t(unsigned int, *idle_count, ZRAM_IDLE_COUNT_MAX);
	}
	ret = 0;
out:
	kfree(argbuf);
	return ret;
}

static bool zram_writeback_match(struct zram *zram, u32 index, int mode,
		unsigned int idle_count)
{
	if (!zram_allocated(zram, index) ||
	    zram_test_flag(zram, index, ZRAM_WB) ||
	    zram_test_flag(zram, index, ZRAM_SAME) ||
	    zram_test_flag(zram, index, ZRAM_UNDER_WB))
		return false;

	switch (mode) {
	case FILTERED_IDLE_WRITEBACK:
		if (!zram_test_flag(zram, index, ZRAM_COMPRESS_LOW) ||
		    zram_idle_count(zram, index) < idle_count)
			return false;
		/* fall through */
	case IDLE_WRITEBACK:
		return zram_test_flag(zram, index, ZRAM_IDLE);
	case HUGE_WRITEBACK:
		return zram_test_flag(zram, index, ZRAM_HUGE);
	default:
		return true;
	}
}

#ifdef CONFIG_ZRAM_POOL_OBSERVER
int zram_pool_observer_slot(struct zram *zram, u32 index, s64 *access_ns)
{
	bool eligible;

	if (!zram_slot_trylock(zram, index))
		return -EBUSY;

	eligible = zram_writeback_match(zram, index,
					FILTERED_IDLE_WRITEBACK, 1);
	*access_ns = 0;
#if defined(CONFIG_ZRAM_MEMORY_TRACKING) || defined(CONFIG_ZRAM_ACCESS_TRACKING)
	if (eligible)
		*access_ns = ktime_to_ns(zram->table[index].ac_time);
#endif
	zram_slot_unlock(zram, index);
	return eligible;
}
#endif

#define ZRAM_WB_BATCH_SIZE 32
#define ZRAM_WB_MAX_INFLIGHT 4

/* Also serializes submission commitment against end_io error publication. */
static DEFINE_SPINLOCK(zram_wb_done_lock);
static LIST_HEAD(zram_wb_done_list);
static DECLARE_WAIT_QUEUE_HEAD(zram_wb_done_wait);
static struct task_struct *zram_wb_thread;

struct zram_wb_ctx {
	struct zram *zram;
	struct zram_wb_exec *req;
	wait_queue_head_t wait;
	/* Protected by zram_wb_done_lock. */
	u64 installed_pages;
	u64 invalidated_pages;
	unsigned int in_flight;
	unsigned int pending_pages;
	int io_error;
};

/* Request-private storage; never allocate pages under a slot bit_spinlock. */
struct zram_wb_batch {
	struct zram_wb_ctx *ctx;
	struct list_head done;
	struct bio bio;
	struct page *pages[ZRAM_WB_BATCH_SIZE];
	struct bio_vec vecs[ZRAM_WB_BATCH_SIZE];
	struct {
		u32 index;
		unsigned long blk_idx;
	} entries[ZRAM_WB_BATCH_SIZE];
	unsigned int capacity;
	unsigned int nr;
	unsigned int submitted;
	int error;
	bool busy;
};

/* wb_mutex excludes both budget setters for the entire reservation lifetime. */
static unsigned int zram_wb_reserve(struct zram *zram, unsigned int nr)
{
	u64 units = 1ULL << (PAGE_SHIFT - 12);

	spin_lock(&zram->wb_limit_lock);
	if (zram->wb_limit_enable) {
		nr = min_t(u64, nr, zram->bd_wb_limit / units);
		zram->bd_wb_limit -= nr * units;
	}
	spin_unlock(&zram->wb_limit_lock);
	return nr;
}

static void zram_wb_refund(struct zram *zram, unsigned int nr)
{
	spin_lock(&zram->wb_limit_lock);
	if (zram->wb_limit_enable)
		zram->bd_wb_limit += (u64)nr << (PAGE_SHIFT - 12);
	spin_unlock(&zram->wb_limit_lock);
}

/* Record the first terminal cause; cleanup/caps must not replace an error. */
static int zram_wb_stop(struct zram_wb_exec *req, u32 reason, int err, u32 stage)
{
	if (!req->stop_reason) {
		req->stop_reason = reason;
		req->op_errno = err;
		req->error_stage = stage;
	}
	return err;
}

/* Also releases all unused slots; each selection is finalized exactly once. */
static unsigned int zram_wb_complete(struct zram *zram,
		struct zram_wb_batch *batch, unsigned int submitted, int err,
		unsigned int *invalidated)
{
	unsigned int i, installed = 0;

	for (i = 0; i < batch->nr; i++) {
		u32 index = batch->entries[i].index;
		unsigned long blk_idx = batch->entries[i].blk_idx;
		bool valid;

		zram_slot_lock(zram, index);
		/*
		 * UNDER_WB belongs to this request (wb_mutex). Free/replacement
		 * preserves it but clears IDLE; idle_store and recompression skip
		 * it. Reads clear IDLE under this same lock BEFORE reading. Thus
		 * IDLE cannot become true again after any invalidating operation,
		 * even if the same handle is reused (no handle-based ABA check).
		 */
		valid = zram_allocated(zram, index) &&
			zram_test_flag(zram, index, ZRAM_UNDER_WB) &&
			zram_test_flag(zram, index, ZRAM_IDLE);
		if (!valid)
			(*invalidated)++;
		if (i < submitted && !err && valid) {
			zram_free_page(zram, index);
			zram_set_flag(zram, index, ZRAM_WB);
			zram_set_element(zram, index, blk_idx);
			atomic64_inc(&zram->stats.pages_stored);
			atomic64_inc(&zram->stats.bd_count);
			blk_idx = 0;
			installed++;
		}
		/* Never clear the replacement object's idle count or other flags. */
		zram_clear_flag(zram, index, ZRAM_UNDER_WB);
		zram_clear_flag(zram, index, ZRAM_IDLE);
		zram_slot_unlock(zram, index);
		if (blk_idx)
			free_block_bdev(zram, blk_idx);
	}
	batch->nr = 0;
	return installed;
}

static void zram_wb_end_io(struct bio *bio)
{
	struct zram_wb_batch *batch = bio->bi_private;
	struct zram_wb_ctx *ctx = batch->ctx;
	unsigned long flags;

	spin_lock_irqsave(&zram_wb_done_lock, flags);
	batch->error = bio->bi_error;
	if (batch->error && !ctx->io_error) {
		WRITE_ONCE(ctx->io_error, batch->error);
		wake_up_all(&ctx->wait);
	}
	list_add_tail(&batch->done, &zram_wb_done_list);
	wake_up(&zram_wb_done_wait);
	spin_unlock_irqrestore(&zram_wb_done_lock, flags);
}

static bool zram_wb_reap_one(void)
{
	struct zram_wb_batch *batch;
	struct zram_wb_ctx *ctx;
	unsigned int installed, invalidated = 0;
	unsigned long flags;

	spin_lock_irqsave(&zram_wb_done_lock, flags);
	if (list_empty(&zram_wb_done_list)) {
		spin_unlock_irqrestore(&zram_wb_done_lock, flags);
		return false;
	}
	batch = list_first_entry(&zram_wb_done_list, struct zram_wb_batch, done);
	list_del(&batch->done);
	spin_unlock_irqrestore(&zram_wb_done_lock, flags);

	/* The waiting owner pins init_lock and wb_mutex; never take them here. */
	ctx = batch->ctx;
	bio_reset(&batch->bio);
	installed = zram_wb_complete(ctx->zram, batch, batch->submitted,
				    batch->error, &invalidated);

	spin_lock_irqsave(&zram_wb_done_lock, flags);
	ctx->installed_pages += installed;
	ctx->invalidated_pages += invalidated;
	ctx->pending_pages -= batch->submitted;
	batch->busy = false;
	WRITE_ONCE(ctx->in_flight, ctx->in_flight - 1);
	/* No access to the owner or batch after dropping the publication lock. */
	wake_up_all(&ctx->wait);
	spin_unlock_irqrestore(&zram_wb_done_lock, flags);
	return true;
}

static int zram_wb_completion_thread(void *unused)
{
	for (;;) {
		/* kthreads block signals by default; idle waits need not add load. */
		wait_event_interruptible(zram_wb_done_wait, kthread_should_stop() ||
					 !list_empty(&zram_wb_done_list));
		while (zram_wb_reap_one())
			cond_resched();
		if (kthread_should_stop())
			return 0;
	}
}

static int zram_wb_check_stop(struct zram_wb_ctx *ctx)
{
	int err = READ_ONCE(ctx->io_error);

	if (err)
		return err; /* Published to the ABI after drain, with precedence. */
	if (signal_pending(current))
		return zram_wb_stop(ctx->req, ZRAM_WB_STOP_INTERRUPTED, -EINTR,
				    ZRAM_WB_STAGE_NONE);
	return 0;
}

static void zram_wb_state(struct zram_wb_ctx *ctx, u64 *installed,
		unsigned int *pending, unsigned int *in_flight)
{
	unsigned long flags;

	spin_lock_irqsave(&zram_wb_done_lock, flags);
	*installed = ctx->installed_pages;
	*pending = ctx->pending_pages;
	*in_flight = ctx->in_flight;
	spin_unlock_irqrestore(&zram_wb_done_lock, flags);
}

static int zram_wb_wait(struct zram_wb_ctx *ctx, unsigned int in_flight)
{
	wait_event_interruptible(ctx->wait,
		READ_ONCE(ctx->in_flight) != in_flight || READ_ONCE(ctx->io_error));
	return zram_wb_check_stop(ctx);
}

static int zram_wb_drain(struct zram_wb_ctx *ctx, int err)
{
	struct zram_wb_exec *req = ctx->req;
	unsigned long flags;

	wait_event(ctx->wait, !READ_ONCE(ctx->in_flight));
	/* Pair with the final wakeup before releasing the stack waitqueue. */
	spin_lock_irqsave(&zram_wb_done_lock, flags);
	req->installed_pages += ctx->installed_pages;
	req->invalidated_pages += ctx->invalidated_pages;
	if (ctx->io_error) {
		err = ctx->io_error;
		req->stop_reason = ZRAM_WB_STOP_ERROR;
		req->op_errno = err;
		req->error_stage = ZRAM_WB_STAGE_IO;
	}
	spin_unlock_irqrestore(&zram_wb_done_lock, flags);
	return err ? err : zram_wb_check_stop(ctx);
}

static int zram_wb_submit(struct zram_wb_ctx *ctx, struct zram_wb_batch **building)
{
	struct zram_wb_batch *batch = *building;
	struct zram *zram = ctx->zram;
	struct zram_wb_exec *req = ctx->req;
	unsigned long flags;
	unsigned int i, nr;
	bool limited;
	int err;

	if (!batch || !batch->nr)
		return 0;
	err = zram_wb_check_stop(ctx);
	if (err)
		return err;

	nr = zram_wb_reserve(zram, batch->nr);
	limited = nr < batch->nr;
	if (!nr)
		return zram_wb_stop(req, ZRAM_WB_STOP_GLOBAL_LIMIT, -EIO,
				    ZRAM_WB_STAGE_NONE);

	/* This Linux 4.9 BIO and its vectors are embedded in the batch. */
	bio_init(&batch->bio);
	batch->bio.bi_io_vec = batch->vecs;
	batch->bio.bi_max_vecs = ZRAM_WB_BATCH_SIZE;
	batch->bio.bi_bdev = zram->bdev;
	batch->bio.bi_iter.bi_sector = (sector_t)batch->entries[0].blk_idx * SECTORS_PER_PAGE;
	batch->bio.bi_private = batch;
	batch->bio.bi_end_io = zram_wb_end_io;
	bio_set_op_attrs(&batch->bio, REQ_OP_WRITE, REQ_SYNC);
	for (i = 0; i < nr; i++) {
		if (bio_add_page(&batch->bio, batch->pages[i], PAGE_SIZE, 0) != PAGE_SIZE) {
			err = zram_wb_stop(req, ZRAM_WB_STOP_ERROR, -EIO,
					   ZRAM_WB_STAGE_BIO_BUILD);
			goto refund;
		}
	}

	spin_lock_irqsave(&zram_wb_done_lock, flags);
	err = zram_wb_check_stop(ctx);
	if (!err) {
		batch->submitted = nr;
		batch->busy = true;
		ctx->pending_pages += nr;
		WRITE_ONCE(ctx->in_flight, ctx->in_flight + 1);
		atomic64_add(nr, &zram->stats.bd_writes);
		req->submitted_pages += nr;
		*building = NULL;
	}
	spin_unlock_irqrestore(&zram_wb_done_lock, flags);
	if (err)
		goto refund;

	/* Commitment is irrevocable; submit_bio can invoke end_io inline. */
	submit_bio(&batch->bio);
	if (limited)
		return zram_wb_stop(req, ZRAM_WB_STOP_GLOBAL_LIMIT, -EIO,
				    ZRAM_WB_STAGE_NONE);
	return 0;

refund:
	bio_reset(&batch->bio);
	zram_wb_refund(zram, nr);
	return err;
}

static struct zram_wb_batch *zram_wb_get_batch(struct zram_wb_ctx *ctx,
		struct zram_wb_batch **batches, unsigned int capacity)
{
	struct zram_wb_batch *batch;
	unsigned long flags;
	unsigned int i, in_flight;
	int err;

	for (;;) {
		err = zram_wb_check_stop(ctx);
		if (err)
			return ERR_PTR(err);
		spin_lock_irqsave(&zram_wb_done_lock, flags);
		for (i = 0; i < ZRAM_WB_MAX_INFLIGHT; i++) {
			if (!batches[i] || !batches[i]->busy)
				break;
		}
		in_flight = ctx->in_flight;
		spin_unlock_irqrestore(&zram_wb_done_lock, flags);
		if (i < ZRAM_WB_MAX_INFLIGHT)
			break;
		err = zram_wb_wait(ctx, in_flight);
		if (err)
			return ERR_PTR(err);
	}
	if (batches[i])
		return batches[i];

	batch = kzalloc(sizeof(*batch), GFP_NOIO);
	if (batch) {
		batch->ctx = ctx;
		batches[i] = batch;
		while (batch->capacity < capacity) {
			struct page *page;

			err = zram_wb_check_stop(ctx);
			if (err)
				return ERR_PTR(err);
			page = alloc_page(GFP_NOIO);
			if (!page)
				break;
			batch->pages[batch->capacity++] = page;
		}
		if (batch->capacity)
			return batch;
		batches[i] = NULL;
		kfree(batch);
	}

	/* If a reusable buffer is busy, progress need not depend on allocation. */
	if (in_flight) {
		err = zram_wb_wait(ctx, in_flight);
		if (err)
			return ERR_PTR(err);
		spin_lock_irqsave(&zram_wb_done_lock, flags);
		for (i = 0; i < ZRAM_WB_MAX_INFLIGHT; i++) {
			if (batches[i] && batches[i]->capacity && !batches[i]->busy) {
				batch = batches[i];
				break;
			}
		}
		spin_unlock_irqrestore(&zram_wb_done_lock, flags);
		if (i < ZRAM_WB_MAX_INFLIGHT)
			return batch;
	}
	return ERR_PTR(zram_wb_stop(ctx->req, ZRAM_WB_STOP_ERROR, -ENOMEM,
				   ZRAM_WB_STAGE_ALLOC));
}

/* With a policy, age replaces v1 mode/idle-mark selection, not B accounting. */
static bool zram_wb_policy_match(struct zram *zram, u32 index,
		struct zram_wb_exec *req, struct zram_wb_policy_exec *policy,
		u64 sample_ns)
{
	if (!policy)
		return zram_writeback_match(zram, index, req->mode, req->idle_count);
#ifdef CONFIG_ZRAM_ACCESS_TRACKING
	if (zram_writeback_match(zram, index, PAGE_WRITEBACK, 0)) {
		s64 access_ns = ktime_to_ns(zram->table[index].ac_time);

		return access_ns > 0 && access_ns <= sample_ns &&
			sample_ns - access_ns >= policy->min_age_ns;
	}
#endif
	return false;
}

/* init_lock is held for the whole call, including identity validation by EXEC. */
static int zram_writeback_engine_policy(struct zram *zram, struct zram_wb_exec *req,
		struct zram_wb_policy_exec *policy)
{
	u64 nr_pages = zram->disksize >> PAGE_SHIFT;
	u64 index = policy ? policy->start_index : req->page_index;
	u64 device_pages = nr_pages;
	u64 sample_ns = ktime_to_ns(ktime_get_boottime());
	struct zram_wb_batch *batches[ZRAM_WB_MAX_INFLIGHT] = { NULL };
	struct zram_wb_batch *batch = NULL;
	struct zram_wb_ctx ctx = { .zram = zram, .req = req };
	unsigned long blk_idx = 0;
	unsigned int i, capacity;
	int err = 0;

	/* All slot helpers take u32 indices; reject rather than silently truncate. */
	if (nr_pages > (1ULL << 32))
		return zram_wb_stop(req, ZRAM_WB_STOP_ERROR, -EOVERFLOW,
				    ZRAM_WB_STAGE_NONE);
	if (policy) {
		nr_pages = min_t(u64, nr_pages, policy->max_scanned_pages);
	} else if (req->mode == PAGE_WRITEBACK) {
		if (index >= nr_pages)
			return zram_wb_stop(req, ZRAM_WB_STOP_ERROR, -EINVAL,
					    ZRAM_WB_STAGE_NONE);
		nr_pages = 1;
	}
	if (!req->max_attempt_pages || !req->max_installed_pages)
		return zram_wb_stop(req, ZRAM_WB_STOP_NO_WORK, 0, ZRAM_WB_STAGE_NONE);

	if (mutex_lock_interruptible(&zram->wb_mutex))
		return zram_wb_stop(req, ZRAM_WB_STOP_INTERRUPTED, -EINTR,
				    ZRAM_WB_STAGE_NONE);
	init_waitqueue_head(&ctx.wait);
	capacity = min_t(u64, ZRAM_WB_BATCH_SIZE, req->max_installed_pages);
	capacity = min_t(u64, capacity, req->max_attempt_pages);

	for (; nr_pages; nr_pages--) {
		u64 installed;
		unsigned int pending, in_flight, n;
		bool scanned = false;
		bool match;

retry:
		err = zram_wb_check_stop(&ctx);
		if (err)
			break;
		zram_wb_state(&ctx, &installed, &pending, &in_flight);
		if (installed == req->max_installed_pages ||
		    req->submitted_pages == req->max_attempt_pages)
			break;

		/* A pending installation may fail validation; don't skip this index. */
		if (installed + pending == req->max_installed_pages) {
			err = zram_wb_wait(&ctx, in_flight);
			if (err)
				break;
			goto retry;
		}

		if (!scanned) {
			scanned = true;
			req->scanned_pages++;
			if (policy)
				policy->next_index = index + 1 == device_pages ? 0 : index + 1;
		}
		/* Do not claim a backing slot for a non-candidate. */
		zram_slot_lock(zram, index);
		match = zram_wb_policy_match(zram, index, req, policy, sample_ns);
		zram_slot_unlock(zram, index);
		if (!match)
			goto next;

		/* Sample in_flight before looking for space, not after failure. */
		blk_idx = alloc_block_bdev(zram);
		if (!blk_idx) {
			if (batch && batch->nr) {
				err = zram_wb_submit(&ctx, &batch);
				if (err)
					break;
				goto retry;
			}
			if (in_flight) {
				err = zram_wb_wait(&ctx, in_flight);
				if (err)
					break;
				goto retry;
			}
			err = zram_wb_stop(req, ZRAM_WB_STOP_BACKING_FULL, -ENOSPC,
					   ZRAM_WB_STAGE_NONE);
			break;
		}
		/* Logical zram adjacency is irrelevant; backing sectors must adjoin. */
		if (batch && batch->nr && blk_idx !=
		    batch->entries[batch->nr - 1].blk_idx + 1) {
			err = zram_wb_submit(&ctx, &batch);
			if (err)
				break;
		}
		if (!batch) {
			batch = zram_wb_get_batch(&ctx, batches, capacity);
			if (IS_ERR(batch)) {
				err = PTR_ERR(batch);
				batch = NULL;
				break;
			}
		}

		err = zram_wb_check_stop(&ctx);
		if (err)
			break;
		zram_slot_lock(zram, index);
		if (!zram_wb_policy_match(zram, index, req, policy, sample_ns)) {
			zram_slot_unlock(zram, index);
			free_block_bdev(zram, blk_idx);
			blk_idx = 0;
			goto next;
		}
		n = batch->nr;
		zram_set_flag(zram, index, ZRAM_UNDER_WB);
		zram_set_flag(zram, index, ZRAM_IDLE);
		req->selected_pages++;
		/* Snapshot and ownership are established under the same slot lock. */
		err = zram_read_from_zspool(zram, batch->pages[n], index);
		if (err) {
			zram_clear_flag(zram, index, ZRAM_UNDER_WB);
			zram_clear_flag(zram, index, ZRAM_IDLE);
			zram_slot_unlock(zram, index);
			zram_wb_stop(req, ZRAM_WB_STOP_ERROR, err, ZRAM_WB_STAGE_SNAPSHOT_READ);
			break;
		}
		batch->entries[n].index = index;
		batch->entries[n].blk_idx = blk_idx;
		batch->nr++;
		blk_idx = 0;
		zram_slot_unlock(zram, index);

		/* Bound attempts and the worst-case number of installations. */
		zram_wb_state(&ctx, &installed, &pending, &in_flight);
		if (batch->nr == batch->capacity ||
		    batch->nr == req->max_installed_pages - installed - pending ||
		    batch->nr == req->max_attempt_pages - req->submitted_pages) {
			err = zram_wb_submit(&ctx, &batch);
			if (err)
				break;
		}
next:
		if (++index == device_pages)
			index = 0;
		if (policy)
			policy->next_index = index;
		cond_resched();
	}
	if (!err)
		err = zram_wb_submit(&ctx, &batch);
	/* Error/signal cleanup only cancels work that never committed. */
	if (batch) {
		unsigned int invalidated = 0;

		zram_wb_complete(zram, batch, 0, -ECANCELED, &invalidated);
		req->invalidated_pages += invalidated;
	}
	if (blk_idx)
		free_block_bdev(zram, blk_idx);
	err = zram_wb_drain(&ctx, err);
	for (i = 0; i < ZRAM_WB_MAX_INFLIGHT; i++) {
		batch = batches[i];
		if (!batch)
			continue;
		while (batch->capacity)
			__free_page(batch->pages[--batch->capacity]);
		kfree(batch);
	}
	mutex_unlock(&zram->wb_mutex);
	if (!err) {
		u32 reason = ZRAM_WB_STOP_COMPLETE;

		/* Ties prefer the installation goal; errors always have precedence. */
		if (req->installed_pages == req->max_installed_pages)
			reason = ZRAM_WB_STOP_INSTALLED_LIMIT;
		else if (req->submitted_pages == req->max_attempt_pages)
			reason = ZRAM_WB_STOP_ATTEMPT_LIMIT;
		else if (policy && req->scanned_pages == policy->max_scanned_pages)
			reason = ZRAM_WB_STOP_SCANNED_LIMIT;
		zram_wb_stop(req, reason, 0, ZRAM_WB_STAGE_NONE);
	}
	return err;
}

static int zram_writeback_engine(struct zram *zram, struct zram_wb_exec *req)
{
	return zram_writeback_engine_policy(zram, req, NULL);
}

#ifdef CONFIG_ZRAM_POOL_POLICY
#include "zram_pool_policy.c"
#endif

static ssize_t writeback_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_wb_exec req = { .max_attempt_pages = U64_MAX };
	unsigned long index = 0, max_pages = ULONG_MAX;
	unsigned int idle_count = 1;
	int err;

	if (sysfs_streq(buf, "idle"))
		req.mode = IDLE_WRITEBACK;
	else if (sysfs_streq(buf, "huge"))
		req.mode = HUGE_WRITEBACK;
	else if (!strncmp(buf, "idle ", 5)) {
		err = writeback_parse_filter(buf, len, &max_pages, &idle_count);
		if (err)
			return err;
		req.mode = FILTERED_IDLE_WRITEBACK;
	} else {
		if (strncmp(buf, PAGE_WB_SIG, sizeof(PAGE_WB_SIG) - 1))
			return -EINVAL;
		if (kstrtoul(buf + sizeof(PAGE_WB_SIG) - 1, 10, &index))
			return -EINVAL;
		req.mode = PAGE_WRITEBACK;
	}
	req.page_index = index;
	req.max_installed_pages = max_pages;
	req.idle_count = idle_count;

	down_read(&zram->init_lock);
	if (!init_done(zram))
		err = -EINVAL;
	else if (!zram->backing_dev)
		err = -ENODEV;
	else
		err = zram_writeback_engine(zram, &req);
	up_read(&zram->init_lock);
	return err ? err : len;
}

struct zram_work {
	struct work_struct work;
	struct zram *zram;
	unsigned long entry;
	struct bio *bio;
	struct bio_vec bvec;
};

#if PAGE_SIZE != 4096
static void zram_sync_read(struct work_struct *work)
{
	struct zram_work *zw = container_of(work, struct zram_work, work);
	struct zram *zram = zw->zram;
	unsigned long entry = zw->entry;
	struct bio *bio = zw->bio;

	read_from_bdev_async(zram, &zw->bvec, entry, bio);
}

/*
 * Block layer want one ->submit_bio to be active at a time, so if we use
 * chained IO with parent IO in same context, it's a deadlock. To avoid that,
 * use a worker thread context.
 */
static int read_from_bdev_sync(struct zram *zram, struct bio_vec *bvec,
				unsigned long entry, struct bio *bio)
{
	struct zram_work work;

	work.bvec = *bvec;
	work.zram = zram;
	work.entry = entry;
	work.bio = bio;

	INIT_WORK_ONSTACK(&work.work, zram_sync_read);
	queue_work(system_unbound_wq, &work.work);
	flush_work(&work.work);
	destroy_work_on_stack(&work.work);

	return 1;
}
#else
static int read_from_bdev_sync(struct zram *zram, struct bio_vec *bvec,
				unsigned long entry, struct bio *bio)
{
	WARN_ON(1);
	return -EIO;
}
#endif

static int read_from_bdev(struct zram *zram, struct bio_vec *bvec,
			unsigned long entry, struct bio *parent, bool sync)
{
	atomic64_inc(&zram->stats.bd_reads);
	if (sync)
		return read_from_bdev_sync(zram, bvec, entry, parent);
	else
		return read_from_bdev_async(zram, bvec, entry, parent);
}
#else
static inline void reset_bdev(struct zram *zram) {};
static int read_from_bdev(struct zram *zram, struct bio_vec *bvec,
			unsigned long entry, struct bio *parent, bool sync)
{
	return -EIO;
}

static void free_block_bdev(struct zram *zram, unsigned long blk_idx) {};
#endif

#ifdef CONFIG_ZRAM_WRITEBACK_IOCTL
static int zram_wb_exec_validate(const struct zram_wb_exec *req)
{
	if (req->size != sizeof(*req))
		return -EINVAL;
	if (req->version != ZRAM_WB_ABI_VERSION)
		return -EPROTONOSUPPORT;
	if (req->flags || !req->request_id || req->reserved0 ||
	    memchr_inv(req->reserved, 0, sizeof(req->reserved)) ||
	    memchr_inv(&req->scanned_pages, 0,
		       sizeof(*req) - offsetof(struct zram_wb_exec, scanned_pages)))
		return -EINVAL;
	if (req->mode > ZRAM_WB_MODE_FILTERED_IDLE ||
	    req->max_installed_pages > req->max_attempt_pages)
		return -EINVAL;
	if (req->mode == ZRAM_WB_MODE_FILTERED_IDLE) {
		if (req->idle_count > ZRAM_IDLE_COUNT_MAX)
			return -EINVAL;
	} else if (req->idle_count) {
		return -EINVAL;
	}
	if ((req->mode != ZRAM_WB_MODE_PAGE && req->page_index) ||
	    req->page_index > U32_MAX)
		return -EINVAL;
	return 0;
}

static int zram_wb_exec_ioctl(struct zram *zram, void __user *argp)
{
	struct zram_wb_exec req;
	u64 start;
	int err;

	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;
	err = zram_wb_exec_validate(&req);
	if (err)
		return err;

	start = ktime_get_ns();
	down_read(&zram->init_lock);
	if (req.expected_instance != zram->wb_instance ||
	    req.expected_generation != zram->wb_generation)
		zram_wb_stop(&req, ZRAM_WB_STOP_STALE, -ESTALE, ZRAM_WB_STAGE_NONE);
	else if (!init_done(zram) || !zram->backing_dev)
		zram_wb_stop(&req, ZRAM_WB_STOP_NOT_READY, -ENODEV, ZRAM_WB_STAGE_NONE);
	else
		zram_writeback_engine(zram, &req);
	up_read(&zram->init_lock);
	req.duration_ns = ktime_get_ns() - start;

	/* Effects and physical-write charges survive copyout failure. No restart. */
	return copy_to_user(argp, &req, sizeof(req)) ? -EFAULT : 0;
}

static int zram_wb_status_ioctl(struct zram *zram, void __user *argp)
{
	struct zram_wb_status status;

	if (copy_from_user(&status, argp, sizeof(status)))
		return -EFAULT;
	if (status.size != sizeof(status))
		return -EINVAL;
	if (status.version != ZRAM_WB_ABI_VERSION)
		return -EPROTONOSUPPORT;
	if (memchr_inv(&status.flags, 0,
		       sizeof(status) - offsetof(struct zram_wb_status, flags)))
		return -EINVAL;

	status.capabilities = ZRAM_WB_CAP_EXEC | ZRAM_WB_CAP_STATUS |
		ZRAM_WB_CAP_FILTERED_IDLE | ZRAM_WB_CAP_DUAL_LIMIT;
	status.page_size = PAGE_SIZE;
	down_read(&zram->init_lock);
	status.instance = zram->wb_instance;
	status.generation = zram->wb_generation;
	status.disksize_bytes = zram->disksize;
	if (init_done(zram)) {
		status.state_flags |= ZRAM_WB_STATE_INITIALIZED;
		status.mem_used_bytes = (u64)zs_get_total_pages(zram->mem_pool) << PAGE_SHIFT;
	}
	if (zram->backing_dev)
		status.state_flags |= ZRAM_WB_STATE_BACKING;
	spin_lock(&zram->wb_limit_lock);
	if (zram->wb_limit_enable)
		status.state_flags |= ZRAM_WB_STATE_GLOBAL_LIMIT;
	status.wb_limit_remaining_4k = zram->bd_wb_limit;
	spin_unlock(&zram->wb_limit_lock);
	/* Individually sampled: no all-fields-coherent statistics guarantee. */
	status.pages_stored = atomic64_read(&zram->stats.pages_stored);
	status.same_pages = atomic64_read(&zram->stats.same_pages);
	status.huge_pages = atomic64_read(&zram->stats.huge_pages);
	status.lowratio_pages = atomic64_read(&zram->stats.lowratio_pages);
	status.bd_count_pages = atomic64_read(&zram->stats.bd_count);
	status.bd_reads_pages = atomic64_read(&zram->stats.bd_reads);
	status.bd_writes_pages = atomic64_read(&zram->stats.bd_writes);
	status.compr_data_bytes = atomic64_read(&zram->stats.compr_data_size);
	up_read(&zram->init_lock);
	return copy_to_user(argp, &status, sizeof(status)) ? -EFAULT : 0;
}
#endif

static int zram_ioctl(struct block_device *bdev, fmode_t mode,
		unsigned int cmd, unsigned long arg)
{
#ifdef CONFIG_ZRAM_WRITEBACK_IOCTL
	struct zram *zram = bdev->bd_disk->private_data;
	void __user *argp = (void __user *)arg;

	switch (cmd) {
#ifdef CONFIG_ZRAM_POOL_POLICY
	case ZRAM_IOC_WB_POLICY_EXEC:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (!(mode & FMODE_WRITE))
			return -EBADF;
		return zram_wb_policy_ioctl(zram, argp);
#endif
	case ZRAM_IOC_WB_EXEC:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		if (!(mode & FMODE_WRITE))
			return -EBADF;
		return zram_wb_exec_ioctl(zram, argp);
	case ZRAM_IOC_WB_STATUS:
		if (!capable(CAP_SYS_ADMIN))
			return -EPERM;
		return zram_wb_status_ioctl(zram, argp);
	default:
		/* Known command number with a malformed size/direction is not legacy. */
		if (_IOC_TYPE(cmd) == 'Z' &&
		    (_IOC_NR(cmd) == 0x20 || _IOC_NR(cmd) == 0x21 ||
		     _IOC_NR(cmd) == 0x22))
			return -EINVAL;
	}
#endif
	/* Block-layer native/compat fallbacks turn this into user-visible ENOTTY. */
	return -ENOIOCTLCMD;
}

#ifdef CONFIG_COMPAT
static int zram_compat_ioctl(struct block_device *bdev, fmode_t mode,
		unsigned int cmd, unsigned long arg)
{
	return zram_ioctl(bdev, mode, cmd, (unsigned long)compat_ptr(arg));
}
#endif

#if defined(CONFIG_ZRAM_MEMORY_TRACKING) || defined(CONFIG_ZRAM_POOL_OBSERVER)
static struct dentry *zram_debugfs_root;

static void zram_debugfs_create(void)
{
	zram_debugfs_root = debugfs_create_dir("zram", NULL);
}

static void zram_debugfs_destroy(void)
{
	debugfs_remove_recursive(zram_debugfs_root);
}

#else
static void zram_debugfs_create(void) { }
static void zram_debugfs_destroy(void) { }
#endif

static void zram_accessed(struct zram *zram, u32 index)
{
	zram_clear_flag(zram, index, ZRAM_IDLE);
#if defined(CONFIG_ZRAM_MEMORY_TRACKING) || defined(CONFIG_ZRAM_ACCESS_TRACKING)
	zram->table[index].ac_time = ktime_get_boottime();
#endif
}

#ifdef CONFIG_ZRAM_MEMORY_TRACKING
static ssize_t read_block_state(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	char *kbuf;
	ssize_t index, written = 0;
	struct zram *zram = file->private_data;
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	struct timespec64 ts;

	kbuf = kvmalloc(count, GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		kvfree(kbuf);
		return -EINVAL;
	}

	for (index = *ppos; index < nr_pages; index++) {
		int copied;

		zram_slot_lock(zram, index);
		if (!zram_allocated(zram, index))
			goto next;

		ts = ktime_to_timespec64(zram->table[index].ac_time);
		copied = snprintf(kbuf + written, count,
			"%12zd %12lld.%06lu %c%c%c%c\n",
			index, (s64)ts.tv_sec,
			ts.tv_nsec / NSEC_PER_USEC,
			zram_test_flag(zram, index, ZRAM_SAME) ? 's' : '.',
			zram_test_flag(zram, index, ZRAM_WB) ? 'w' : '.',
			zram_test_flag(zram, index, ZRAM_HUGE) ? 'h' : '.',
			zram_test_flag(zram, index, ZRAM_IDLE) ? 'i' : '.');

		if (count <= copied) {
			zram_slot_unlock(zram, index);
			break;
		}
		written += copied;
		count -= copied;
next:
		zram_slot_unlock(zram, index);
		*ppos += 1;
	}

	up_read(&zram->init_lock);
	if (copy_to_user(buf, kbuf, written))
		written = -EFAULT;
	kvfree(kbuf);

	return written;
}

static const struct file_operations proc_zram_block_state_op = {
	.open = simple_open,
	.read = read_block_state,
	.llseek = default_llseek,
};

#endif

#if defined(CONFIG_ZRAM_MEMORY_TRACKING) || defined(CONFIG_ZRAM_POOL_OBSERVER)
static void zram_debugfs_register(struct zram *zram)
{
	if (IS_ERR_OR_NULL(zram_debugfs_root))
		return;

	zram->debugfs_dir = debugfs_create_dir(zram->disk->disk_name,
						zram_debugfs_root);
	if (IS_ERR_OR_NULL(zram->debugfs_dir))
		return;
#ifdef CONFIG_ZRAM_MEMORY_TRACKING
	debugfs_create_file("block_state", 0400, zram->debugfs_dir,
				zram, &proc_zram_block_state_op);
#endif
#ifdef CONFIG_ZRAM_POOL_OBSERVER
	zram_pool_observer_register(zram);
#endif
}

static void zram_debugfs_unregister(struct zram *zram)
{
	debugfs_remove_recursive(zram->debugfs_dir);
}
#else
static void zram_debugfs_register(struct zram *zram) { }
static void zram_debugfs_unregister(struct zram *zram) { }
#endif

/*
 * We switched to per-cpu streams and this attr is not needed anymore.
 * However, we will keep it around for some time, because:
 * a) we may revert per-cpu streams in the future
 * b) it's visible to user space and we need to follow our 2 years
 *    retirement rule; but we already have a number of 'soon to be
 *    altered' attrs, so max_comp_streams need to wait for the next
 *    layoff cycle.
 */
static ssize_t max_comp_streams_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", num_online_cpus());
}

static ssize_t max_comp_streams_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	return len;
}

#ifdef CONFIG_ZRAM_MULTI_COMP
/*
 * Parse "key=value" pairs, in-place. Kernel 4.14+ has next_arg() in
 * lib/cmdline.c; provide a local copy for this 4.9 tree.
 */
static char *zram_next_arg(char *args, char **param, char **val)
{
	unsigned int i, equals = 0;
	int in_quote = 0, quoted = 0;
	char *next;

	if (*args == '"') {
		args++;
		in_quote = 1;
		quoted = 1;
	}

	for (i = 0; args[i]; i++) {
		if (isspace(args[i]) && !in_quote)
			break;

		if (equals == 0) {
			if (args[i] == '=')
				equals = i;
		}

		if (args[i] == '"')
			in_quote = !in_quote;
	}

	*param = args;
	if (!equals)
		*val = NULL;
	else {
		args[equals] = '\0';
		*val = args + equals + 1;

		/* Don't include quotes in value. */
		if (**val == '"') {
			(*val)++;
			if (args[i - 1] == '"')
				args[i - 1] = '\0';
		}
	}
	if (quoted && args[i - 1] == '"')
		args[i - 1] = '\0';

	if (args[i]) {
		args[i] = '\0';
		next = args + i + 1;
	} else
		next = args + i;

	/* Chew up trailing spaces. */
	return skip_spaces(next);
}
#endif

static void comp_algorithm_set(struct zram *zram, u32 prio, const char *alg)
{
	/* Do not free statically defined compression algorithms */
	if (zram->comp_algs[prio] != default_compressor)
		kfree(zram->comp_algs[prio]);

	zram->comp_algs[prio] = alg;
}

static ssize_t __comp_algorithm_show(struct zram *zram, u32 prio, char *buf)
{
	ssize_t sz;

	down_read(&zram->init_lock);
	sz = zcomp_available_show(zram->comp_algs[prio], buf);
	up_read(&zram->init_lock);

	return sz;
}

static int __comp_algorithm_store(struct zram *zram, u32 prio, const char *buf)
{
	char *compressor;
	size_t sz;

	sz = strlen(buf);
	if (sz >= CRYPTO_MAX_ALG_NAME)
		return -E2BIG;

	compressor = kstrdup(buf, GFP_KERNEL);
	if (!compressor)
		return -ENOMEM;

	/* ignore trailing newline */
	if (sz > 0 && compressor[sz - 1] == '\n')
		compressor[sz - 1] = 0x00;

	if (!zcomp_available_algorithm(compressor)) {
		kfree(compressor);
		return -EINVAL;
	}

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		up_write(&zram->init_lock);
		kfree(compressor);
		pr_info("Can't change algorithm for initialized device\n");
		return -EBUSY;
	}

	comp_algorithm_set(zram, prio, compressor);
	up_write(&zram->init_lock);
	return 0;
}

static ssize_t comp_algorithm_show(struct device *dev,
				   struct device_attribute *attr,
				   char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return __comp_algorithm_show(zram, ZRAM_PRIMARY_COMP, buf);
}

static ssize_t comp_algorithm_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf,
				    size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	int ret;

	ret = __comp_algorithm_store(zram, ZRAM_PRIMARY_COMP, buf);
	return ret ? ret : len;
}

#ifdef CONFIG_ZRAM_MULTI_COMP
static ssize_t recomp_immediate_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(zram->recomp_immediate));
}

static ssize_t recomp_immediate_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	unsigned int budget;
	int ret;

	ret = kstrtouint(buf, 10, &budget);
	if (ret)
		return ret;
	if (budget >= ZRAM_MAX_COMPS)
		return -EINVAL;

	down_write(&zram->init_lock);
	WRITE_ONCE(zram->recomp_immediate, budget);
	up_write(&zram->init_lock);
	return len;
}

static ssize_t recomp_algorithm_show(struct device *dev,
				     struct device_attribute *attr,
				     char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t sz = 0;
	u32 prio;

	for (prio = ZRAM_SECONDARY_COMP; prio < ZRAM_MAX_COMPS; prio++) {
		if (!zram->comp_algs[prio])
			continue;

		sz += scnprintf(buf + sz, PAGE_SIZE - sz - 2, "#%d: ", prio);
		sz += __comp_algorithm_show(zram, prio, buf + sz);
	}

	return sz;
}

static ssize_t recomp_algorithm_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf,
				      size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	int prio = ZRAM_SECONDARY_COMP;
	char *args, *param, *val;
	char *alg = NULL;
	int ret;

	args = skip_spaces(buf);
	while (*args) {
		args = zram_next_arg(args, &param, &val);

		if (!val || !*val)
			return -EINVAL;

		if (!strcmp(param, "algo")) {
			alg = val;
			continue;
		}

		if (!strcmp(param, "priority")) {
			ret = kstrtoint(val, 10, &prio);
			if (ret)
				return ret;
			continue;
		}
	}

	if (!alg)
		return -EINVAL;

	if (prio < ZRAM_SECONDARY_COMP || prio >= ZRAM_MAX_COMPS)
		return -EINVAL;

	ret = __comp_algorithm_store(zram, prio, alg);
	return ret ? ret : len;
}
#endif

static ssize_t compact_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}

	zs_compact(zram->mem_pool);
	zram_policy_event(zram);
	up_read(&zram->init_lock);

	return len;
}

static ssize_t io_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			"%8llu %8llu %8llu %8llu\n",
			(u64)atomic64_read(&zram->stats.failed_reads),
			(u64)atomic64_read(&zram->stats.failed_writes),
			(u64)atomic64_read(&zram->stats.invalid_io),
			(u64)atomic64_read(&zram->stats.notify_free));
	up_read(&zram->init_lock);

	return ret;
}

static ssize_t mm_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	struct zs_pool_stats pool_stats;
	u64 orig_size, mem_used = 0;
	long max_used;
	ssize_t ret;

	memset(&pool_stats, 0x00, sizeof(struct zs_pool_stats));

	down_read(&zram->init_lock);
	if (init_done(zram)) {
		mem_used = zs_get_total_pages(zram->mem_pool);
		zs_pool_stats(zram->mem_pool, &pool_stats);
	}

	orig_size = atomic64_read(&zram->stats.pages_stored);
	max_used = atomic_long_read(&zram->stats.max_used_pages);

	ret = scnprintf(buf, PAGE_SIZE,
			"%8llu %8llu %8llu %8lu %8ld %8llu %8lu %8llu %8llu %8llu\n",
			orig_size << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.compr_data_size),
			mem_used << PAGE_SHIFT,
			zram->limit_pages << PAGE_SHIFT,
			max_used << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.same_pages),
			atomic_long_read(&pool_stats.pages_compacted),
			(u64)atomic64_read(&zram->stats.huge_pages),
			(u64)atomic64_read(&zram->stats.huge_pages_since),
			(u64)atomic64_read(&zram->stats.lowratio_pages));
	up_read(&zram->init_lock);

	return ret;
}

static ssize_t low_compress_ratio_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", READ_ONCE(low_compress_ratio));
}

static ssize_t low_compress_ratio_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	unsigned int value;

	if (kstrtouint(buf, 10, &value) || value > 100)
		return -EINVAL;

	/* Existing objects retain their classification until replaced. */
	WRITE_ONCE(low_compress_ratio, value);
	return len;
}

static ssize_t new_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	unsigned long index;

	if (!sysfs_streq(buf, "all"))
		return -EINVAL;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}

	for (index = 0; index < nr_pages; index++) {
		zram_slot_lock(zram, index);
		zram_clear_flag(zram, index, ZRAM_IDLE);
		zram_clear_idle_count(zram, index);
		zram_slot_unlock(zram, index);
	}
	up_read(&zram->init_lock);

	return len;
}

static ssize_t idle_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	unsigned long counts[ZRAM_IDLE_COUNT_MAX + 1] = { 0 };
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	unsigned long index;
	size_t len = 0;

	down_read(&zram->init_lock);
	for (index = 0; index < nr_pages; index++) {
		unsigned int count;

		zram_slot_lock(zram, index);
		if (zram_allocated(zram, index)) {
			count = zram_idle_count(zram, index);
			if (count <= ZRAM_IDLE_COUNT_MAX)
				counts[count]++;
		}
		zram_slot_unlock(zram, index);
	}
	up_read(&zram->init_lock);

	for (index = 1; index <= ZRAM_IDLE_COUNT_MAX; index++)
		len += scnprintf(buf + len, PAGE_SIZE - len, "%lu%s",
				counts[index],
				index == ZRAM_IDLE_COUNT_MAX ? "\n" : " ");
	return len;
}

static ssize_t new_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	unsigned long count = 0;
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	unsigned long index;

	down_read(&zram->init_lock);
	for (index = 0; index < nr_pages; index++) {
		zram_slot_lock(zram, index);
		if (zram_allocated(zram, index) &&
				!zram_idle_count(zram, index))
			count++;
		zram_slot_unlock(zram, index);
	}
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%lu\n", count);
}

#ifdef CONFIG_ZRAM_WRITEBACK
#define FOUR_K(x) ((x) * (1 << (PAGE_SHIFT - 12)))
static ssize_t bd_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
		"%8llu %8llu %8llu\n",
			FOUR_K((u64)atomic64_read(&zram->stats.bd_count)),
			FOUR_K((u64)atomic64_read(&zram->stats.bd_reads)),
			FOUR_K((u64)atomic64_read(&zram->stats.bd_writes)));
	up_read(&zram->init_lock);

	return ret;
}
#endif

static ssize_t debug_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	int version = 1;
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			"version: %d\n%8llu %8llu\n",
			version,
			(u64)atomic64_read(&zram->stats.writestall),
			(u64)atomic64_read(&zram->stats.miss_free));
	up_read(&zram->init_lock);

	return ret;
}

static DEVICE_ATTR_RO(io_stat);
static DEVICE_ATTR_RO(mm_stat);
#ifdef CONFIG_ZRAM_WRITEBACK
static DEVICE_ATTR_RO(bd_stat);
#endif
static DEVICE_ATTR_RO(debug_stat);

static void zram_meta_free(struct zram *zram, u64 disksize)
{
	size_t num_pages = disksize >> PAGE_SHIFT;
	size_t index;

	/* Free all pages that are still in this zram device */
	for (index = 0; index < num_pages; index++)
		zram_free_page(zram, index);

	zs_destroy_pool(zram->mem_pool);
	vfree(zram->table);
}

static bool zram_meta_alloc(struct zram *zram, u64 disksize)
{
	size_t num_pages;

	num_pages = disksize >> PAGE_SHIFT;
	zram->table = vzalloc(num_pages * sizeof(*zram->table));
	if (!zram->table)
		return false;

	zram->mem_pool = zs_create_pool(zram->disk->disk_name);
	if (!zram->mem_pool) {
		vfree(zram->table);
		return false;
	}

	if (!huge_class_size)
		huge_class_size = zs_huge_class_size(zram->mem_pool);
	return true;
}

/*
 * To protect concurrent access to the same index entry,
 * caller should hold this table index entry's bit_spinlock to
 * indicate this index entry is accessing.
 */
static void zram_free_page(struct zram *zram, size_t index)
{
	unsigned long handle;

#if defined(CONFIG_ZRAM_MEMORY_TRACKING) || defined(CONFIG_ZRAM_ACCESS_TRACKING)
	zram->table[index].ac_time = ktime_set(0, 0);
#endif
	if (zram_test_flag(zram, index, ZRAM_IDLE))
		zram_clear_flag(zram, index, ZRAM_IDLE);
	zram_clear_idle_count(zram, index);

	if (zram_test_flag(zram, index, ZRAM_INCOMPRESSIBLE))
		zram_clear_flag(zram, index, ZRAM_INCOMPRESSIBLE);

	zram_set_priority(zram, index, 0);

	if (zram_test_flag(zram, index, ZRAM_HUGE)) {
		zram_clear_flag(zram, index, ZRAM_HUGE);
		atomic64_dec(&zram->stats.huge_pages);
	}

	if (zram_test_flag(zram, index, ZRAM_WB)) {
		zram_clear_flag(zram, index, ZRAM_WB);
		free_block_bdev(zram, zram_get_element(zram, index));
#ifdef CONFIG_ZRAM_WRITEBACK
		atomic64_dec(&zram->stats.bd_count);
#endif
		goto out;
	}

	/*
	 * No memory is allocated for same element filled pages.
	 * Simply clear same page flag.
	 */
	if (zram_test_flag(zram, index, ZRAM_SAME)) {
		zram_clear_flag(zram, index, ZRAM_SAME);
		atomic64_dec(&zram->stats.same_pages);
		goto out;
	}

	handle = zram_get_handle(zram, index);
	if (!handle)
		return;

	zs_free(zram->mem_pool, handle);

	atomic64_sub(zram_get_obj_size(zram, index),
			&zram->stats.compr_data_size);
out:
	if (zram_test_flag(zram, index, ZRAM_COMPRESS_LOW)) {
		zram_clear_flag(zram, index, ZRAM_COMPRESS_LOW);
		atomic64_dec(&zram->stats.lowratio_pages);
	}
	atomic64_dec(&zram->stats.pages_stored);
	zram_set_handle(zram, index, 0);
	zram_set_obj_size(zram, index, 0);
	WARN_ON_ONCE(zram->table[index].flags &
		~(1UL << ZRAM_LOCK | 1UL << ZRAM_UNDER_WB));
	zram_policy_event(zram);
}

static int zram_read_from_zspool(struct zram *zram, struct page *page,
				 u32 index)
{
	struct zcomp_strm *zstrm;
	unsigned long handle;
	unsigned int size;
	void *src, *dst;
	u32 prio;
	int ret;

	handle = zram_get_handle(zram, index);
	if (!handle || zram_test_flag(zram, index, ZRAM_SAME)) {
		unsigned long value;
		void *mem;

		value = handle ? zram_get_element(zram, index) : 0;
		mem = kmap_atomic(page);
		zram_fill_page(mem, PAGE_SIZE, value);
		kunmap_atomic(mem);
		return 0;
	}

	size = zram_get_obj_size(zram, index);

	if (size != PAGE_SIZE) {
		prio = zram_get_priority(zram, index);
		zstrm = zcomp_stream_get(zram->comps[prio]);
	}

	src = zs_map_object(zram->mem_pool, handle, ZS_MM_RO);
	if (size == PAGE_SIZE) {
		dst = kmap_atomic(page);
		copy_page(dst, src);
		kunmap_atomic(dst);
		ret = 0;
	} else {
		dst = kmap_atomic(page);
		ret = zcomp_decompress(zstrm, src, size, dst);
		kunmap_atomic(dst);
		zcomp_stream_put(zram->comps[prio]);
	}
	zs_unmap_object(zram->mem_pool, handle);
	return ret;
}

static int __zram_bvec_read(struct zram *zram, struct page *page, u32 index,
				struct bio *bio, bool partial_io)
{
	struct zcomp_strm *zstrm;
	unsigned long handle;
	u32 prio;
	unsigned int size;
	void *src, *dst;
	int ret;

	zram_slot_lock(zram, index);
	/* Publish access and invalidate writeback BEFORE reading under slot lock. */
	zram_accessed(zram, index);
	if (zram_test_flag(zram, index, ZRAM_WB)) {
		struct bio_vec bvec;

		zram_slot_unlock(zram, index);

		bvec.bv_page = page;
		bvec.bv_len = PAGE_SIZE;
		bvec.bv_offset = 0;
		return read_from_bdev(zram, &bvec,
				zram_get_element(zram, index),
				bio, partial_io);
	}

	handle = zram_get_handle(zram, index);
	if (!handle || zram_test_flag(zram, index, ZRAM_SAME)) {
		unsigned long value;
		void *mem;

		value = handle ? zram_get_element(zram, index) : 0;
		mem = kmap_atomic(page);
		zram_fill_page(mem, PAGE_SIZE, value);
		kunmap_atomic(mem);
		zram_slot_unlock(zram, index);
		return 0;
	}

	size = zram_get_obj_size(zram, index);

	if (size != PAGE_SIZE) {
		prio = zram_get_priority(zram, index);
		zstrm = zcomp_stream_get(zram->comps[prio]);
	}

	src = zs_map_object(zram->mem_pool, handle, ZS_MM_RO);
	if (size == PAGE_SIZE) {
		dst = kmap_atomic(page);
		copy_page(dst, src);
		kunmap_atomic(dst);
		ret = 0;
	} else {
		dst = kmap_atomic(page);
		ret = zcomp_decompress(zstrm, src, size, dst);
		kunmap_atomic(dst);
		zcomp_stream_put(zram->comps[prio]);
	}
	zs_unmap_object(zram->mem_pool, handle);
	zram_slot_unlock(zram, index);

	/* Should NEVER happen. Return bio error if it does. */
	if (WARN_ON(ret))
		pr_err("Decompression failed! err=%d, page=%u\n", ret, index);

	return ret;
}

static int zram_bvec_read(struct zram *zram, struct bio_vec *bvec,
				u32 index, int offset, struct bio *bio)
{
	int ret;
	struct page *page;

	page = bvec->bv_page;
	if (is_partial_io(bvec)) {
		/* Use a temporary buffer to decompress the page */
		page = alloc_page(GFP_NOIO|__GFP_HIGHMEM);
		if (!page)
			return -ENOMEM;
	}

	ret = __zram_bvec_read(zram, page, index, bio, is_partial_io(bvec));
	if (unlikely(ret))
		goto out;

	if (is_partial_io(bvec)) {
		void *dst = kmap_atomic(bvec->bv_page);
		void *src = kmap_atomic(page);

		memcpy(dst + bvec->bv_offset, src + offset, bvec->bv_len);
		kunmap_atomic(src);
		kunmap_atomic(dst);
	}
out:
	if (is_partial_io(bvec))
		__free_page(page);

	return ret;
}

static int __zram_bvec_write(struct zram *zram, struct bio_vec *bvec,
				u32 index, struct bio *bio)
{
	int ret = 0;
	unsigned long alloced_pages;
	unsigned long handle = 0;
	unsigned int comp_len = 0, alloc_len = 0;
	u32 prio = ZRAM_PRIMARY_COMP;
#ifdef CONFIG_ZRAM_MULTI_COMP
	unsigned int attempts = 0, budget;
	bool incompressible = false;
#endif
	void *src, *dst, *mem;
	struct zcomp_strm *zstrm;
	struct page *page = bvec->bv_page;
	unsigned long element = 0;
	enum zram_pageflags flags = 0;

	mem = kmap_atomic(page);
	if (page_same_filled(mem, &element)) {
		kunmap_atomic(mem);
		/* Free memory associated with this sector now. */
		flags = ZRAM_SAME;
		atomic64_inc(&zram->stats.same_pages);
		goto out;
	}
	kunmap_atomic(mem);

#ifdef CONFIG_ZRAM_MULTI_COMP
	budget = READ_ONCE(zram->recomp_immediate);
#endif
compress_again:
	zstrm = zcomp_stream_get(zram->comps[prio]);
	src = kmap_atomic(page);
	ret = zcomp_compress(zstrm, src, &comp_len);
	kunmap_atomic(src);

	if (unlikely(ret || (handle && comp_len > alloc_len))) {
		zcomp_stream_put(zram->comps[prio]);
		if (handle) {
			zs_free(zram->mem_pool, handle);
			handle = 0;
		}
		if (ret && prio == ZRAM_PRIMARY_COMP) {
			pr_err_ratelimited("Compression failed! err=%d\n", ret);
			return ret;
		}
		/* A secondary error or a larger retry must not lose the page. */
		ret = 0;
		goto store_raw;
	}
	if (handle)
		goto store;

	if (comp_len >= huge_class_size) {
		zcomp_stream_put(zram->comps[prio]);
#ifdef CONFIG_ZRAM_MULTI_COMP
		/* Only configured compressors consume the per-write budget. */
		if (attempts < budget && zram->num_active_comps > 1) {
			while (++prio < ZRAM_MAX_COMPS) {
				if (!zram->comps[prio])
					continue;
				attempts++;
				goto compress_again;
			}
		}
		incompressible = attempts &&
				 attempts + 1 == zram->num_active_comps;
#endif
store_raw:
		prio = ZRAM_PRIMARY_COMP;
		comp_len = PAGE_SIZE;
	}

	handle = zs_malloc(zram->mem_pool, comp_len,
			__GFP_KSWAPD_RECLAIM | __GFP_NOWARN |
			__GFP_HIGHMEM | __GFP_MOVABLE | __GFP_CMA);
	if (!handle) {
		/*
		 * Drop the per-CPU stream before reclaim. Only the selected
		 * algorithm needs to run again; raw pages need no stream.
		 */
		if (comp_len != PAGE_SIZE)
			zcomp_stream_put(zram->comps[prio]);
		atomic64_inc(&zram->stats.writestall);
		alloc_len = comp_len;
		handle = zs_malloc(zram->mem_pool, alloc_len,
				GFP_NOIO | __GFP_HIGHMEM |
				__GFP_MOVABLE | __GFP_CMA);
		if (!handle)
			return -ENOMEM;
		if (comp_len != PAGE_SIZE)
			goto compress_again;
	}

store:
	alloced_pages = zs_get_total_pages(zram->mem_pool);
	update_used_max(zram, alloced_pages);
	zram_policy_event(zram);

	if (zram->limit_pages && alloced_pages > zram->limit_pages) {
		if (comp_len != PAGE_SIZE)
			zcomp_stream_put(zram->comps[prio]);
		zs_free(zram->mem_pool, handle);
		return -ENOMEM;
	}

	dst = zs_map_object(zram->mem_pool, handle, ZS_MM_WO);

	if (comp_len == PAGE_SIZE) {
		src = kmap_atomic(page);
		copy_page(dst, src);
		kunmap_atomic(src);
	} else {
		memcpy(dst, zstrm->buffer, comp_len);
	}
	zs_unmap_object(zram->mem_pool, handle);
	if (comp_len != PAGE_SIZE)
		zcomp_stream_put(zram->comps[prio]);
	atomic64_add(comp_len, &zram->stats.compr_data_size);
out:
	/*
	 * Free memory associated with this sector
	 * before overwriting unused sectors.
	 */
	zram_slot_lock(zram, index);
	zram_free_page(zram, index);

	if (comp_len == PAGE_SIZE) {
		zram_set_flag(zram, index, ZRAM_HUGE);
#ifdef CONFIG_ZRAM_MULTI_COMP
		if (incompressible)
			zram_set_flag(zram, index, ZRAM_INCOMPRESSIBLE);
#endif
		atomic64_inc(&zram->stats.huge_pages);
		atomic64_inc(&zram->stats.huge_pages_since);
	}

	if (flags) {
		zram_set_flag(zram, index, flags);
		zram_set_element(zram, index, element);
	} else {
		zram_set_handle(zram, index, handle);
		if (prio != ZRAM_PRIMARY_COMP)
			zram_set_priority(zram, index, prio);
		zram_set_obj_size(zram, index, comp_len);
		zram_update_low_compress(zram, index, comp_len);
	}
	zram_slot_unlock(zram, index);

	/* Update stats */
	atomic64_inc(&zram->stats.pages_stored);
	return ret;
}

static int zram_bvec_write(struct zram *zram, struct bio_vec *bvec,
				u32 index, int offset, struct bio *bio)
{
	int ret;
	struct page *page = NULL;
	void *src;
	struct bio_vec vec;

	vec = *bvec;
	if (is_partial_io(bvec)) {
		void *dst;
		/*
		 * This is a partial IO. We need to read the full page
		 * before to write the changes.
		 */
		page = alloc_page(GFP_NOIO|__GFP_HIGHMEM);
		if (!page)
			return -ENOMEM;

		ret = __zram_bvec_read(zram, page, index, bio, true);
		if (ret)
			goto out;

		src = kmap_atomic(bvec->bv_page);
		dst = kmap_atomic(page);
		memcpy(dst + offset, src + bvec->bv_offset, bvec->bv_len);
		kunmap_atomic(dst);
		kunmap_atomic(src);

		vec.bv_page = page;
		vec.bv_len = PAGE_SIZE;
		vec.bv_offset = 0;
	}

	ret = __zram_bvec_write(zram, &vec, index, bio);
out:
	if (is_partial_io(bvec))
		__free_page(page);
	return ret;
}

/*
 * zram_bio_discard - handler on discard request
 * @index: physical block index in PAGE_SIZE units
 * @offset: byte offset within physical block
 */
static void zram_bio_discard(struct zram *zram, u32 index,
			     int offset, struct bio *bio)
{
	size_t n = bio->bi_iter.bi_size;

	/*
	 * zram manages data in physical block size units. Because logical block
	 * size isn't identical with physical block size on some arch, we
	 * could get a discard request pointing to a specific offset within a
	 * certain physical block.  Although we can handle this request by
	 * reading that physiclal block and decompressing and partially zeroing
	 * and re-compressing and then re-storing it, this isn't reasonable
	 * because our intent with a discard request is to save memory.  So
	 * skipping this logical block is appropriate here.
	 */
	if (offset) {
		if (n <= (PAGE_SIZE - offset))
			return;

		n -= (PAGE_SIZE - offset);
		index++;
	}

	while (n >= PAGE_SIZE) {
		zram_slot_lock(zram, index);
		zram_free_page(zram, index);
		zram_slot_unlock(zram, index);
		atomic64_inc(&zram->stats.notify_free);
		index++;
		n -= PAGE_SIZE;
	}
}

/*
 * Returns errno if it has some problem. Otherwise return 0 or 1.
 * Returns 0 if IO request was done synchronously
 * Returns 1 if IO request was successfully submitted.
 */
static int zram_bvec_rw(struct zram *zram, struct bio_vec *bvec, u32 index,
			int offset, bool is_write, struct bio *bio)
{
	int ret;

	if (!is_write) {
		atomic64_inc(&zram->stats.num_reads);
		ret = zram_bvec_read(zram, bvec, index, offset, bio);
		flush_dcache_page(bvec->bv_page);
	} else {
		atomic64_inc(&zram->stats.num_writes);
		ret = zram_bvec_write(zram, bvec, index, offset, bio);
	}

	zram_slot_lock(zram, index);
	zram_accessed(zram, index);
	zram_slot_unlock(zram, index);

	if (unlikely(ret < 0)) {
		if (!is_write)
			atomic64_inc(&zram->stats.failed_reads);
		else
			atomic64_inc(&zram->stats.failed_writes);
	}

	return ret;
}

static void __zram_make_request(struct zram *zram, struct bio *bio)
{
	int offset;
	u32 index;
	struct bio_vec bvec;
	struct bvec_iter iter;
	unsigned long start_time;

	index = bio->bi_iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
	offset = (bio->bi_iter.bi_sector &
		  (SECTORS_PER_PAGE - 1)) << SECTOR_SHIFT;

	switch (bio_op(bio)) {
	case REQ_OP_DISCARD:
		zram_bio_discard(zram, index, offset, bio);
		bio_endio(bio);
		return;
	default:
		break;
	}

	start_time = jiffies;
	generic_start_io_acct(bio_op(bio), bio_sectors(bio),
			      &zram->disk->part0);
	bio_for_each_segment(bvec, bio, iter) {
		struct bio_vec bv = bvec;
		unsigned int unwritten = bvec.bv_len;

		do {
			bv.bv_len = min_t(unsigned int, PAGE_SIZE - offset,
							unwritten);
			if (zram_bvec_rw(zram, &bv, index, offset,
					 op_is_write(bio_op(bio)), bio) < 0) {
				bio->bi_error = -EIO;
				break;
			}

			bv.bv_offset += bv.bv_len;
			unwritten -= bv.bv_len;

			update_position(&index, &offset, &bv);
		} while (unwritten);
	}
	generic_end_io_acct(bio_op(bio), &zram->disk->part0, start_time);
	bio_endio(bio);
}

/*
 * Handler function for all zram I/O requests.
 */
static blk_qc_t zram_make_request(struct request_queue *queue, struct bio *bio)
{
	struct zram *zram = queue->queuedata;

	if (!valid_io_request(zram, bio->bi_iter.bi_sector,
					bio->bi_iter.bi_size)) {
		atomic64_inc(&zram->stats.invalid_io);
		goto error;
	}

	__zram_make_request(zram, bio);
	return BLK_QC_T_NONE;

error:
	bio_io_error(bio);
	return BLK_QC_T_NONE;
}

static void zram_slot_free_notify(struct block_device *bdev,
				unsigned long index)
{
	struct zram *zram;

	zram = bdev->bd_disk->private_data;

	atomic64_inc(&zram->stats.notify_free);
	if (!zram_slot_trylock(zram, index)) {
		atomic64_inc(&zram->stats.miss_free);
		return;
	}

	zram_free_page(zram, index);
	zram_slot_unlock(zram, index);
}

static int zram_rw_page(struct block_device *bdev, sector_t sector,
		       struct page *page, bool is_write)
{
	int offset, ret;
	u32 index;
	struct zram *zram;
	struct bio_vec bv;
	unsigned long start_time;

	if (PageTransHuge(page))
		return -ENOTSUPP;
	zram = bdev->bd_disk->private_data;

	if (!valid_io_request(zram, sector, PAGE_SIZE)) {
		atomic64_inc(&zram->stats.invalid_io);
		ret = -EINVAL;
		goto out;
	}

	index = sector >> SECTORS_PER_PAGE_SHIFT;
	offset = (sector & (SECTORS_PER_PAGE - 1)) << SECTOR_SHIFT;

	bv.bv_page = page;
	bv.bv_len = PAGE_SIZE;
	bv.bv_offset = 0;

	start_time = jiffies;
	generic_start_io_acct(is_write ? REQ_OP_WRITE : REQ_OP_READ,
			      SECTORS_PER_PAGE, &zram->disk->part0);
	ret = zram_bvec_rw(zram, &bv, index, offset, is_write, NULL);
	generic_end_io_acct(is_write ? REQ_OP_WRITE : REQ_OP_READ,
			    &zram->disk->part0, start_time);
out:
	/*
	 * If I/O fails, just return error(ie, non-zero) without
	 * calling page_endio.
	 * It causes resubmit the I/O with bio request by upper functions
	 * of rw_page(e.g., swap_readpage, __swap_writepage) and
	 * bio->bi_end_io does things to handle the error
	 * (e.g., SetPageError, set_page_dirty and extra works).
	 */
	if (unlikely(ret < 0))
		return ret;

	switch (ret) {
	case 0:
		page_endio(page, is_write, 0);
		break;
	case 1:
		ret = 0;
		break;
	default:
		WARN_ON(1);
	}
	return ret;
}

#ifdef CONFIG_ZRAM_MULTI_COMP
static int zram_recompress(struct zram *zram, u32 index, struct page *page,
			   u32 threshold, u32 prio, u32 prio_max)
{
	struct zcomp_strm *zstrm = NULL;
	unsigned long handle_old;
	unsigned long handle_new;
	unsigned int comp_len_old;
	unsigned int comp_len_new;
	unsigned int class_index_old;
	unsigned int class_index_new;
	u32 num_recomps = 0;
	void *src, *dst;
	int ret;

	handle_old = zram_get_handle(zram, index);
	if (!handle_old)
		return -EINVAL;

	comp_len_old = zram_get_obj_size(zram, index);
	/*
	 * Do not recompress objects that are already "small enough".
	 */
	if (comp_len_old < threshold)
		return 0;

	ret = zram_read_from_zspool(zram, page, index);
	if (ret)
		return ret;

	class_index_old = zs_lookup_class_index(zram->mem_pool, comp_len_old);
	/*
	 * Iterate the secondary comp algorithms list (in order of priority)
	 * and try to recompress the page.
	 */
	for (; prio < prio_max; prio++) {
		if (!zram->comps[prio])
			continue;

		/*
		 * Skip if the object is already re-compressed with a higher
		 * priority algorithm (or same algorithm).
		 */
		if (prio <= zram_get_priority(zram, index))
			continue;

		num_recomps++;
		zstrm = zcomp_stream_get(zram->comps[prio]);
		src = kmap_atomic(page);
		ret = zcomp_compress(zstrm, src, &comp_len_new);
		kunmap_atomic(src);

		if (ret) {
			zcomp_stream_put(zram->comps[prio]);
			return ret;
		}

		class_index_new = zs_lookup_class_index(zram->mem_pool,
							comp_len_new);

		/* Continue until we make progress */
		if (class_index_new >= class_index_old ||
		    (threshold && comp_len_new >= threshold)) {
			zcomp_stream_put(zram->comps[prio]);
			continue;
		}

		/* Recompression was successful so break out */
		break;
	}

	/*
	 * We did not try to recompress, e.g. when we have only one
	 * secondary algorithm and the page is already recompressed
	 * using that algorithm
	 */
	if (!zstrm)
		return 0;

	if (class_index_new >= class_index_old) {
		/*
		 * Secondary algorithms failed to re-compress the page
		 * in a way that would save memory, mark the object as
		 * incompressible so that we will not try to compress
		 * it again.
		 *
		 * We need to make sure that all secondary algorithms have
		 * failed, so we test if the number of recompressions matches
		 * the number of active secondary algorithms.
		 */
		if (num_recomps == zram->num_active_comps - 1)
			zram_set_flag(zram, index, ZRAM_INCOMPRESSIBLE);
		return 0;
	}

	/* Successful recompression but above threshold */
	if (threshold && comp_len_new >= threshold)
		return 0;

	/*
	 * No direct reclaim (slow path) for handle allocation and no
	 * re-compression attempt (unlike in zram_write_bvec()) since
	 * we already have stored that object in zsmalloc. If we cannot
	 * alloc memory for recompressed object then we bail out and
	 * simply keep the old (existing) object in zsmalloc.
	 */
	handle_new = zs_malloc(zram->mem_pool, comp_len_new,
			       __GFP_KSWAPD_RECLAIM |
			       __GFP_NOWARN |
			       __GFP_HIGHMEM |
			       __GFP_MOVABLE);
	if (!handle_new) {
		zcomp_stream_put(zram->comps[prio]);
		return -ENOMEM;
	}

	dst = zs_map_object(zram->mem_pool, handle_new, ZS_MM_WO);
	memcpy(dst, zstrm->buffer, comp_len_new);
	zcomp_stream_put(zram->comps[prio]);

	zs_unmap_object(zram->mem_pool, handle_new);

	zram_free_page(zram, index);
	zram_set_handle(zram, index, handle_new);
	zram_set_obj_size(zram, index, comp_len_new);
	zram_set_priority(zram, index, prio);
	zram_update_low_compress(zram, index, comp_len_new);

	atomic64_add(comp_len_new, &zram->stats.compr_data_size);
	atomic64_inc(&zram->stats.pages_stored);

	return 0;
}

#define RECOMPRESS_IDLE		(1 << 0)
#define RECOMPRESS_HUGE		(1 << 1)

static ssize_t recompress_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t len)
{
	u32 prio = ZRAM_SECONDARY_COMP, prio_max = ZRAM_MAX_COMPS;
	struct zram *zram = dev_to_zram(dev);
	unsigned long nr_pages = zram->disksize >> PAGE_SHIFT;
	char *args, *param, *val, *algo = NULL;
	u32 mode = 0, threshold = 0;
	unsigned long index;
	struct page *page;
	ssize_t ret;

	args = skip_spaces(buf);
	while (*args) {
		args = zram_next_arg(args, &param, &val);

		if (!val || !*val)
			return -EINVAL;

		if (!strcmp(param, "type")) {
			if (!strcmp(val, "idle"))
				mode = RECOMPRESS_IDLE;
			if (!strcmp(val, "huge"))
				mode = RECOMPRESS_HUGE;
			if (!strcmp(val, "huge_idle"))
				mode = RECOMPRESS_IDLE | RECOMPRESS_HUGE;
			continue;
		}

		if (!strcmp(param, "threshold")) {
			/*
			 * We will re-compress only idle objects equal or
			 * greater in size than watermark.
			 */
			ret = kstrtouint(val, 10, &threshold);
			if (ret)
				return ret;
			continue;
		}

		if (!strcmp(param, "algo")) {
			algo = val;
			continue;
		}
	}

	if (threshold >= huge_class_size)
		return -EINVAL;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		ret = -EINVAL;
		goto release_init_lock;
	}

	if (algo) {
		bool found = false;

		for (; prio < ZRAM_MAX_COMPS; prio++) {
			if (!zram->comp_algs[prio])
				continue;

			if (!strcmp(zram->comp_algs[prio], algo)) {
				prio_max = min(prio + 1, ZRAM_MAX_COMPS);
				found = true;
				break;
			}
		}

		if (!found) {
			ret = -EINVAL;
			goto release_init_lock;
		}
	}

	page = alloc_page(GFP_KERNEL);
	if (!page) {
		ret = -ENOMEM;
		goto release_init_lock;
	}

	ret = len;
	for (index = 0; index < nr_pages; index++) {
		int err = 0;

		zram_slot_lock(zram, index);

		if (!zram_allocated(zram, index))
			goto next;

		if (mode & RECOMPRESS_IDLE &&
		    !zram_test_flag(zram, index, ZRAM_IDLE))
			goto next;

		if (mode & RECOMPRESS_HUGE &&
		    !zram_test_flag(zram, index, ZRAM_HUGE))
			goto next;

		if (zram_test_flag(zram, index, ZRAM_WB) ||
		    zram_test_flag(zram, index, ZRAM_UNDER_WB) ||
		    zram_test_flag(zram, index, ZRAM_SAME) ||
		    zram_test_flag(zram, index, ZRAM_INCOMPRESSIBLE))
			goto next;

		err = zram_recompress(zram, index, page, threshold,
				      prio, prio_max);
next:
		zram_slot_unlock(zram, index);
		if (err) {
			ret = err;
			break;
		}

		cond_resched();
	}

	__free_page(page);

release_init_lock:
	up_read(&zram->init_lock);
	return ret;
}
#endif

static void zram_destroy_comps(struct zram *zram)
{
	u32 prio;

	for (prio = 0; prio < ZRAM_MAX_COMPS; prio++) {
		struct zcomp *comp = zram->comps[prio];

		zram->comps[prio] = NULL;
		if (!comp)
			continue;
		zcomp_destroy(comp);
		zram->num_active_comps--;
	}
}

static void zram_owner_log(struct zram *zram, const char *op,
		const char *phase, const char *buf, size_t len,
		u64 actual, u64 old_size, ssize_t rc);

static void zram_reset_device(struct zram *zram)
{
	u64 disksize;

	down_write(&zram->init_lock);
	if (swap_owner_diag)
		zram_owner_log(zram, "internal_reset", "entry", "<internal>",
			       10, 0, zram->disksize, 0);

	zram->limit_pages = 0;
#ifdef CONFIG_ZRAM_MULTI_COMP
	WRITE_ONCE(zram->recomp_immediate, 0);
#endif
#ifdef CONFIG_ZRAM_POOL_POLICY
	mutex_lock(&zram->policy_lock);
	zram->policy_enabled = false;
	mutex_unlock(&zram->policy_lock);
#endif
#ifdef CONFIG_ZRAM_POOL_OBSERVER
	zram->observer_cursor = 0;
	zram->observer_high = false;
#endif
	/* Accepted reset/removal invalidates tokens, including the early return. */
	zram_wb_generation_advance(zram);

	if (!init_done(zram)) {
		if (swap_owner_diag)
			zram_owner_log(zram, "internal_reset", "noop", "<internal>",
				       10, 0, zram->disksize, 0);
		up_write(&zram->init_lock);
		return;
	}

	disksize = zram->disksize;
	zram->disksize = 0;

	set_capacity(zram->disk, 0);
	part_stat_set_all(&zram->disk->part0, 0);
	zram_owner_log(zram, "internal_reset", "cleared", "<internal>",
		       10, 0, disksize, 0);

	/*
	 * Keep init_lock exclusive through teardown. In particular no new
	 * writeback, backing_dev setup or disksize setup may see freed state.
	 * Writeback holds init_lock through submission and completion drain.
	 * The completion thread never takes init_lock or wb_mutex, and reset
	 * never takes wb_mutex.
	 */
	/* I/O operation under all of CPU are done so let's free */
	zram_meta_free(zram, disksize);
	memset(&zram->stats, 0, sizeof(zram->stats));
	zram_destroy_comps(zram);
	reset_bdev(zram);
#ifdef CONFIG_ZRAM_WRITEBACK
	spin_lock(&zram->wb_limit_lock);
	zram->bd_wb_limit = 0;
	zram->wb_limit_enable = false;
	spin_unlock(&zram->wb_limit_lock);
#endif

	comp_algorithm_set(zram, ZRAM_PRIMARY_COMP, default_compressor);
	zram_owner_log(zram, "internal_reset", "done", "<internal>",
		       10, 0, disksize, 0);
	up_write(&zram->init_lock);
}

static void zram_owner_log(struct zram *zram, const char *op,
		const char *phase, const char *buf, size_t len,
		u64 actual, u64 old_size, ssize_t rc)
{
	struct task_struct *parent;
	char comm[TASK_COMM_LEN], pcomm[TASK_COMM_LEN];
	pid_t ppid;

	if (!swap_owner_diag)
		return;
	get_task_comm(comm, current);
	rcu_read_lock();
	parent = rcu_dereference(current->real_parent);
	ppid = task_pid_nr(parent);
	get_task_comm(pcomm, parent);
	rcu_read_unlock();
	pr_info("ZRAM_OWNER_DIAG op=%s phase=%s dev=%s pid=%d tgid=%d comm=%s ppid=%d pcomm=%s actual=%llu old=%llu new=%llu totalram=%llu rc=%zd request=%.*s\n",
		op, phase, zram->disk->disk_name, task_pid_nr(current),
		task_tgid_nr(current), comm, ppid, pcomm, actual, old_size,
		READ_ONCE(zram->disksize), (u64)totalram_pages << PAGE_SHIFT, rc,
		(int)min_t(size_t, len, 64), buf);
}

static ssize_t disksize_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	u64 disksize;
	struct zcomp *comp;
	struct zram *zram = dev_to_zram(dev);
	u32 prio;
	int err;
	u64 old_size = 0;

	if (swap_owner_diag) {
		old_size = READ_ONCE(zram->disksize);
		zram_owner_log(zram, "disksize", "entry", buf, len,
			       0, old_size, 0);
	}
#ifdef CONFIG_ZRAM_HARDCODE_DISKSIZE
	/* 内核级 ZRAM 1:1：容量取物理内存大小，写 sysfs 的值仍被忽略 */
	disksize = (u64)totalram_pages << PAGE_SHIFT;
#else
	disksize = memparse(buf, NULL);
#endif
	if (!disksize) {
		zram_owner_log(zram, "disksize", "exit", buf, len,
			       disksize, old_size, -EINVAL);
		return -EINVAL;
	}

	down_write(&zram->init_lock);
	if (swap_owner_diag)
		old_size = zram->disksize;
	if (init_done(zram)) {
		pr_info("Cannot change disksize for initialized device\n");
		err = -EBUSY;
		goto out_unlock;
	}

	disksize = PAGE_ALIGN(disksize);
	if (!zram_meta_alloc(zram, disksize)) {
		err = -ENOMEM;
		goto out_unlock;
	}

	for (prio = 0; prio < ZRAM_MAX_COMPS; prio++) {
		if (!zram->comp_algs[prio])
			continue;

		comp = zcomp_create(zram->comp_algs[prio]);
		if (IS_ERR(comp)) {
			pr_err("Cannot initialise %s compressing backend\n",
			       zram->comp_algs[prio]);
			err = PTR_ERR(comp);
			goto out_free_comps;
		}

		zram->comps[prio] = comp;
		zram->num_active_comps++;
	}

	zram->disksize = disksize;
	zram_wb_generation_advance(zram);
	set_capacity(zram->disk, zram->disksize >> SECTOR_SHIFT);
	revalidate_disk(zram->disk);
	zram_owner_log(zram, "disksize", "exit", buf, len,
		       disksize, old_size, len);
	up_write(&zram->init_lock);

	return len;

out_free_comps:
	zram_destroy_comps(zram);
	zram_meta_free(zram, disksize);
out_unlock:
	zram_owner_log(zram, "disksize", "exit", buf, len,
		       disksize, old_size, err);
	up_write(&zram->init_lock);
	return err;
}

static ssize_t reset_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	int ret;
	unsigned short do_reset = 0;
	struct zram *zram = dev_to_zram(dev);
	struct block_device *bdev;
	u64 old_size = 0;

	if (swap_owner_diag) {
		old_size = READ_ONCE(zram->disksize);
		zram_owner_log(zram, "reset", "entry", buf, len,
			       0, old_size, 0);
	}
	ret = kstrtou16(buf, 10, &do_reset);
	if (ret) {
		zram_owner_log(zram, "reset", "exit", buf, len,
			       do_reset, old_size, ret);
		return ret;
	}

	if (!do_reset) {
		zram_owner_log(zram, "reset", "exit", buf, len,
			       do_reset, old_size, -EINVAL);
		return -EINVAL;
	}

	bdev = bdget_disk(zram->disk, 0);
	if (!bdev) {
		zram_owner_log(zram, "reset", "exit", buf, len,
			       do_reset, old_size, -ENOMEM);
		return -ENOMEM;
	}

	mutex_lock(&bdev->bd_mutex);
	/* Do not reset an active device or claimed device */
	if (bdev->bd_openers || zram->claim) {
		zram_owner_log(zram, "reset", "exit", buf, len,
			       do_reset, old_size, -EBUSY);
		mutex_unlock(&bdev->bd_mutex);
		bdput(bdev);
		return -EBUSY;
	}

	/* From now on, anyone can't open /dev/zram[0-9] */
	zram->claim = true;
	mutex_unlock(&bdev->bd_mutex);

	/* Make sure all the pending I/O are finished */
	fsync_bdev(bdev);
	zram_reset_device(zram);
	revalidate_disk(zram->disk);
	bdput(bdev);

	mutex_lock(&bdev->bd_mutex);
	zram->claim = false;
	mutex_unlock(&bdev->bd_mutex);

	zram_owner_log(zram, "reset", "exit", buf, len,
		       do_reset, old_size, len);
	return len;
}

static int zram_open(struct block_device *bdev, fmode_t mode)
{
	int ret = 0;
	struct zram *zram;

	WARN_ON(!mutex_is_locked(&bdev->bd_mutex));

	zram = bdev->bd_disk->private_data;
	/* zram was claimed to reset so open request fails */
	if (zram->claim)
		ret = -EBUSY;

	return ret;
}

static const struct block_device_operations zram_devops = {
	.open = zram_open,
	.ioctl = zram_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = zram_compat_ioctl,
#endif
	.swap_slot_free_notify = zram_slot_free_notify,
	.rw_page = zram_rw_page,
	.owner = THIS_MODULE
};

static const struct block_device_operations zram_wb_devops = {
	.open = zram_open,
	.ioctl = zram_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = zram_compat_ioctl,
#endif
	.swap_slot_free_notify = zram_slot_free_notify,
	.owner = THIS_MODULE
};

static DEVICE_ATTR_WO(compact);
static DEVICE_ATTR_RW(disksize);
static DEVICE_ATTR_RO(initstate);
static DEVICE_ATTR_WO(reset);
static DEVICE_ATTR_WO(mem_limit);
static DEVICE_ATTR_WO(mem_used_max);
static DEVICE_ATTR_WO(idle);
static DEVICE_ATTR_WO(new);
static DEVICE_ATTR_RO(idle_stat);
static DEVICE_ATTR_RO(new_stat);
static DEVICE_ATTR_RW(low_compress_ratio);
static DEVICE_ATTR_RW(max_comp_streams);
static DEVICE_ATTR_RW(comp_algorithm);
#ifdef CONFIG_ZRAM_MULTI_COMP
static DEVICE_ATTR_RW(recomp_algorithm);
static DEVICE_ATTR_RW(recomp_immediate);
static DEVICE_ATTR_WO(recompress);
#endif
#ifdef CONFIG_ZRAM_WRITEBACK
static DEVICE_ATTR_RW(backing_dev);
static DEVICE_ATTR_WO(writeback);
static DEVICE_ATTR_RW(writeback_limit);
static DEVICE_ATTR_RW(writeback_limit_enable);
#endif

static struct attribute *zram_disk_attrs[] = {
#ifdef CONFIG_ZRAM_POOL_POLICY
	&dev_attr_pool_policy.attr,
	&dev_attr_pool_demand.attr,
#endif
	&dev_attr_disksize.attr,
	&dev_attr_initstate.attr,
	&dev_attr_reset.attr,
	&dev_attr_compact.attr,
	&dev_attr_mem_limit.attr,
	&dev_attr_mem_used_max.attr,
	&dev_attr_idle.attr,
	&dev_attr_new.attr,
	&dev_attr_idle_stat.attr,
	&dev_attr_new_stat.attr,
	&dev_attr_low_compress_ratio.attr,
	&dev_attr_max_comp_streams.attr,
	&dev_attr_comp_algorithm.attr,
#ifdef CONFIG_ZRAM_MULTI_COMP
	&dev_attr_recomp_algorithm.attr,
	&dev_attr_recomp_immediate.attr,
	&dev_attr_recompress.attr,
#endif
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_backing_dev.attr,
	&dev_attr_writeback.attr,
	&dev_attr_writeback_limit.attr,
	&dev_attr_writeback_limit_enable.attr,
#endif
	&dev_attr_io_stat.attr,
	&dev_attr_mm_stat.attr,
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_bd_stat.attr,
#endif
	&dev_attr_debug_stat.attr,
	NULL,
};

static const struct attribute_group zram_disk_attr_group = {
	.attrs = zram_disk_attrs,
};

static const struct attribute_group *zram_disk_attr_groups[] = {
	&zram_disk_attr_group,
	NULL,
};

/*
 * Allocate and initialize new zram device. the function returns
 * '>= 0' device_id upon success, and negative value otherwise.
 */
static int zram_add(void)
{
	struct zram *zram;
	struct request_queue *queue;
	int ret, device_id;

	BUILD_BUG_ON(sizeof(struct zram_wb_exec) != 160);
	BUILD_BUG_ON(sizeof(struct zram_wb_status) != 192);
	BUILD_BUG_ON(offsetof(struct zram_wb_exec, scanned_pages) != 96);
	BUILD_BUG_ON(offsetof(struct zram_wb_exec, error_stage) != 152);
	BUILD_BUG_ON(offsetof(struct zram_wb_status, capabilities) != 32);

	zram = kzalloc(sizeof(struct zram), GFP_KERNEL);
	if (!zram)
		return -ENOMEM;

	ret = idr_alloc(&zram_index_idr, zram, 0, 0, GFP_KERNEL);
	if (ret < 0)
		goto out_free_dev;
	device_id = ret;

	init_rwsem(&zram->init_lock);
#ifdef CONFIG_ZRAM_POOL_POLICY
	zram_policy_init(zram);
#endif
#ifdef CONFIG_ZRAM_POOL_OBSERVER
	mutex_init(&zram->observer_lock);
#endif
	zram_wb_generation_advance(zram);
#ifdef CONFIG_ZRAM_WRITEBACK
	mutex_init(&zram->wb_mutex);
	spin_lock_init(&zram->wb_limit_lock);
#endif

	queue = blk_alloc_queue(GFP_KERNEL);
	if (!queue) {
		pr_err("Error allocating disk queue for device %d\n",
			device_id);
		ret = -ENOMEM;
		goto out_free_idr;
	}

	blk_queue_make_request(queue, zram_make_request);

	/* gendisk structure */
	zram->disk = alloc_disk(1);
	if (!zram->disk) {
		pr_err("Error allocating disk structure for device %d\n",
			device_id);
		ret = -ENOMEM;
		goto out_free_queue;
	}

	zram->disk->major = zram_major;
	zram->disk->first_minor = device_id;
	zram->disk->fops = &zram_devops;
	zram->disk->queue = queue;
	zram->disk->queue->queuedata = zram;
	zram->disk->private_data = zram;
	snprintf(zram->disk->disk_name, 16, "zram%d", device_id);

	/* Actual capacity set using syfs (/sys/block/zram<id>/disksize */
	set_capacity(zram->disk, 0);
	/* zram devices sort of resembles non-rotational disks */
	queue_flag_set_unlocked(QUEUE_FLAG_NONROT, zram->disk->queue);
	queue_flag_clear_unlocked(QUEUE_FLAG_ADD_RANDOM, zram->disk->queue);

	/*
	 * To ensure that we always get PAGE_SIZE aligned
	 * and n*PAGE_SIZED sized I/O requests.
	 */
	blk_queue_physical_block_size(zram->disk->queue, PAGE_SIZE);
	blk_queue_logical_block_size(zram->disk->queue,
					ZRAM_LOGICAL_BLOCK_SIZE);
	blk_queue_io_min(zram->disk->queue, PAGE_SIZE);
	blk_queue_io_opt(zram->disk->queue, PAGE_SIZE);
	zram->disk->queue->limits.discard_granularity = PAGE_SIZE;
	blk_queue_max_discard_sectors(zram->disk->queue, UINT_MAX);
	queue_flag_set_unlocked(QUEUE_FLAG_DISCARD, zram->disk->queue);

	/*
	 * zram_bio_discard() will clear all logical blocks if logical block
	 * size is identical with physical block size(PAGE_SIZE). But if it is
	 * different, we will skip discarding some parts of logical blocks in
	 * the part of the request range which isn't aligned to physical block
	 * size.  So we can't ensure that all discarded logical blocks are
	 * zeroed.
	 */
	if (ZRAM_LOGICAL_BLOCK_SIZE == PAGE_SIZE)
		zram->disk->queue->limits.discard_zeroes_data = 1;
	else
		zram->disk->queue->limits.discard_zeroes_data = 0;

	disk_to_dev(zram->disk)->groups = zram_disk_attr_groups;
	add_disk(zram->disk);

	zram->comp_algs[ZRAM_PRIMARY_COMP] = default_compressor;

	zram_debugfs_register(zram);
	pr_info("Added device: %s\n", zram->disk->disk_name);
	return device_id;

out_free_queue:
	blk_cleanup_queue(queue);
out_free_idr:
	idr_remove(&zram_index_idr, device_id);
out_free_dev:
	kfree(zram);
	return ret;
}

static int zram_remove(struct zram *zram)
{
	struct block_device *bdev;

	bdev = bdget_disk(zram->disk, 0);
	if (!bdev)
		return -ENOMEM;

	mutex_lock(&bdev->bd_mutex);
	if (bdev->bd_openers || zram->claim) {
		mutex_unlock(&bdev->bd_mutex);
		return -EBUSY;
	}

	zram->claim = true;
	mutex_unlock(&bdev->bd_mutex);

	zram_debugfs_unregister(zram);

	/* Make sure all the pending I/O are finished */
	fsync_bdev(bdev);
	zram_reset_device(zram);
	bdput(bdev);

	pr_info("Removed device: %s\n", zram->disk->disk_name);

#ifdef CONFIG_ZRAM_POOL_POLICY
	mutex_lock(&zram->policy_lock);
	zram->policy_removing = true;
	mutex_unlock(&zram->policy_lock);
	cancel_work_sync(&zram->policy_work);
	cancel_delayed_work_sync(&zram->policy_age_work);
#endif
	del_gendisk(zram->disk);
	blk_cleanup_queue(zram->disk->queue);
	put_disk(zram->disk);
	kfree(zram);
	return 0;
}

/* zram-control sysfs attributes */

/*
 * NOTE: hot_add attribute is not the usual read-only sysfs attribute. In a
 * sense that reading from this file does alter the state of your system -- it
 * creates a new un-initialized zram device and returns back this device's
 * device_id (or an error code if it fails to create a new device).
 */
static ssize_t hot_add_show(struct class *class,
			struct class_attribute *attr,
			char *buf)
{
	int ret;

	mutex_lock(&zram_index_mutex);
	ret = zram_add();
	mutex_unlock(&zram_index_mutex);

	if (ret < 0)
		return ret;
	return scnprintf(buf, PAGE_SIZE, "%d\n", ret);
}
static ssize_t hot_remove_store(struct class *class,
			struct class_attribute *attr,
			const char *buf,
			size_t count)
{
	struct zram *zram;
	int ret, dev_id;

	/* dev_id is gendisk->first_minor, which is `int' */
	ret = kstrtoint(buf, 10, &dev_id);
	if (ret)
		return ret;
	if (dev_id < 0)
		return -EINVAL;

	mutex_lock(&zram_index_mutex);

	zram = idr_find(&zram_index_idr, dev_id);
	if (zram) {
		ret = zram_remove(zram);
		if (!ret)
			idr_remove(&zram_index_idr, dev_id);
	} else {
		ret = -ENODEV;
	}

	mutex_unlock(&zram_index_mutex);
	return ret ? ret : count;
}

static struct class_attribute zram_control_class_attrs[] = {
	__ATTR(hot_add, 0400, hot_add_show, NULL),
	__ATTR_WO(hot_remove),
	__ATTR_NULL,
};

static struct class zram_control_class = {
	.name		= "zram-control",
	.owner		= THIS_MODULE,
	.class_attrs	= zram_control_class_attrs,
};

static int zram_remove_cb(int id, void *ptr, void *data)
{
	zram_remove(ptr);
	return 0;
}

static void destroy_devices(void)
{
	class_unregister(&zram_control_class);
	idr_for_each(&zram_index_idr, &zram_remove_cb, NULL);
	zram_debugfs_destroy();
	idr_destroy(&zram_index_idr);
	unregister_blkdev(zram_major, "zram");
	cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
}

static int __init zram_init(void)
{
	int ret;

	BUILD_BUG_ON(ZRAM_MAX_COMPS - 1 > ZRAM_COMP_PRIORITY_MASK);
	BUILD_BUG_ON(ZRAM_IDLE_COUNT_SHIFT + ZRAM_IDLE_COUNT_BITS > BITS_PER_LONG);

	ret = cpuhp_setup_state_multi(CPUHP_ZCOMP_PREPARE, "block/zram:prepare",
				      zcomp_cpu_up_prepare, zcomp_cpu_dead);
	if (ret < 0)
		return ret;

#ifdef CONFIG_ZRAM_WRITEBACK
	zram_wb_thread = kthread_run(zram_wb_completion_thread, NULL, "zram-wb");
	if (IS_ERR(zram_wb_thread)) {
		ret = PTR_ERR(zram_wb_thread);
		goto out_cpuhp;
	}
#endif
	ret = class_register(&zram_control_class);
	if (ret) {
		pr_err("Unable to register zram-control class\n");
		goto out_thread;
	}

	zram_debugfs_create();
	zram_major = register_blkdev(0, "zram");
	if (zram_major <= 0) {
		pr_err("Unable to get major number\n");
		class_unregister(&zram_control_class);
		zram_debugfs_destroy();
		ret = -EBUSY;
		goto out_thread;
	}

	while (num_devices != 0) {
		mutex_lock(&zram_index_mutex);
		ret = zram_add();
		mutex_unlock(&zram_index_mutex);
		if (ret < 0)
			goto out_error;
		num_devices--;
	}

	return 0;

out_error:
	destroy_devices();
#ifdef CONFIG_ZRAM_WRITEBACK
	kthread_stop(zram_wb_thread);
#endif
	return ret;
out_thread:
#ifdef CONFIG_ZRAM_WRITEBACK
	kthread_stop(zram_wb_thread);
out_cpuhp:
#endif
	cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
	return ret;
}

static void __exit zram_exit(void)
{
	destroy_devices();
#ifdef CONFIG_ZRAM_WRITEBACK
	kthread_stop(zram_wb_thread);
#endif
}

module_init(zram_init);
module_exit(zram_exit);

module_param(num_devices, uint, 0);
MODULE_PARM_DESC(num_devices, "Number of pre-created zram devices");

MODULE_LICENSE("Dual BSD/GPL");
MODULE_AUTHOR("Nitin Gupta <ngupta@vflare.org>");
MODULE_DESCRIPTION("Compressed RAM Block Device");
