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
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/sysfs.h>
#include <linux/cpuhotplug.h>
#include <linux/freezer.h>
#include <linux/kthread.h>
#include <linux/loop.h>
#include <linux/major.h>
#include <linux/math64.h>
#include <linux/notifier.h>
#include <linux/sizes.h>
#include <linux/statfs.h>
#include <linux/swap.h>
#include <linux/swapops.h>
#include <linux/workqueue.h>
#include <asm/unaligned.h>

#include "zram_drv.h"

static DEFINE_IDR(zram_index_idr);
/* idr index must be protected */
static DEFINE_MUTEX(zram_index_mutex);

static int zram_major;
static bool zram_ready;
static const char *default_compressor = "lz4";

/* Module params (documentation at end) */
static unsigned int num_devices = 1;

static inline void deprecated_attr_warn(const char *name)
{
	pr_warn_once("%d (%s) Attribute %s (and others) will be removed. %s\n",
			task_pid_nr(current),
			current->comm,
			name,
			"See zram documentation.");
}

#define ZRAM_ATTR_RO(name)						\
static ssize_t name##_show(struct device *d,				\
				struct device_attribute *attr, char *b)	\
{									\
	struct zram *zram = dev_to_zram(d);				\
									\
	deprecated_attr_warn(__stringify(name));			\
	return scnprintf(b, PAGE_SIZE, "%llu\n",			\
		(u64)atomic64_read(&zram->stats.name));			\
}									\
static DEVICE_ATTR_RO(name);

static inline bool init_done(struct zram *zram)
{
	return zram->disksize;
}

static inline struct zram *dev_to_zram(struct device *dev)
{
	return (struct zram *)dev_to_disk(dev)->private_data;
}

static void zram_slot_lock(struct zram_meta *meta, size_t index)
{
	bit_spin_lock(ZRAM_ACCESS, &meta->table[index].flags);
}

static void zram_slot_unlock(struct zram_meta *meta, size_t index)
{
	bit_spin_unlock(ZRAM_ACCESS, &meta->table[index].flags);
}

/* Slot fields require the slot lock or exclusive ownership of the table. */
static bool zram_test_flag(struct zram_meta *meta, size_t index,
			enum zram_pageflags flag)
{
	return meta->table[index].flags & BIT(flag);
}

static void zram_set_flag(struct zram_meta *meta, size_t index,
			enum zram_pageflags flag)
{
	meta->table[index].flags |= BIT(flag);
}

static void zram_clear_flag(struct zram_meta *meta, size_t index,
			enum zram_pageflags flag)
{
	meta->table[index].flags &= ~BIT(flag);
}

static unsigned long zram_get_handle(struct zram_meta *meta, size_t index)
{
	if (zram_test_flag(meta, index, ZRAM_SAME) ||
	    (IS_ENABLED(CONFIG_ZRAM_WRITEBACK) &&
	     zram_test_flag(meta, index, ZRAM_WB)))
		return 0;
	return meta->table[index].handle;
}

static void zram_set_handle(struct zram_meta *meta, size_t index,
			    unsigned long handle)
{
	meta->table[index].handle = handle;
}

static unsigned long zram_get_element(struct zram_meta *meta, size_t index)
{
	return meta->table[index].element;
}

static void zram_set_element(struct zram_meta *meta, size_t index,
			     unsigned long element)
{
	meta->table[index].element = element;
}

static size_t zram_get_obj_size(struct zram_meta *meta, size_t index)
{
	return meta->table[index].flags & (BIT(ZRAM_FLAG_SHIFT) - 1);
}

static void zram_set_obj_size(struct zram_meta *meta, size_t index, size_t size)
{
	unsigned long flags = meta->table[index].flags;

	meta->table[index].flags = (flags & ~(BIT(ZRAM_FLAG_SHIFT) - 1)) |
				  size;
}

static inline bool is_partial_io(struct bio_vec *bvec)
{
	return bvec->bv_len != PAGE_SIZE;
}

static void zram_revalidate_disk(struct zram *zram)
{
	revalidate_disk(zram->disk);
	/* revalidate_disk reset the BDI_CAP_STABLE_WRITES so set again */
	zram->disk->queue->backing_dev_info.capabilities |=
		BDI_CAP_STABLE_WRITES;
}

/*
 * Check if request is within bounds and aligned on zram logical blocks.
 */
static inline bool valid_io_request(struct zram *zram,
		sector_t start, unsigned int size)
{
	u64 end, bound;

	/* unaligned request */
	if (unlikely(start & (ZRAM_SECTOR_PER_LOGICAL_BLOCK - 1)))
		return false;
	if (unlikely(size & (ZRAM_LOGICAL_BLOCK_SIZE - 1)))
		return false;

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
	if (*offset + bvec->bv_len >= PAGE_SIZE)
		(*index)++;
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

static bool page_same_filled(const void *ptr, unsigned long *element)
{
	const unsigned long *page = ptr;
	unsigned long value = page[0];
	unsigned int pos;

	for (pos = 1; pos < PAGE_SIZE / sizeof(*page); pos++) {
		if (page[pos] != value)
			return false;
	}

	*element = value;
	return true;
}

static void zram_fill(void *dst, size_t len, unsigned long element,
		      unsigned int offset)
{
	const u8 *pattern = (const u8 *)&element;
	size_t start = offset % sizeof(element);

	if (!element) {
		memset(dst, 0, len);
		return;
	}

	if (start) {
		size_t head = min(len, sizeof(element) - start);

		memcpy(dst, pattern + start, head);
		dst += head;
		len -= head;
	}

	while (len >= sizeof(element)) {
		put_unaligned(element, (unsigned long *)dst);
		dst += sizeof(element);
		len -= sizeof(element);
	}
	if (len)
		memcpy(dst, pattern, len);
}

static void handle_inline_page(struct bio_vec *bvec, unsigned long element,
			       int offset)
{
	struct page *page = bvec->bv_page;
	void *user_mem;

	user_mem = kmap_atomic(page);
	zram_fill(user_mem + bvec->bv_offset, bvec->bv_len, element, offset);
	kunmap_atomic(user_mem);

	flush_dcache_page(page);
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

static ssize_t orig_data_size_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	deprecated_attr_warn("orig_data_size");
	return scnprintf(buf, PAGE_SIZE, "%llu\n",
		(u64)(atomic64_read(&zram->stats.pages_stored)) << PAGE_SHIFT);
}

static ssize_t mem_used_total_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u64 val = 0;
	struct zram *zram = dev_to_zram(dev);

	deprecated_attr_warn("mem_used_total");
	down_read(&zram->init_lock);
	if (init_done(zram)) {
		struct zram_meta *meta = zram->meta;
		val = zs_get_total_pages(meta->mem_pool);
	}
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", val << PAGE_SHIFT);
}

static ssize_t mem_limit_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u64 val;
	struct zram *zram = dev_to_zram(dev);

	deprecated_attr_warn("mem_limit");
	down_read(&zram->init_lock);
	val = zram->limit_pages;
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", val << PAGE_SHIFT);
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

static ssize_t mem_used_max_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	u64 val = 0;
	struct zram *zram = dev_to_zram(dev);

	deprecated_attr_warn("mem_used_max");
	down_read(&zram->init_lock);
	if (init_done(zram))
		val = atomic_long_read(&zram->stats.max_used_pages);
	up_read(&zram->init_lock);

	return scnprintf(buf, PAGE_SIZE, "%llu\n", val << PAGE_SHIFT);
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
		struct zram_meta *meta = zram->meta;
		atomic_long_set(&zram->stats.max_used_pages,
				zs_get_total_pages(meta->mem_pool));
	}
	up_read(&zram->init_lock);

	return len;
}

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

static ssize_t comp_algorithm_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	size_t sz;
	struct zram *zram = dev_to_zram(dev);

	down_read(&zram->init_lock);
	sz = zcomp_available_show(zram->compressor, buf);
	up_read(&zram->init_lock);

	return sz;
}

static ssize_t comp_algorithm_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	char compressor[CRYPTO_MAX_ALG_NAME];
	size_t sz;

	strlcpy(compressor, buf, sizeof(compressor));
	/* ignore trailing newline */
	sz = strlen(compressor);
	if (sz > 0 && compressor[sz - 1] == '\n')
		compressor[sz - 1] = 0x00;

	if (!zcomp_available_algorithm(compressor))
		return -EINVAL;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		up_write(&zram->init_lock);
		pr_info("Can't change algorithm for initialized device\n");
		return -EBUSY;
	}

	strlcpy(zram->compressor, compressor, sizeof(zram->compressor));
	up_write(&zram->init_lock);
	return len;
}

static ssize_t compact_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_meta *meta;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}

	meta = zram->meta;
	zs_compact(meta->mem_pool);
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
		mem_used = zs_get_total_pages(zram->meta->mem_pool);
		zs_pool_stats(zram->meta->mem_pool, &pool_stats);
	}

	orig_size = atomic64_read(&zram->stats.pages_stored);
	max_used = atomic_long_read(&zram->stats.max_used_pages);

	ret = scnprintf(buf, PAGE_SIZE,
			"%8llu %8llu %8llu %8lu %8ld %8llu %8lu\n",
			orig_size << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.compr_data_size),
			mem_used << PAGE_SHIFT,
			zram->limit_pages << PAGE_SHIFT,
			max_used << PAGE_SHIFT,
			(u64)atomic64_read(&zram->stats.zero_pages),
			atomic_long_read(&pool_stats.pages_compacted));
	up_read(&zram->init_lock);

	return ret;
}

static ssize_t debug_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	int version = 1;
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE,
			"version: %d\n%8llu\n",
			version,
			(u64)atomic64_read(&zram->stats.writestall));
	up_read(&zram->init_lock);

	return ret;
}

static DEVICE_ATTR_RO(io_stat);
static DEVICE_ATTR_RO(mm_stat);
static DEVICE_ATTR_RO(debug_stat);
ZRAM_ATTR_RO(num_reads);
ZRAM_ATTR_RO(num_writes);
ZRAM_ATTR_RO(failed_reads);
ZRAM_ATTR_RO(failed_writes);
ZRAM_ATTR_RO(invalid_io);
ZRAM_ATTR_RO(notify_free);
ZRAM_ATTR_RO(zero_pages);
ZRAM_ATTR_RO(compr_data_size);

static ssize_t same_pages_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);

	return scnprintf(buf, PAGE_SIZE, "%llu\n",
			 (u64)atomic64_read(&zram->stats.same_pages));
}
static DEVICE_ATTR_RO(same_pages);

#ifdef CONFIG_ZRAM_WRITEBACK
#define ZRAM_BACKING_MODE (FMODE_READ | FMODE_WRITE | FMODE_EXCL)

/* Samsung's packed records are an index and length followed by the payload. */
struct zram_wb_header {
	__le32 index;
	__le32 size;
};

struct zram_bd_stats {
	u64 expire;
	u64 count;
	u64 reads;
	u64 writes;
	u64 objcnt;
	u64 size;		/* Live payload bytes, including raw pages. */
	u64 max_count;
	u64 max_size;		/* Payload bytes at peak block occupancy. */
	u64 ppr_count;
	u64 ppr_reads;		/* Read requests for PPR objects. */
	u64 ppr_writes;
	u64 ppr_objcnt;
	u64 ppr_size;
	u64 ppr_max_count;	/* PPR blocks at the overall occupancy peak. */
	u64 ppr_max_size;
	u64 ppr_expire;		/* Exclude PPR reads from the LRU ratio. */
	u64 objreads;
	u64 objwrites;
};

struct zram_backing {
	struct block_device *bdev;
	char *path;
	unsigned long nr_pages;
	unsigned long *bitmap;
	unsigned int *refs;
	unsigned long alloc_cursor;
	/* Serializes the allocation map, references and statistics. */
	spinlock_t lock;
	struct zram_bd_stats stats;
	struct bio_set *bio_set;
	struct workqueue_struct *read_wq;
#ifdef CONFIG_PROCESS_RECLAIM
	unsigned long *prefetching;
	struct workqueue_struct *prefetch_wq;
#endif
#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	struct zram *zram;
	struct task_struct *lru_task;
	struct notifier_block launch_nb;
	wait_queue_head_t lru_wait;
	atomic_t lru_pending;
	unsigned long last_compact;
#endif
};

#ifdef CONFIG_ZRAM_LRU_WRITEBACK
static int zram_lru_start(struct zram *zram, struct zram_backing *backing);
static void zram_lru_stop(struct zram_backing *backing);
static void zram_lru_kick(struct zram_backing *backing);
#else
static int zram_lru_start(struct zram *zram, struct zram_backing *backing)
{
	return 0;
}
static void zram_lru_stop(struct zram_backing *backing) {}
static void zram_lru_kick(struct zram_backing *backing) {}
#endif

struct zram_read_io {
	struct zram *zram;
	struct bio *parent;
	unsigned long block;
	unsigned long start_time;
	struct bvec_iter iter;
	struct page *src;
	struct page *dst;
	unsigned int offset;
	unsigned int size;
	u32 index;
	bool fragmented;
	bool ppr;
	struct bio_vec vec;
	struct work_struct work;
	struct bio bio;
};

static void zram_backing_free(struct zram_backing *backing)
{
	if (!backing)
		return;

	zram_lru_stop(backing);
#ifdef CONFIG_PROCESS_RECLAIM
	if (backing->prefetch_wq)
		destroy_workqueue(backing->prefetch_wq);
	vfree(backing->prefetching);
#endif
	if (backing->read_wq)
		destroy_workqueue(backing->read_wq);
	if (backing->bio_set)
		bioset_free(backing->bio_set);
	vfree(backing->refs);
	vfree(backing->bitmap);
	blkdev_put(backing->bdev, ZRAM_BACKING_MODE);
	kfree(backing->path);
	kfree(backing);
}

static void zram_reset_backing(struct zram *zram)
{
	lockdep_assert_held(&zram->init_lock);
	zram_backing_free(zram->backing);
	zram->backing = NULL;
}

static ssize_t backing_dev_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	ssize_t ret;

	down_read(&zram->init_lock);
	ret = scnprintf(buf, PAGE_SIZE, "%s\n",
			zram->backing ? zram->backing->path : "none");
	up_read(&zram->init_lock);
	return ret;
}

static ssize_t backing_dev_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_backing *backing;
	struct block_device *bdev;
	size_t path_len = len;
	char *path;
	u64 nr_pages;
	int ret;

	if (PAGE_SIZE != ZRAM_LOGICAL_BLOCK_SIZE)
		return -EOPNOTSUPP;
	if (path_len && buf[path_len - 1] == '\n')
		path_len--;
	if (!path_len || path_len >= PATH_MAX || memchr(buf, '\0', path_len))
		return -EINVAL;
	path = kmemdup_nul(buf, path_len, GFP_KERNEL);
	if (!path)
		return -ENOMEM;

	down_write(&zram->init_lock);
	if (init_done(zram)) {
		ret = -EBUSY;
		goto out;
	}
	if (!strcmp(path, "none")) {
		zram_reset_backing(zram);
		ret = len;
		goto out;
	}

	bdev = lookup_bdev(path);
	if (IS_ERR(bdev)) {
		ret = PTR_ERR(bdev);
		goto out;
	}
	if (MAJOR(bdev->bd_dev) == zram_major) {
		bdput(bdev);
		ret = -EINVAL;
		goto out;
	}
	if (zram->backing && zram->backing->bdev == bdev) {
		bdput(bdev);
		ret = len;
		goto out;
	}
	/* blkdev_get consumes the lookup reference even on failure. */
	ret = blkdev_get(bdev, ZRAM_BACKING_MODE, zram);
	if (ret)
		goto out;
	if (bdev_read_only(bdev)) {
		ret = -EROFS;
		goto put_bdev;
	}
	if (bdev_logical_block_size(bdev) > PAGE_SIZE) {
		ret = -EINVAL;
		goto put_bdev;
	}
	nr_pages = i_size_read(bdev->bd_inode) >> PAGE_SHIFT;
	if (nr_pages < 2 || nr_pages > SIZE_MAX / sizeof(*backing->refs)) {
		ret = -EINVAL;
		goto put_bdev;
	}
	backing = kzalloc(sizeof(*backing), GFP_KERNEL);
	if (!backing) {
		ret = -ENOMEM;
		goto put_bdev;
	}
	backing->bdev = bdev;
	backing->nr_pages = nr_pages;
	spin_lock_init(&backing->lock);
#ifdef CONFIG_PROCESS_RECLAIM
	backing->prefetching = vzalloc(BITS_TO_LONGS(nr_pages) * sizeof(long));
	backing->prefetch_wq = alloc_workqueue("zram-prefetch", WQ_UNBOUND, 0);
	if (!backing->prefetching || !backing->prefetch_wq) {
		zram_backing_free(backing);
		ret = -ENOMEM;
		goto out;
	}
#endif
	backing->bitmap = vzalloc(BITS_TO_LONGS(nr_pages) * sizeof(long));
	backing->refs = vzalloc(nr_pages * sizeof(*backing->refs));
	backing->bio_set = bioset_create_nobvec(BIO_POOL_SIZE,
					      offsetof(struct zram_read_io, bio));
	backing->read_wq = alloc_workqueue("zram-read", WQ_MEM_RECLAIM, 0);
	if (!backing->bitmap || !backing->refs || !backing->bio_set ||
	    !backing->read_wq) {
		zram_backing_free(backing);
		ret = -ENOMEM;
		goto out;
	}
	/* Block zero is reserved as the allocation failure sentinel. */
	__set_bit(0, backing->bitmap);
	backing->alloc_cursor = 1;
	ret = zram_lru_start(zram, backing);
	if (ret) {
		zram_backing_free(backing);
		goto out;
	}
	backing->path = path;
	path = NULL;
	zram_reset_backing(zram);
	zram->backing = backing;
#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	/* Samsung userspace provisions the shared budget after attach. */
	spin_lock_irq(&zram->wb_quota.lock);
	zram->wb_quota.enabled = true;
	spin_unlock_irq(&zram->wb_quota.lock);
#endif
	ret = len;
	goto out;

put_bdev:
	blkdev_put(bdev, ZRAM_BACKING_MODE);
out:
	up_write(&zram->init_lock);
	kfree(path);
	return ret;
}
static DEVICE_ATTR_RW(backing_dev);

static unsigned long zram_backing_alloc(struct zram_backing *backing, bool ppr)
{
	unsigned long flags, block, start;

	spin_lock_irqsave(&backing->lock, flags);
	start = backing->alloc_cursor;
	if (start < 1 || start >= backing->nr_pages)
		start = 1;
	block = find_next_zero_bit(backing->bitmap, backing->nr_pages, start);
	if (block == backing->nr_pages) {
		block = find_next_zero_bit(backing->bitmap, start, 1);
		if (block == start)
			block = 0;
	}
	if (block) {
		__set_bit(block, backing->bitmap);
		backing->refs[block] = 1;
		backing->stats.count++;
		if (ppr)
			backing->stats.ppr_count++;
		backing->alloc_cursor = (block + 1 < backing->nr_pages) ?
					block + 1 : 1;
	}
	spin_unlock_irqrestore(&backing->lock, flags);
	return block;
}

/* The slot lock ensures that its backing reference is live. */
static void zram_backing_read_ref(struct zram_backing *backing,
				  unsigned long block, bool first_access,
				  bool ppr)
{
	unsigned long flags;

	spin_lock_irqsave(&backing->lock, flags);
	backing->refs[block]++;
	backing->stats.objreads++;
	if (ppr)
		backing->stats.ppr_reads++;
	if (first_access) {
		backing->stats.expire++;
		if (ppr)
			backing->stats.ppr_expire++;
	}
	spin_unlock_irqrestore(&backing->lock, flags);
}

/* The submitting batch owns a block reference throughout publication. */
static void zram_backing_publish(struct zram_backing *backing,
				 unsigned long block, unsigned int size,
				 bool ppr)
{
	struct zram_bd_stats *stats = &backing->stats;
	unsigned long flags;

	spin_lock_irqsave(&backing->lock, flags);
	backing->refs[block]++;
	stats->objcnt++;
	stats->size += size;
	if (ppr) {
		stats->ppr_objcnt++;
		stats->ppr_size += size;
	}
	if (stats->count > stats->max_count ||
	    (stats->count == stats->max_count &&
	     stats->size > stats->max_size)) {
		stats->max_count = stats->count;
		stats->max_size = stats->size;
		stats->ppr_max_count = stats->ppr_count;
		stats->ppr_max_size = stats->ppr_size;
	}
	spin_unlock_irqrestore(&backing->lock, flags);
}

static void zram_backing_put_locked(struct zram_backing *backing,
				    unsigned long block, bool ppr)
{
	if (!--backing->refs[block]) {
		backing->stats.count--;
		if (ppr)
			backing->stats.ppr_count--;
		__clear_bit(block, backing->bitmap);
	}
}

static void zram_backing_put(struct zram_backing *backing, unsigned long block,
			     bool ppr)
{
	unsigned long flags;

	spin_lock_irqsave(&backing->lock, flags);
	zram_backing_put_locked(backing, block, ppr);
	spin_unlock_irqrestore(&backing->lock, flags);
}

static void zram_backing_free_slot(struct zram_backing *backing,
				  unsigned long block, unsigned int size,
				  bool expired, bool ppr)
{
	unsigned long flags;

	spin_lock_irqsave(&backing->lock, flags);
	backing->stats.objcnt--;
	backing->stats.size -= size;
	if (expired)
		backing->stats.expire--;
	if (ppr) {
		backing->stats.ppr_objcnt--;
		backing->stats.ppr_size -= size;
		if (expired)
			backing->stats.ppr_expire--;
	}
	zram_backing_put_locked(backing, block, ppr);
	spin_unlock_irqrestore(&backing->lock, flags);
}

static void zram_backing_written(struct zram_backing *backing,
				 unsigned int objects, bool ppr)
{
	unsigned long flags;

	spin_lock_irqsave(&backing->lock, flags);
	backing->stats.writes++;
	backing->stats.objwrites += objects;
	if (ppr)
		backing->stats.ppr_writes++;
	spin_unlock_irqrestore(&backing->lock, flags);
}

static void zram_backing_submit_read(struct zram_backing *backing)
{
	unsigned long flags;

	spin_lock_irqsave(&backing->lock, flags);
	backing->stats.reads++;
	spin_unlock_irqrestore(&backing->lock, flags);
}

static ssize_t bd_stat_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_backing *backing;
	struct zram_bd_stats stats = {};
	unsigned long flags;

	down_read(&zram->init_lock);
	backing = zram->backing;
	if (backing) {
		spin_lock_irqsave(&backing->lock, flags);
		stats = backing->stats;
		spin_unlock_irqrestore(&backing->lock, flags);
	}
	up_read(&zram->init_lock);
	/* Backing devices are enabled only on 4 KiB page kernels. */
	return scnprintf(buf, PAGE_SIZE,
		"%8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu %8llu\n",
		stats.expire, stats.count, stats.reads, stats.writes,
		stats.objcnt,
		stats.size >> ZRAM_LOGICAL_BLOCK_SHIFT, stats.max_count,
		stats.max_size >> ZRAM_LOGICAL_BLOCK_SHIFT,
		stats.ppr_count, stats.ppr_reads, stats.ppr_writes,
		stats.ppr_objcnt,
		stats.ppr_size >> ZRAM_LOGICAL_BLOCK_SHIFT, stats.ppr_max_count,
		stats.ppr_max_size >> ZRAM_LOGICAL_BLOCK_SHIFT,
		stats.objreads, stats.objwrites);
}

static ssize_t bd_stat_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_backing *backing;
	unsigned long flags;

	/* Samsung resets the four peak fields on any write to this node. */
	down_read(&zram->init_lock);
	backing = zram->backing;
	if (backing) {
		spin_lock_irqsave(&backing->lock, flags);
		backing->stats.max_count = 0;
		backing->stats.max_size = 0;
		backing->stats.ppr_max_count = 0;
		backing->stats.ppr_max_size = 0;
		spin_unlock_irqrestore(&backing->lock, flags);
	}
	up_read(&zram->init_lock);
	return len;
}
static DEVICE_ATTR_RW(bd_stat);
#else
static void zram_reset_backing(struct zram *zram) {}
#endif

static inline bool zram_meta_get(struct zram *zram)
{
	if (atomic_inc_not_zero(&zram->refcount))
		return true;
	return false;
}

static inline void zram_meta_put(struct zram *zram)
{
	if (atomic_dec_and_test(&zram->refcount))
		complete(&zram->io_done);
}

static void zram_meta_free(struct zram_meta *meta, u64 disksize)
{
	size_t num_pages = disksize >> PAGE_SHIFT;
	size_t index;

	/* Free resident objects. Reset releases the drained backing map. */
	for (index = 0; index < num_pages; index++) {
		unsigned long handle = zram_get_handle(meta, index);

		if (!handle)
			continue;

		zs_free(meta->mem_pool, handle);
	}

	zs_destroy_pool(meta->mem_pool);
#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	vfree(meta->lru_slots);
#endif
	vfree(meta->table);
	kfree(meta);
}

static struct zram_meta *zram_meta_alloc(struct zram *zram, u64 disksize)
{
	size_t num_pages;
	struct zram_meta *meta = kzalloc(sizeof(*meta), GFP_KERNEL);

	if (!meta)
		return NULL;

	num_pages = disksize >> PAGE_SHIFT;
	meta->table = vzalloc(num_pages * sizeof(*meta->table));
	if (!meta->table) {
		pr_err("Error allocating zram address table\n");
		goto out_error;
	}

#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	if (zram->backing) {
		meta->lru_slots = vzalloc(num_pages * sizeof(*meta->lru_slots));
		if (!meta->lru_slots)
			goto out_error;
		INIT_LIST_HEAD(&meta->lru);
		INIT_LIST_HEAD(&meta->huge_lru);
		spin_lock_init(&meta->lru_lock);
	}
#endif
	meta->mem_pool = zs_create_pool(zram->disk->disk_name);
	if (!meta->mem_pool) {
		pr_err("Error creating memory pool\n");
		goto out_error;
	}
	meta->huge_class_size = zs_huge_class_size(meta->mem_pool);

	return meta;

out_error:
#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	vfree(meta->lru_slots);
#endif
	vfree(meta->table);
	kfree(meta);
	return NULL;
}

#ifdef CONFIG_ZRAM_LRU_WRITEBACK
/* List membership and order are protected by lru_lock, below the slot lock. */
static inline bool zram_slot_is_huge(struct zram_meta *meta, u32 index)
{
	return zram_get_obj_size(meta, index) == PAGE_SIZE;
}

static void zram_lru_add(struct zram_meta *meta, u32 index)
{
	unsigned long flags;
	bool huge;

	if (!meta->lru_slots)
		return;

	huge = zram_slot_is_huge(meta, index);
	spin_lock_irqsave(&meta->lru_lock, flags);
	if (huge) {
		list_add_tail(&meta->lru_slots[index], &meta->huge_lru);
		meta->huge_lru_count++;
	} else {
		list_add_tail(&meta->lru_slots[index], &meta->lru);
		meta->lru_count++;
	}
	spin_unlock_irqrestore(&meta->lru_lock, flags);
}

static void zram_lru_remove(struct zram_meta *meta, u32 index)
{
	struct list_head *entry;
	unsigned long flags;
	bool huge;

	if (!meta->lru_slots)
		return;

	entry = &meta->lru_slots[index];
	if (!READ_ONCE(entry->next))
		return;
	huge = zram_slot_is_huge(meta, index);
	spin_lock_irqsave(&meta->lru_lock, flags);
	if (entry->next) {
		list_del(entry);
		WRITE_ONCE(entry->next, NULL);
		if (huge)
			meta->huge_lru_count--;
		else
			meta->lru_count--;
	}
	spin_unlock_irqrestore(&meta->lru_lock, flags);
}

static void zram_lru_touch(struct zram_meta *meta, u32 index)
{
	struct list_head *entry, *head;
	unsigned long flags;

	if (!meta->lru_slots)
		return;

	entry = &meta->lru_slots[index];
	if (!READ_ONCE(entry->next))
		return;
	head = zram_slot_is_huge(meta, index) ? &meta->huge_lru : &meta->lru;
	spin_lock_irqsave(&meta->lru_lock, flags);
	if (entry->next)
		list_move_tail(entry, head);
	spin_unlock_irqrestore(&meta->lru_lock, flags);
}
#else
static void zram_lru_add(struct zram_meta *meta, u32 index) {}
static void zram_lru_remove(struct zram_meta *meta, u32 index) {}
static void zram_lru_touch(struct zram_meta *meta, u32 index) {}
#endif

/* The caller holds the slot lock. */
static void zram_slot_invalidate(struct zram_meta *meta, u32 index)
{
	if (!IS_ENABLED(CONFIG_ZRAM_WRITEBACK))
		return;

	zram_clear_flag(meta, index, ZRAM_IDLE);
	if (zram_test_flag(meta, index, ZRAM_WB_PENDING))
		zram_set_flag(meta, index, ZRAM_WB_STALE);
}

static void zram_slot_accessed(struct zram_meta *meta, u32 index)
{
	zram_slot_invalidate(meta, index);
	zram_lru_touch(meta, index);
}

/* The caller holds the slot lock. */
static void zram_free_page(struct zram *zram, size_t index)
{
	struct zram_meta *meta = zram->meta;
	unsigned long handle;

	zram_slot_invalidate(meta, index);
	zram_lru_remove(meta, index);
#ifdef CONFIG_ZRAM_WRITEBACK
	if (zram_test_flag(meta, index, ZRAM_WB)) {
		unsigned long block = zram_get_element(meta, index);
		unsigned int size = zram_get_obj_size(meta, index) &
				    (ZRAM_LOGICAL_BLOCK_SIZE - 1);
		bool expired = zram_test_flag(meta, index, ZRAM_WB_EXPIRE);
		bool ppr = zram_test_flag(meta, index, ZRAM_WB_PPR);

		zram_backing_free_slot(zram->backing, block, size ?: PAGE_SIZE,
				       expired, ppr);
		zram_clear_flag(meta, index, ZRAM_WB_PPR);
		zram_clear_flag(meta, index, ZRAM_WB_EXPIRE);
		zram_clear_flag(meta, index, ZRAM_WB);
		zram_set_element(meta, index, 0);
		zram_set_obj_size(meta, index, 0);
		atomic64_dec(&zram->stats.pages_stored);
		return;
	}
#endif
	if (zram_test_flag(meta, index, ZRAM_SAME)) {
		if (zram_get_element(meta, index))
			atomic64_dec(&zram->stats.pages_stored);
		else
			atomic64_dec(&zram->stats.zero_pages);
		atomic64_dec(&zram->stats.same_pages);
		zram_set_element(meta, index, 0);
		zram_clear_flag(meta, index, ZRAM_SAME);
		return;
	}

	handle = zram_get_handle(meta, index);
	if (!handle)
		return;

	zs_free(meta->mem_pool, handle);

	atomic64_sub(zram_get_obj_size(meta, index),
			&zram->stats.compr_data_size);
	atomic64_dec(&zram->stats.pages_stored);

	zram_set_handle(meta, index, 0);
	zram_set_obj_size(meta, index, 0);
}

static int zram_decompress_page_locked(struct zram *zram, char *mem, u32 index)
{
	int ret = 0;
	unsigned char *cmem;
	struct zram_meta *meta = zram->meta;
	unsigned long handle;
	unsigned int size;

	if (IS_ENABLED(CONFIG_ZRAM_WRITEBACK) &&
	    zram_test_flag(meta, index, ZRAM_WB))
		return -EIO;
	handle = zram_get_handle(meta, index);

	if (!handle) {
		unsigned long element = zram_get_element(meta, index);

		zram_fill(mem, PAGE_SIZE, element, 0);
		return 0;
	}

	size = zram_get_obj_size(meta, index);
	cmem = zs_map_object(meta->mem_pool, handle, ZS_MM_RO);
	if (size == PAGE_SIZE) {
		memcpy(mem, cmem, PAGE_SIZE);
	} else {
		struct zcomp_strm *zstrm = zcomp_stream_get(zram->comp);

		ret = zcomp_decompress(zstrm, cmem, size, mem);
		zcomp_stream_put(zram->comp);
	}
	zs_unmap_object(meta->mem_pool, handle);

	/* Should NEVER happen. Return bio error if it does. */
	if (unlikely(ret)) {
		pr_err("Decompression failed! err=%d, page=%u\n", ret, index);
		return ret;
	}

	return 0;
}

static int zram_decompress_page(struct zram *zram, char *mem, u32 index)
{
	int ret;

	zram_slot_lock(zram->meta, index);
	zram_slot_accessed(zram->meta, index);
	ret = zram_decompress_page_locked(zram, mem, index);
	zram_slot_unlock(zram->meta, index);
	return ret;
}

#ifdef CONFIG_ZRAM_WRITEBACK
struct zram_wb_reservation {
	unsigned int units;
	bool limited;
};

/* Budget and reservations count physical 4 KiB blocks. */
static int zram_wb_reserve(struct zram *zram, unsigned int units,
			   struct zram_wb_reservation *reservation)
{
	struct zram_wb_quota *quota = &zram->wb_quota;
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&quota->lock, flags);
	if (quota->enabled &&
	    (units > quota->remaining ||
	     quota->in_flight > quota->remaining - units)) {
		ret = -EIO;
	} else {
		quota->in_flight += units;
		reservation->units = units;
		reservation->limited = quota->enabled;
	}
	spin_unlock_irqrestore(&quota->lock, flags);
	return ret;
}

static void zram_wb_complete(struct zram *zram,
			     const struct zram_wb_reservation *reservation,
			     bool written)
{
	struct zram_wb_quota *quota = &zram->wb_quota;
	unsigned long flags;
	unsigned int units = reservation->units;

	spin_lock_irqsave(&quota->lock, flags);
	quota->in_flight -= units;
	/*
	 * Charge writes covered at submission or completion. A concurrent
	 * userspace update can replace the budget while I/O is in flight.
	 */
	if (written && (reservation->limited || quota->enabled))
		quota->remaining -= min_t(u64, quota->remaining, units);
	spin_unlock_irqrestore(&quota->lock, flags);
}

static ssize_t writeback_limit_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_wb_quota *quota = &zram->wb_quota;
	unsigned long flags;
	u64 remaining;

	spin_lock_irqsave(&quota->lock, flags);
	remaining = quota->remaining;
	spin_unlock_irqrestore(&quota->lock, flags);
	return scnprintf(buf, PAGE_SIZE, "%llu\n", remaining);
}

static ssize_t writeback_limit_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_wb_quota *quota = &zram->wb_quota;
	unsigned long flags;
	u64 remaining;

	if (kstrtoull(buf, 10, &remaining))
		return -EINVAL;

	down_read(&zram->init_lock);
	spin_lock_irqsave(&quota->lock, flags);
	quota->remaining = remaining;
	spin_unlock_irqrestore(&quota->lock, flags);
	zram_lru_kick(zram->backing);
	up_read(&zram->init_lock);
	return len;
}
static DEVICE_ATTR_RW(writeback_limit);

static ssize_t writeback_limit_enable_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_wb_quota *quota = &zram->wb_quota;
	unsigned long flags;
	bool enabled;

	spin_lock_irqsave(&quota->lock, flags);
	enabled = quota->enabled;
	spin_unlock_irqrestore(&quota->lock, flags);
	return scnprintf(buf, PAGE_SIZE, "%d\n", enabled);
}

static ssize_t writeback_limit_enable_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_wb_quota *quota = &zram->wb_quota;
	unsigned long flags;
	u64 enabled;

	if (kstrtoull(buf, 10, &enabled))
		return -EINVAL;

	down_read(&zram->init_lock);
	spin_lock_irqsave(&quota->lock, flags);
	quota->enabled = enabled != 0;
	spin_unlock_irqrestore(&quota->lock, flags);
	zram_lru_kick(zram->backing);
	up_read(&zram->init_lock);
	return len;
}
static DEVICE_ATTR_RW(writeback_limit_enable);

enum zram_writeback_mode {
	ZRAM_WB_SELECT_ANY = 0,
	ZRAM_WB_SELECT_IDLE = BIT(0),
	ZRAM_WB_SELECT_HUGE = BIT(1),
};

static ssize_t idle_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	struct zram_meta *meta;
	unsigned long index, nr_pages;

	if (!sysfs_streq(buf, "all"))
		return -EINVAL;

	down_read(&zram->init_lock);
	if (!init_done(zram)) {
		up_read(&zram->init_lock);
		return -EINVAL;
	}

	meta = zram->meta;
	nr_pages = zram->disksize >> PAGE_SHIFT;
	for (index = 0; index < nr_pages; index++) {
		zram_slot_lock(meta, index);
		/* Leave the pending snapshot's idle state alone. */
		if (!zram_test_flag(meta, index, ZRAM_WB_PENDING) &&
		    (zram_get_handle(meta, index) ||
		     zram_test_flag(meta, index, ZRAM_SAME) ||
		     zram_test_flag(meta, index, ZRAM_WB)))
			zram_set_flag(meta, index, ZRAM_IDLE);
		zram_slot_unlock(meta, index);
		cond_resched();
	}

	up_read(&zram->init_lock);
	return len;
}
static DEVICE_ATTR_WO(idle);

#define ZRAM_WB_MAX_OBJECTS 32

struct zram_wb_entry {
	u32 index;
	unsigned int offset;
	unsigned int size;	/* Zero denotes a full raw page. */
#ifdef CONFIG_PROCESS_RECLAIM
	const struct swap_reclaim_entry *reclaim;
#endif
};

struct zram_wb_batch {
	struct page *page;
	unsigned int count;
	unsigned int used;
	bool ppr;
	struct zram_wb_entry entries[ZRAM_WB_MAX_OBJECTS];
};

/* The caller holds the slot lock, including during the snapshot copy. */
static int zram_wb_stage_locked(struct zram *zram, u32 index,
				enum zram_writeback_mode mode,
				struct zram_wb_batch *batch,
				struct zram_wb_batch *raw_batch)
{
	struct zram_meta *meta = zram->meta;
	struct zram_wb_batch *target = batch;
	struct zram_wb_header header;
	unsigned long handle;
	unsigned int size, record_size;
	bool raw;
	void *dst, *src;
	int ret = 0;

	handle = zram_get_handle(meta, index);
	size = zram_get_obj_size(meta, index);
	if (!handle || zram_test_flag(meta, index, ZRAM_WB_PENDING) ||
	    ((mode & ZRAM_WB_SELECT_HUGE) && size != PAGE_SIZE) ||
	    ((mode & ZRAM_WB_SELECT_IDLE) &&
	     !zram_test_flag(meta, index, ZRAM_IDLE)))
		return 0;

	raw = size > PAGE_SIZE - sizeof(header);
	record_size = raw ? PAGE_SIZE : sizeof(header) + size;
	if (raw && batch->used && raw_batch)
		target = raw_batch;
	if (target->count == ARRAY_SIZE(target->entries) ||
	    record_size > PAGE_SIZE - target->used)
		return -EAGAIN;

	dst = kmap_atomic(target->page);
	if (raw) {
		ret = zram_decompress_page_locked(zram, dst, index);
	} else {
		void *record = dst + target->used;

		header.index = cpu_to_le32(index);
		header.size = cpu_to_le32(size);
		memcpy(record, &header, sizeof(header));
		src = zs_map_object(meta->mem_pool, handle, ZS_MM_RO);
		memcpy(record + sizeof(header), src, size);
		zs_unmap_object(meta->mem_pool, handle);
	}
	kunmap_atomic(dst);
	if (ret)
		return ret;

	target->entries[target->count++] = (struct zram_wb_entry) {
		.index = index,
		.offset = target->used,
		.size = raw ? 0 : size,
	};
	target->used += record_size;
	zram_set_flag(meta, index, ZRAM_WB_PENDING);
	return 0;
}

static int zram_wb_stage(struct zram *zram, u32 index,
			enum zram_writeback_mode mode,
			struct zram_wb_batch *batch,
			struct zram_wb_batch *raw_batch)
{
	int ret;

	zram_slot_lock(zram->meta, index);
	ret = zram_wb_stage_locked(zram, index, mode, batch, raw_batch);
	zram_slot_unlock(zram->meta, index);
	return ret;
}

/* Encode the record location in the low slot bits, leaving the block intact. */
static unsigned int zram_wb_location(const struct zram_wb_entry *entry)
{
	BUILD_BUG_ON(2 * ZRAM_LOGICAL_BLOCK_SHIFT > ZRAM_FLAG_SHIFT);
	return (entry->offset << ZRAM_LOGICAL_BLOCK_SHIFT) | entry->size;
}

static void zram_wb_finish(struct zram *zram, struct zram_wb_batch *batch,
			   unsigned long block, bool written)
{
	struct zram_meta *meta = zram->meta;
	unsigned int i;

	for (i = 0; i < batch->count; i++) {
		const struct zram_wb_entry *entry = &batch->entries[i];
		u32 index = entry->index;
		bool commit = written;

#ifdef CONFIG_PROCESS_RECLAIM
		if (commit && batch->ppr)
			commit = entry->reclaim &&
				 swap_reclaim_valid(entry->reclaim);
#endif
		zram_slot_lock(meta, index);
		zram_clear_flag(meta, index, ZRAM_WB_PENDING);
		/* Access and reuse invalidate each slot independently. */
		if (commit && !zram_test_flag(meta, index, ZRAM_WB_STALE)) {
			zram_free_page(zram, index);
			zram_backing_publish(zram->backing, block,
					     entry->size ?: PAGE_SIZE,
					     batch->ppr);
			zram_set_element(meta, index, block);
			zram_set_obj_size(meta, index, zram_wb_location(entry));
			zram_set_flag(meta, index, ZRAM_WB);
			if (batch->ppr)
				zram_set_flag(meta, index, ZRAM_WB_PPR);
			atomic64_inc(&zram->stats.pages_stored);
		}
		zram_clear_flag(meta, index, ZRAM_WB_STALE);
		zram_slot_unlock(meta, index);
	}
	batch->count = 0;
	batch->used = 0;
}

#ifdef CONFIG_PROCESS_RECLAIM
static bool zram_ppr_paused(void)
{
#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	if (am_app_launch_active())
		return true;
#endif
	return freezing(current) || fatal_signal_pending(current);
}

static unsigned int zram_ppr_prune(struct zram *zram,
				   struct zram_wb_batch *batch)
{
	struct zram_meta *meta = zram->meta;
	unsigned int i, records = 0, used = 0;
	void *dst;

	for (i = 0; i < batch->count; i++) {
		struct zram_wb_entry *entry = &batch->entries[i];
		bool valid = swap_reclaim_valid(entry->reclaim);

		zram_slot_lock(meta, entry->index);
		valid = valid &&
			!zram_test_flag(meta, entry->index, ZRAM_WB_STALE);
		zram_slot_unlock(meta, entry->index);
		if (valid)
			records++;
		else
			entry->reclaim = NULL;
	}
	if (!records)
		return 0;

	/* Keep the records contiguous after dropping invalid snapshots. */
	dst = kmap_atomic(batch->page);
	for (i = 0; i < batch->count; i++) {
		struct zram_wb_entry *entry = &batch->entries[i];
		unsigned int record_size;

		if (!entry->reclaim)
			continue;
		record_size = entry->size ?
			      sizeof(struct zram_wb_header) + entry->size :
			      PAGE_SIZE;
		if (used != entry->offset)
			memmove(dst + used, dst + entry->offset, record_size);
		entry->offset = used;
		used += record_size;
	}
	kunmap_atomic(dst);
	batch->used = used;
	return records;
}
#endif

static int zram_wb_flush(struct zram *zram, struct zram_wb_batch *batch,
			 bool sync)
{
	struct zram_backing *backing = zram->backing;
	struct zram_wb_reservation reservation;
	unsigned long block;
	struct bio_vec bvec;
	struct bio bio;
	unsigned int tail, records = batch->count;
	void *dst;
	int ret;

	if (!batch->count)
		return 0;

#ifdef CONFIG_PROCESS_RECLAIM
	if (batch->ppr) {
		if (zram_ppr_paused()) {
			zram_wb_finish(zram, batch, 0, false);
			return -EBUSY;
		}
		records = zram_ppr_prune(zram, batch);
		if (!records) {
			zram_wb_finish(zram, batch, 0, false);
			return 0;
		}
	}
#endif

	ret = zram_wb_reserve(zram, PAGE_SIZE / ZRAM_LOGICAL_BLOCK_SIZE,
			      &reservation);
	if (ret) {
		zram_wb_finish(zram, batch, 0, false);
		return ret;
	}

	block = zram_backing_alloc(backing, batch->ppr);
	if (!block) {
		ret = -ENOSPC;
		goto complete;
	}

	tail = PAGE_SIZE - batch->used;
	if (tail) {
		dst = kmap_atomic(batch->page);
		memset(dst + batch->used, 0, tail);
		if (tail >= sizeof(struct zram_wb_header))
			put_unaligned_le32(U32_MAX, dst + batch->used);
		kunmap_atomic(dst);
	}

	bio_init(&bio);
	bio.bi_io_vec = &bvec;
	bio.bi_max_vecs = 1;
	bio.bi_bdev = backing->bdev;
	bio.bi_iter.bi_sector = (sector_t)block << SECTORS_PER_PAGE_SHIFT;
	bio_set_op_attrs(&bio, REQ_OP_WRITE, sync ? REQ_SYNC : 0);
	if (bio_add_page(&bio, batch->page, PAGE_SIZE, 0) != PAGE_SIZE)
		ret = -EIO;
#ifdef CONFIG_PROCESS_RECLAIM
	else if (batch->ppr && zram_ppr_paused())
		ret = -EBUSY;
#endif
	else
		ret = submit_bio_wait(&bio);
complete:
	zram_wb_complete(zram, &reservation, !ret);
	if (!ret)
		zram_backing_written(backing, records, batch->ppr);
	zram_wb_finish(zram, batch, block, !ret);
	if (block)
		zram_backing_put(backing, block, batch->ppr);
	return ret;
}

static struct zram_wb_batch *zram_wb_alloc_batch(void)
{
	struct zram_wb_batch *batch;

	batch = kzalloc(sizeof(*batch), GFP_NOIO);
	if (!batch)
		return NULL;
	batch->page = alloc_page(GFP_NOIO);
	if (!batch->page) {
		kfree(batch);
		return NULL;
	}
	return batch;
}

static void zram_wb_free_batch(struct zram_wb_batch *batch)
{
	__free_page(batch->page);
	kfree(batch);
}

#define ZRAM_WB_INFLIGHT_MAX 8

struct zram_wb_io {
	struct zram_wb_batch *batch;
	struct zram_wb_reservation reservation;
	unsigned long block;
	unsigned int records;
	struct bio_vec bvec;
	struct bio bio;
	struct zram_wb_queue *queue;
};

struct zram_wb_queue {
	struct zram_wb_io ios[ZRAM_WB_INFLIGHT_MAX];
	struct zram_wb_batch *free_batches[ZRAM_WB_INFLIGHT_MAX];
	unsigned int count;
	unsigned int free_count;
	bool sync;
	bool flushed;
	bool plugged;
	atomic_t pending;
	struct completion done;
	struct blk_plug plug;
};

static void zram_wb_async_endio(struct bio *bio)
{
	struct zram_wb_io *io = container_of(bio, struct zram_wb_io, bio);
	struct zram_wb_queue *q = io->queue;

	if (atomic_dec_and_test(&q->pending))
		complete(&q->done);
}

static struct zram_wb_queue *zram_wb_queue_alloc(bool sync)
{
	struct zram_wb_queue *q;

	q = kzalloc(sizeof(*q), GFP_NOIO);
	if (q)
		q->sync = sync;
	return q;
}

static int zram_wb_queue_drain(struct zram *zram, struct zram_wb_queue *q)
{
	unsigned int i;
	int ret = 0;

	if (!q || !q->count)
		return 0;

	if (q->plugged) {
		blk_finish_plug(&q->plug);
		q->plugged = false;
	}
	if (!atomic_dec_and_test(&q->pending))
		wait_for_completion_io(&q->done);

	for (i = 0; i < q->count; i++) {
		struct zram_wb_io *io = &q->ios[i];
		int err = io->bio.bi_error;

		zram_wb_complete(zram, &io->reservation, !err);
		if (!err) {
			zram_backing_written(zram->backing, io->records,
					     io->batch->ppr);
			q->flushed = true;
		}
		zram_wb_finish(zram, io->batch, io->block, !err);
		zram_backing_put(zram->backing, io->block, io->batch->ppr);
		q->free_batches[q->free_count++] = io->batch;
		io->batch = NULL;
		if (err && !ret)
			ret = err;
	}
	q->count = 0;
	return ret;
}

static void zram_wb_queue_free(struct zram_wb_queue *q)
{
	unsigned int i;

	if (!q)
		return;

	WARN_ON_ONCE(q->count || q->plugged);
	for (i = 0; i < q->free_count; i++)
		zram_wb_free_batch(q->free_batches[i]);
	kfree(q);
}

static int zram_wb_queue_submit(struct zram *zram, struct zram_wb_queue *q,
				struct zram_wb_batch **batchp, bool sync)
{
	struct zram_backing *backing = zram->backing;
	struct zram_wb_batch *batch = *batchp, *next;
	struct zram_wb_io *io;
	unsigned int tail, records = batch->count;
	unsigned long block;
	void *dst;
	int ret;

	if (!batch->count)
		return 0;
	if (!q)
		return zram_wb_flush(zram, batch, sync);

	if (q->free_count) {
		next = q->free_batches[--q->free_count];
	} else {
		next = zram_wb_alloc_batch();
		if (!next) {
			ret = zram_wb_queue_drain(zram, q);
			if (ret) {
				zram_wb_finish(zram, batch, 0, false);
				return ret;
			}
			if (q->free_count) {
				next = q->free_batches[--q->free_count];
			} else {
				ret = zram_wb_flush(zram, batch, sync);
				if (!ret)
					q->flushed = true;
				return ret;
			}
		}
	}
	next->ppr = batch->ppr;

#ifdef CONFIG_PROCESS_RECLAIM
	if (batch->ppr) {
		if (zram_ppr_paused()) {
			q->free_batches[q->free_count++] = next;
			zram_wb_finish(zram, batch, 0, false);
			return -EBUSY;
		}
		records = zram_ppr_prune(zram, batch);
		if (!records) {
			q->free_batches[q->free_count++] = next;
			zram_wb_finish(zram, batch, 0, false);
			return 0;
		}
	}
#endif

	io = &q->ios[q->count];
	ret = zram_wb_reserve(zram, PAGE_SIZE / ZRAM_LOGICAL_BLOCK_SIZE,
			      &io->reservation);
	if (ret) {
		q->free_batches[q->free_count++] = next;
		zram_wb_finish(zram, batch, 0, false);
		return ret;
	}

	block = zram_backing_alloc(backing, batch->ppr);
	if (!block) {
		zram_wb_complete(zram, &io->reservation, false);
		q->free_batches[q->free_count++] = next;
		zram_wb_finish(zram, batch, 0, false);
		return -ENOSPC;
	}

	tail = PAGE_SIZE - batch->used;
	if (tail) {
		dst = kmap_atomic(batch->page);
		memset(dst + batch->used, 0, tail);
		if (tail >= sizeof(struct zram_wb_header))
			put_unaligned_le32(U32_MAX, dst + batch->used);
		kunmap_atomic(dst);
	}

	io->batch = batch;
	io->block = block;
	io->records = records;
	io->queue = q;
	bio_init(&io->bio);
	io->bio.bi_io_vec = &io->bvec;
	io->bio.bi_max_vecs = 1;
	io->bio.bi_bdev = backing->bdev;
	io->bio.bi_iter.bi_sector = (sector_t)block << SECTORS_PER_PAGE_SHIFT;
	io->bio.bi_end_io = zram_wb_async_endio;
	bio_set_op_attrs(&io->bio, REQ_OP_WRITE, q->sync ? REQ_SYNC : 0);
	if (bio_add_page(&io->bio, batch->page, PAGE_SIZE, 0) != PAGE_SIZE) {
		ret = -EIO;
		goto err_put;
	}
#ifdef CONFIG_PROCESS_RECLAIM
	if (batch->ppr && zram_ppr_paused()) {
		ret = -EBUSY;
		goto err_put;
	}
#endif

	if (!q->count) {
		atomic_set(&q->pending, 1);
		init_completion(&q->done);
		blk_start_plug(&q->plug);
		q->plugged = true;
	}
	*batchp = next;
	q->count++;
	atomic_inc(&q->pending);
	submit_bio(&io->bio);
	if (q->count == ZRAM_WB_INFLIGHT_MAX)
		return zram_wb_queue_drain(zram, q);
	return 0;

err_put:
	zram_wb_complete(zram, &io->reservation, false);
	zram_wb_finish(zram, batch, block, false);
	zram_backing_put(backing, block, batch->ppr);
	q->free_batches[q->free_count++] = next;
	return ret;
}

#if defined(CONFIG_ZRAM_LRU_WRITEBACK) || defined(CONFIG_PROCESS_RECLAIM)
static bool zram_wb_storage_ok(struct zram_backing *backing)
{
	struct block_device *bdev = backing->bdev;
	struct kstatfs stat;
	u64 min_blocks;

	if (bdev_read_only(bdev))
		return false;
	if (MAJOR(bdev->bd_dev) != LOOP_MAJOR)
		return true;
	if (!IS_REACHABLE(CONFIG_BLK_DEV_LOOP))
		return false;
	if (loop_backing_statfs(bdev, &stat) || stat.f_bsize <= 0 ||
	    stat.f_bavail > stat.f_bfree || (stat.f_flags & ST_RDONLY))
		return false;

	min_blocks = div64_u64(SZ_1G + (u64)stat.f_bsize - 1, stat.f_bsize);
	/* Require both 1 GiB and twice the filesystem's reserved blocks. */
	return stat.f_bavail >= min_blocks &&
	       stat.f_bavail / 2 >= stat.f_bfree - stat.f_bavail;
}

#endif

#ifdef CONFIG_PROCESS_RECLAIM
static int zram_ppr_stage(struct zram *zram,
			  const struct swap_reclaim_entry *entry,
			  struct zram_wb_batch *batch,
			  struct zram_wb_batch *raw_batch)
{
	unsigned long index = swp_offset(entry->entry);
	unsigned int pos = batch->count;
	int ret;

	if (index >= zram->disksize >> PAGE_SHIFT || !swap_reclaim_valid(entry))
		return 0;

	ret = zram_wb_stage(zram, index, ZRAM_WB_SELECT_ANY, batch, raw_batch);
	if (!ret) {
		if (raw_batch && raw_batch->count)
			raw_batch->entries[0].reclaim = entry;
		else if (batch->count != pos)
			batch->entries[pos].reclaim = entry;
	}
	return ret;
}

/* The pinned swap entries hold the open device until we return. */
static int zram_swap_writeback(struct block_device *bdev,
				const struct swap_reclaim_entry *entries,
				unsigned int nr)
{
	struct zram *zram = bdev->bd_disk->private_data;
	struct zram_wb_batch *batch, *raw_batch;
	struct zram_wb_queue *q;
	unsigned int i;
	int ret = 0, drain_ret;

	if (zram_ppr_paused())
		return -EBUSY;

	down_read(&zram->init_lock);
	if (!init_done(zram) || !zram->backing ||
	    !zram_wb_storage_ok(zram->backing))
		goto unlock;

	batch = zram_wb_alloc_batch();
	if (!batch) {
		ret = -ENOMEM;
		goto unlock;
	}
	batch->ppr = true;
	raw_batch = zram_wb_alloc_batch();
	if (raw_batch)
		raw_batch->ppr = true;
	q = zram_wb_queue_alloc(true);

	for (i = 0; i < nr; i++) {
		ret = zram_ppr_stage(zram, &entries[i], batch, raw_batch);
		if (!ret && raw_batch && raw_batch->count) {
			ret = zram_wb_queue_submit(zram, q, &raw_batch, true);
		} else if (ret == -EAGAIN) {
			ret = zram_wb_queue_submit(zram, q, &batch, true);
			if (!ret)
				ret = zram_ppr_stage(zram, &entries[i], batch,
						     raw_batch);
		}
		if (!ret && (batch->count == ZRAM_WB_MAX_OBJECTS ||
			     batch->used == PAGE_SIZE))
			ret = zram_wb_queue_submit(zram, q, &batch, true);
		if (ret)
			break;
	}
	if (!ret)
		ret = zram_wb_queue_submit(zram, q, &batch, true);
	drain_ret = zram_wb_queue_drain(zram, q);
	if (!ret)
		ret = drain_ret;
	zram_wb_queue_free(q);
	if (raw_batch) {
		zram_wb_finish(zram, raw_batch, 0, false);
		zram_wb_free_batch(raw_batch);
	}
	zram_wb_finish(zram, batch, 0, false);
	zram_wb_free_batch(batch);
unlock:
	up_read(&zram->init_lock);
	return ret;
}

/*
 * Samsung PPR prefetch restores a backing allocation to zsmalloc without
 * faulting pages into the target mm. Here the packing unit is one block.
 * Pin both the device metadata and block before dropping the slot lock.
 */
struct zram_prefetch {
	struct work_struct work;
	struct zram *zram;
	unsigned long block;
	u32 index;
	bool raw;
};

static bool zram_restore_record(struct zram_prefetch *req, u32 index,
				unsigned int location, const void *src,
				unsigned int size)
{
	struct zram *zram = req->zram;
	struct zram_meta *meta = zram->meta;
	unsigned long handle, pages, limit;
	void *dst;

	if (index >= zram->disksize >> PAGE_SHIFT)
		return false;

	/* Never reclaim to satisfy a speculative read. */
	handle = zs_malloc(meta->mem_pool, size,
			   GFP_NOWAIT | __GFP_HIGHMEM | __GFP_MOVABLE | __GFP_NOWARN);
	if (!handle)
		return false;

	pages = zs_get_total_pages(meta->mem_pool);
	update_used_max(zram, pages);
	limit = READ_ONCE(zram->limit_pages);
	if (limit && pages > limit)
		goto discard;

	dst = zs_map_object(meta->mem_pool, handle, ZS_MM_WO);
	memcpy(dst, src, size);
	zs_unmap_object(meta->mem_pool, handle);

	/* A fault, free or rewrite may have overtaken this read. The block
	 * cannot be reused while the request owns its reference.
	 */
	zram_slot_lock(meta, index);
	if (!zram_test_flag(meta, index, ZRAM_WB) ||
	    !zram_test_flag(meta, index, ZRAM_WB_PPR) ||
	    zram_test_flag(meta, index, ZRAM_WB_EXPIRE) ||
	    zram_get_element(meta, index) != req->block ||
	    zram_get_obj_size(meta, index) != location) {
		zram_slot_unlock(meta, index);
		goto discard;
	}
	zram_free_page(zram, index);
	zram_set_handle(meta, index, handle);
	zram_set_obj_size(meta, index, size);
	zram_lru_add(meta, index);
	atomic64_add(size, &zram->stats.compr_data_size);
	atomic64_inc(&zram->stats.pages_stored);
	zram_slot_unlock(meta, index);
	return true;

discard:
	zs_free(meta->mem_pool, handle);
	return false;
}

static unsigned int zram_restore_block(struct zram_prefetch *req, const void *src)
{
	struct zram_wb_header header;
	unsigned int offset = 0, restored = 0;
	unsigned int i;

	if (req->raw)
		return zram_restore_record(req, req->index, 0, src, PAGE_SIZE);

	for (i = 0; i < ZRAM_WB_MAX_OBJECTS; i++) {
		unsigned int index, size, location;

		if (offset > PAGE_SIZE - sizeof(header))
			break;
		memcpy(&header, src + offset, sizeof(header));
		index = le32_to_cpu(header.index);
		size = le32_to_cpu(header.size);
		if (index == U32_MAX || !size ||
		    size > PAGE_SIZE - offset - sizeof(header))
			break;

		location = (offset << ZRAM_LOGICAL_BLOCK_SHIFT) | size;
		offset += sizeof(header);
		if (zram_restore_record(req, index, location, src + offset, size))
			restored++;
		offset += size;
	}
	return restored;
}

static void zram_prefetch_work(struct work_struct *work)
{
	struct zram_prefetch *req = container_of(work, struct zram_prefetch, work);
	struct zram *zram = req->zram;
	struct zram_backing *backing = zram->backing;
	unsigned int restored = 0;
	unsigned long flags;
	struct bio_vec bvec;
	struct bio bio;
	struct page *page;

	page = alloc_page(GFP_NOWAIT | __GFP_NOWARN);
	if (!page)
		goto out;

	bio_init(&bio);
	bio.bi_io_vec = &bvec;
	bio.bi_max_vecs = 1;
	bio.bi_bdev = backing->bdev;
	bio.bi_iter.bi_sector = (sector_t)req->block << SECTORS_PER_PAGE_SHIFT;
	bio_set_op_attrs(&bio, REQ_OP_READ, 0);
	if (bio_add_page(&bio, page, PAGE_SIZE, 0) == PAGE_SIZE) {
		spin_lock_irqsave(&backing->lock, flags);
		backing->stats.reads++;
		backing->stats.ppr_reads++;
		spin_unlock_irqrestore(&backing->lock, flags);
		if (!submit_bio_wait(&bio))
			restored = zram_restore_block(req, page_address(page));
	}
	__free_page(page);
out:
	spin_lock_irqsave(&backing->lock, flags);
	backing->stats.objreads += restored;
	__clear_bit(req->block, backing->prefetching);
	zram_backing_put_locked(backing, req->block, true);
	spin_unlock_irqrestore(&backing->lock, flags);
	kfree(req);
	zram_meta_put(zram);
}

/* Called with the target PTE and swap map locked. No I/O or waiting here. */
static void zram_swap_prefetch(struct block_device *bdev, unsigned long index)
{
	struct zram *zram = bdev->bd_disk->private_data;
	struct zram_prefetch *req;
	struct zram_backing *backing;
	struct zram_meta *meta;
	unsigned long flags, block;

	if (!zram_meta_get(zram))
		return;

	meta = zram->meta;
	backing = zram->backing;
	if (!backing || index >= zram->disksize >> PAGE_SHIFT ||
	    !bit_spin_trylock(ZRAM_ACCESS, &meta->table[index].flags))
		goto put;

	if (!zram_test_flag(meta, index, ZRAM_WB) ||
	    !zram_test_flag(meta, index, ZRAM_WB_PPR) ||
	    zram_test_flag(meta, index, ZRAM_WB_EXPIRE))
		goto unlock;

	block = zram_get_element(meta, index);
	req = kmalloc(sizeof(*req), GFP_NOWAIT | __GFP_NOWARN);
	if (!req)
		goto unlock;

	spin_lock_irqsave(&backing->lock, flags);
	if (__test_and_set_bit(block, backing->prefetching)) {
		spin_unlock_irqrestore(&backing->lock, flags);
		kfree(req);
		goto unlock;
	}
	backing->refs[block]++;
	spin_unlock_irqrestore(&backing->lock, flags);

	req->zram = zram;
	req->index = index;
	req->block = block;
	req->raw = !zram_get_obj_size(meta, index);
	zram_slot_unlock(meta, index);
	INIT_WORK(&req->work, zram_prefetch_work);
	queue_work(backing->prefetch_wq, &req->work);
	return;
unlock:
	zram_slot_unlock(meta, index);
put:
	zram_meta_put(zram);
}

/* smaps calls us under both the PTE and swap-map locks. */
static bool zram_swap_slot_backed(struct block_device *bdev,
				  unsigned long index)
{
	struct zram *zram = bdev->bd_disk->private_data;
	struct zram_meta *meta;
	bool backed = false;

	if (!zram || !zram_meta_get(zram))
		return false;

	meta = zram->meta;
	if (index < zram->disksize >> PAGE_SHIFT) {
		zram_slot_lock(meta, index);
		backed = zram_test_flag(meta, index, ZRAM_WB);
		zram_slot_unlock(meta, index);
	}
	zram_meta_put(zram);
	return backed;
}
#endif

#ifdef CONFIG_ZRAM_LRU_WRITEBACK
#define ZRAM_LRU_INTERVAL		(10 * HZ)
#define ZRAM_LRU_COMPACT_INTERVAL	(60 * HZ)
#define ZRAM_LRU_COMPACT_MIN_WASTE	4096UL /* 16 MiB */
#define ZRAM_LRU_MIN_FREE		16

static unsigned int zram_balance_ratio = 25;
module_param(zram_balance_ratio, uint, 0644);
MODULE_PARM_DESC(zram_balance_ratio, "Target percentage of cold backed objects (0 disables background writeback)");

static unsigned long zram_lru_min_pages(struct zram *zram)
{
	return min_t(u64, zram->disksize / 4, SZ_1G) >> PAGE_SHIFT;
}

static bool zram_lru_paused(void)
{
	return kthread_should_stop() || freezing(current) ||
	       am_app_launch_active();
}

static bool zram_lru_freeze_or_stop(void)
{
	return kthread_should_stop() || freezing(current);
}

static bool zram_lru_allowed(struct zram_backing *backing, bool start)
{
	struct zram *zram = backing->zram;
	struct zram_wb_quota *quota = &zram->wb_quota;
	unsigned int target = min(READ_ONCE(zram_balance_ratio), 100U);
	unsigned long flags;
	u64 stored, objects, expired, ppr, free;
	bool budget;

	if (!target || zram_lru_paused())
		return false;

	stored = atomic64_read(&zram->stats.pages_stored);
	if (!stored || stored < zram_lru_min_pages(zram))
		return false;

	spin_lock_irqsave(&quota->lock, flags);
	budget = !quota->enabled || quota->remaining > quota->in_flight;
	spin_unlock_irqrestore(&quota->lock, flags);
	if (!budget)
		return false;

	spin_lock_irqsave(&backing->lock, flags);
	objects = backing->stats.objcnt;
	expired = backing->stats.expire - backing->stats.ppr_expire;
	ppr = backing->stats.ppr_objcnt;
	free = backing->nr_pages - 1 - backing->stats.count;
	spin_unlock_irqrestore(&backing->lock, flags);
	if (objects >= (u64)backing->nr_pages * 4 ||
	    free < (start ? ZRAM_LRU_MIN_FREE : 1))
		return false;

	/* The donor discounts objects already requested from backing. */
	if (start)
		target -= max(1U, target / 10);
	else
		target += max(1U, target / 10);
	return div64_u64((objects - ppr - expired) * 100, stored) <= target;
}

/*
 * A successful pick returns with the oldest slot locked. The reverse
 * acquisition is a trylock: a busy slot is rotated without waiting.
 */
static int zram_lru_pick_list(struct zram_meta *meta,
			      struct list_head *head, u32 *index)
{
	struct list_head *entry;

	if (list_empty(head))
		return -ENOENT;
	entry = head->next;
	*index = entry - meta->lru_slots;
	if (bit_spin_trylock(ZRAM_ACCESS, &meta->table[*index].flags))
		return 0;
	list_move_tail(entry, head);
	return -EAGAIN;
}

static int zram_lru_pick(struct zram_meta *meta, u32 *index,
			 bool *from_huge)
{
	unsigned long flags;
	int ret = -ENOENT;

	spin_lock_irqsave(&meta->lru_lock, flags);
	if (*from_huge)
		ret = zram_lru_pick_list(meta, &meta->huge_lru, index);
	if (ret == -ENOENT) {
		*from_huge = false;
		ret = zram_lru_pick_list(meta, &meta->lru, index);
	}
	spin_unlock_irqrestore(&meta->lru_lock, flags);
	return ret;
}

static void zram_lru_maybe_compact(struct zram *zram,
				   struct zram_backing *backing)
{
	struct zram_meta *meta = zram->meta;
	u64 compr_bytes;
	unsigned long total_pages, compr_pages, waste_pages;

	if (zram_lru_paused())
		return;
	if (time_before(jiffies,
			backing->last_compact + ZRAM_LRU_COMPACT_INTERVAL))
		return;

	total_pages = zs_get_total_pages(meta->mem_pool);
	compr_bytes = max_t(s64, 0, atomic64_read(&zram->stats.compr_data_size));
	compr_pages = DIV_ROUND_UP_ULL(compr_bytes, PAGE_SIZE);
	if (total_pages <= compr_pages)
		return;

	waste_pages = total_pages - compr_pages;
	/* Require >= 16 MiB and >= 25% of total pool pages as overhead. */
	if (waste_pages < ZRAM_LRU_COMPACT_MIN_WASTE ||
	    waste_pages * 4 < total_pages)
		return;

	backing->last_compact = jiffies;
	zs_compact(meta->mem_pool);
}

static void zram_lru_run(struct zram_backing *backing)
{
	struct zram *zram = backing->zram;
	struct zram_wb_batch *batch, *raw_batch;
	struct zram_wb_queue *q;
	struct zram_meta *meta;
	unsigned long huge_scans, scans;
	bool flushed = false;
	int ret = 0;

	/*
	 * Reset stops the worker under the write side of init_lock.
	 * Never wait for the lock or enter the refrigerator while holding it.
	 */
	if (!down_read_trylock(&zram->init_lock))
		return;
	if (!init_done(zram) || zram->backing != backing)
		goto unlock;

	meta = zram->meta;
	huge_scans = READ_ONCE(meta->huge_lru_count);
	scans = min_t(unsigned long, huge_scans + READ_ONCE(meta->lru_count),
		      CONFIG_ZRAM_LRU_WRITEBACK_LIMIT);
	huge_scans = min(huge_scans, scans);
	if (!scans || !zram_lru_allowed(backing, true) ||
	    !zram_wb_storage_ok(backing))
		goto unlock;

	batch = zram_wb_alloc_batch();
	if (!batch)
		goto unlock;
	raw_batch = zram_wb_alloc_batch();
	q = zram_wb_queue_alloc(false);

	while (scans-- && zram_lru_allowed(backing, false)) {
		u32 index;
		bool from_huge = huge_scans > 0;
		int pick = zram_lru_pick(meta, &index, &from_huge);

		if (from_huge)
			huge_scans--;
		if (pick == -ENOENT)
			break;
		if (pick) {
			cond_resched();
			continue;
		}

		ret = zram_wb_stage_locked(zram, index, ZRAM_WB_SELECT_ANY,
					   batch, raw_batch);
		if (ret != -EAGAIN)
			zram_lru_touch(meta, index);
		zram_slot_unlock(meta, index);

		if (!ret && raw_batch && raw_batch->count) {
			if (!zram_lru_allowed(backing, false))
				break;
			ret = zram_wb_queue_submit(zram, q, &raw_batch, false);
			if (!ret && !q)
				flushed = true;
		} else if (ret == -EAGAIN || batch->count == ZRAM_WB_MAX_OBJECTS ||
			   batch->used == PAGE_SIZE) {
			if (!zram_lru_allowed(backing, false))
				break;
			ret = zram_wb_queue_submit(zram, q, &batch, false);
			if (!ret && !q)
				flushed = true;
		}
		if (ret)
			break;
		cond_resched();
	}

	if (!ret && batch->count && zram_lru_allowed(backing, false)) {
		if (!zram_wb_queue_submit(zram, q, &batch, false) && !q)
			flushed = true;
	}
	zram_wb_queue_drain(zram, q);
	if (q && q->flushed)
		flushed = true;
	zram_wb_queue_free(q);
	if (raw_batch) {
		zram_wb_finish(zram, raw_batch, 0, false);
		zram_wb_free_batch(raw_batch);
	}
	zram_wb_finish(zram, batch, 0, false);
	zram_wb_free_batch(batch);
	if (flushed)
		zram_lru_maybe_compact(zram, backing);
unlock:
	up_read(&zram->init_lock);
}

static void zram_lru_kick(struct zram_backing *backing)
{
	if (backing && !am_app_launch_active() &&
	    !atomic_xchg(&backing->lru_pending, 1))
		wake_up(&backing->lru_wait);
}

static int zram_lru_launch_notify(struct notifier_block *nb,
				 unsigned long launching, void *data)
{
	struct zram_backing *backing = container_of(nb, struct zram_backing,
						   launch_nb);

	if (!launching)
		zram_lru_kick(backing);
	return NOTIFY_OK;
}

static int zram_lru_thread(void *data)
{
	struct zram_backing *backing = data;
	unsigned long next, now;
	long delay = 0;

	set_freezable();
	while (!kthread_freezable_should_stop(NULL)) {
		if (delay > 0) {
			delay = wait_event_interruptible_timeout(
				backing->lru_wait, zram_lru_freeze_or_stop(),
				delay);
			continue;
		}
		wait_event_interruptible(backing->lru_wait,
				zram_lru_freeze_or_stop() ||
				atomic_read(&backing->lru_pending));
		if (zram_lru_freeze_or_stop())
			continue;

		atomic_xchg(&backing->lru_pending, 0);
		next = jiffies + ZRAM_LRU_INTERVAL;
		zram_lru_run(backing);
		now = jiffies;
		if (time_before(now, next))
			delay = next - now;
	}
	return 0;
}

static int zram_lru_start(struct zram *zram, struct zram_backing *backing)
{
	struct sched_param param = { .sched_priority = 0 };
	struct task_struct *task;
	int ret;

	backing->zram = zram;
	init_waitqueue_head(&backing->lru_wait);
	atomic_set(&backing->lru_pending, 0);
	backing->last_compact = jiffies - ZRAM_LRU_COMPACT_INTERVAL;
	task = kthread_create(zram_lru_thread, backing, "%s_wbd",
			      zram->disk->disk_name);
	if (IS_ERR(task))
		return PTR_ERR(task);

	ret = sched_setscheduler_nocheck(task, SCHED_IDLE, &param);
	if (ret)
		goto stop;
	backing->launch_nb.notifier_call = zram_lru_launch_notify;
	ret = am_app_launch_notifier_register(&backing->launch_nb);
	if (ret)
		goto stop;

	backing->lru_task = task;
	wake_up_process(task);
	return 0;
stop:
	kthread_stop(task);
	return ret;
}

static void zram_lru_stop(struct zram_backing *backing)
{
	if (!backing->lru_task)
		return;

	am_app_launch_notifier_unregister(&backing->launch_nb);
	kthread_stop(backing->lru_task);
	backing->lru_task = NULL;
}
#endif

static ssize_t writeback_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	struct zram *zram = dev_to_zram(dev);
	enum zram_writeback_mode mode;
	struct zram_wb_batch *batch, *raw_batch;
	struct zram_wb_queue *q;
	unsigned long index, nr_pages;
	ssize_t ret, drain_ret;

	if (sysfs_streq(buf, "idle"))
		mode = ZRAM_WB_SELECT_IDLE;
	else if (sysfs_streq(buf, "huge"))
		mode = ZRAM_WB_SELECT_HUGE;
	else if (sysfs_streq(buf, "huge_idle"))
		mode = ZRAM_WB_SELECT_HUGE | ZRAM_WB_SELECT_IDLE;
	else
		return -EINVAL;

	down_read(&zram->init_lock);
	if (!init_done(zram) || !zram->backing) {
		ret = -ENODEV;
		goto out;
	}
	ret = -ENOMEM;
	batch = zram_wb_alloc_batch();
	if (!batch)
		goto out;
	raw_batch = (mode & ZRAM_WB_SELECT_HUGE) ? NULL : zram_wb_alloc_batch();
	q = zram_wb_queue_alloc(true);
	nr_pages = zram->disksize >> PAGE_SHIFT;
	ret = 0;
	for (index = 0; index < nr_pages; index++) {
		ret = zram_wb_stage(zram, index, mode, batch, raw_batch);
		if (!ret && raw_batch && raw_batch->count) {
			ret = zram_wb_queue_submit(zram, q, &raw_batch, true);
		} else if (ret == -EAGAIN) {
			ret = zram_wb_queue_submit(zram, q, &batch, true);
			if (!ret)
				ret = zram_wb_stage(zram, index, mode, batch,
						    raw_batch);
		}
		if (ret)
			break;
		if (batch->count == ZRAM_WB_MAX_OBJECTS ||
		    batch->used == PAGE_SIZE) {
			ret = zram_wb_queue_submit(zram, q, &batch, true);
			if (ret)
				break;
		}
		cond_resched();
	}
	if (!ret && batch->count)
		ret = zram_wb_queue_submit(zram, q, &batch, true);
	drain_ret = zram_wb_queue_drain(zram, q);
	if (!ret)
		ret = drain_ret;
	zram_wb_queue_free(q);
	if (raw_batch) {
		zram_wb_finish(zram, raw_batch, 0, false);
		zram_wb_free_batch(raw_batch);
	}
	zram_wb_finish(zram, batch, 0, false);
	if (!ret)
		ret = len;
	zram_wb_free_batch(batch);
out:
	up_read(&zram->init_lock);
	return ret;
}
static DEVICE_ATTR_WO(writeback);
#endif

static int zram_bvec_read(struct zram *zram, struct bio_vec *bvec,
			  u32 index, int offset)
{
	int ret;
	struct page *page;
	unsigned char *user_mem, *uncmem = NULL;
	struct zram_meta *meta = zram->meta;
	page = bvec->bv_page;

	if (!is_partial_io(bvec)) {
		user_mem = kmap_atomic(page);
		ret = zram_decompress_page(zram, user_mem, index);
		kunmap_atomic(user_mem);
		if (!ret)
			flush_dcache_page(page);
		return ret;
	}

	zram_slot_lock(meta, index);
	if (!zram_get_handle(meta, index)) {
		unsigned long element = zram_get_element(meta, index);

		zram_slot_accessed(meta, index);
		zram_slot_unlock(meta, index);
		handle_inline_page(bvec, element, offset);
		return 0;
	}
	zram_slot_unlock(meta, index);

	/* Use  a temporary buffer to decompress the page */
	uncmem = kmalloc(PAGE_SIZE, GFP_NOIO);
	user_mem = kmap_atomic(page);

	if (!uncmem) {
		pr_err("Unable to allocate temp memory\n");
		ret = -ENOMEM;
		goto out_cleanup;
	}

	ret = zram_decompress_page(zram, uncmem, index);
	/* Should NEVER happen. Return bio error if it does. */
	if (unlikely(ret))
		goto out_cleanup;

	memcpy(user_mem + bvec->bv_offset, uncmem + offset, bvec->bv_len);

	flush_dcache_page(page);
	ret = 0;
out_cleanup:
	kunmap_atomic(user_mem);
	kfree(uncmem);
	return ret;
}

static int zram_bvec_write(struct zram *zram, struct bio_vec *bvec, u32 index,
			   int offset)
{
	int ret = 0;
	unsigned int clen;
	unsigned int alloc_size = 0;
	unsigned long handle = 0;
	unsigned long element;
	struct page *page;
	unsigned char *user_mem, *cmem, *src, *uncmem = NULL;
	struct zram_meta *meta = zram->meta;
	struct zcomp_strm *zstrm = NULL;
	unsigned long alloced_pages;

	page = bvec->bv_page;
	if (is_partial_io(bvec)) {
		/*
		 * This is a partial IO. We need to read the full page
		 * before to write the changes.
		 */
		uncmem = kmalloc(PAGE_SIZE, GFP_NOIO);
		if (!uncmem) {
			ret = -ENOMEM;
			goto out;
		}
		ret = zram_decompress_page(zram, uncmem, index);
		if (ret)
			goto out;
	}

compress_again:
	user_mem = kmap_atomic(page);
	if (is_partial_io(bvec)) {
		memcpy(uncmem + offset, user_mem + bvec->bv_offset,
		       bvec->bv_len);
		kunmap_atomic(user_mem);
		user_mem = NULL;
	} else {
		uncmem = user_mem;
	}

	if (page_same_filled(uncmem, &element)) {
		if (user_mem)
			kunmap_atomic(user_mem);
		zram_slot_lock(meta, index);
		zram_free_page(zram, index);
		zram_set_element(meta, index, element);
		zram_set_flag(meta, index, ZRAM_SAME);
		atomic64_inc(&zram->stats.same_pages);
		if (element)
			atomic64_inc(&zram->stats.pages_stored);
		else
			atomic64_inc(&zram->stats.zero_pages);
		zram_slot_unlock(meta, index);
		goto out;
	}

	zstrm = zcomp_stream_get(zram->comp);
	ret = zcomp_compress(zstrm, uncmem, &clen);
	if (!is_partial_io(bvec)) {
		kunmap_atomic(user_mem);
		user_mem = NULL;
		uncmem = NULL;
	}

	if (unlikely(ret)) {
		pr_err("Compression failed! err=%d\n", ret);
		goto out;
	}

	src = zstrm->buffer;
	if (unlikely(clen >= meta->huge_class_size)) {
		clen = PAGE_SIZE;
		if (is_partial_io(bvec))
			src = uncmem;
	}

	if (handle && clen > alloc_size) {
		ret = -EIO;
		goto out;
	}

	/*
	 * handle allocation has 2 paths:
	 * a) fast path is executed with preemption disabled (for
	 *  per-cpu streams) and has __GFP_DIRECT_RECLAIM bit clear,
	 *  since we can't sleep;
	 * b) slow path enables preemption and attempts to allocate
	 *  the page with __GFP_DIRECT_RECLAIM bit set. we have to
	 *  put per-cpu compression stream and, thus, to re-do
	 *  the compression once handle is allocated.
	 *
	 * if we have a 'non-null' handle here then we are coming
	 * from the slow path and handle has already been allocated.
	 */
	if (!handle)
		handle = zs_malloc(meta->mem_pool, clen,
				__GFP_KSWAPD_RECLAIM |
				__GFP_NOWARN |
				__GFP_HIGHMEM |
				__GFP_MOVABLE);
	if (!handle) {
		zcomp_stream_put(zram->comp);
		zstrm = NULL;

		atomic64_inc(&zram->stats.writestall);

		alloc_size = clen;
		handle = zs_malloc(meta->mem_pool, alloc_size,
				GFP_NOIO | __GFP_HIGHMEM |
				__GFP_MOVABLE);
		if (handle)
			goto compress_again;

		pr_err("Error allocating memory for compressed page: %u, size=%u\n",
			index, clen);
		ret = -ENOMEM;
		goto out;
	}

	alloced_pages = zs_get_total_pages(meta->mem_pool);
	update_used_max(zram, alloced_pages);

	if (zram->limit_pages && alloced_pages > zram->limit_pages) {
		ret = -ENOMEM;
		goto out;
	}

	cmem = zs_map_object(meta->mem_pool, handle, ZS_MM_WO);

	if ((clen == PAGE_SIZE) && !is_partial_io(bvec)) {
		src = kmap_atomic(page);
		memcpy(cmem, src, PAGE_SIZE);
		kunmap_atomic(src);
	} else {
		memcpy(cmem, src, clen);
	}

	zcomp_stream_put(zram->comp);
	zstrm = NULL;
	zs_unmap_object(meta->mem_pool, handle);

	/*
	 * Free memory associated with this sector
	 * before overwriting unused sectors.
	 */
	zram_slot_lock(meta, index);
	zram_free_page(zram, index);

	zram_set_handle(meta, index, handle);
	zram_set_obj_size(meta, index, clen);
	zram_lru_add(meta, index);
	atomic64_add(clen, &zram->stats.compr_data_size);
	atomic64_inc(&zram->stats.pages_stored);
	zram_slot_unlock(meta, index);
#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	if (zram->backing && atomic64_read(&zram->stats.pages_stored) >=
	    zram_lru_min_pages(zram))
		zram_lru_kick(zram->backing);
#endif
	handle = 0;
out:
	if (zstrm)
		zcomp_stream_put(zram->comp);
	if (handle)
		zs_free(meta->mem_pool, handle);
	if (is_partial_io(bvec))
		kfree(uncmem);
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
	struct zram_meta *meta = zram->meta;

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
		zram_slot_lock(meta, index);
		zram_free_page(zram, index);
		zram_slot_unlock(meta, index);
		atomic64_inc(&zram->stats.notify_free);
		index++;
		n -= PAGE_SIZE;
	}
}

static unsigned long zram_start_io_acct(struct zram *zram, int op,
					unsigned int sectors)
{
	unsigned long start_time = jiffies;

	generic_start_io_acct(op, sectors, &zram->disk->part0);
	if (op == REQ_OP_READ)
		atomic64_inc(&zram->stats.num_reads);
	else
		atomic64_inc(&zram->stats.num_writes);
	return start_time;
}

static void zram_end_io_acct(struct zram *zram, int op,
			     unsigned long start_time, int err)
{
	generic_end_io_acct(op, &zram->disk->part0, start_time);
	if (unlikely(err)) {
		if (op == REQ_OP_READ)
			atomic64_inc(&zram->stats.failed_reads);
		else
			atomic64_inc(&zram->stats.failed_writes);
	}
}

static int zram_bvec_rw(struct zram *zram, struct bio_vec *bvec, u32 index,
			int offset, bool is_write)
{
	int rw_acct = is_write ? REQ_OP_WRITE : REQ_OP_READ;
	unsigned long start_time = zram_start_io_acct(zram, rw_acct,
					bvec->bv_len >> SECTOR_SHIFT);
	int ret;

	if (!is_write)
		ret = zram_bvec_read(zram, bvec, index, offset);
	else
		ret = zram_bvec_write(zram, bvec, index, offset);

	zram_end_io_acct(zram, rw_acct, start_time, ret);
	return ret;
}

#ifdef CONFIG_ZRAM_WRITEBACK
/* Copy one logical page between a fragmented bio and a private buffer. */
static void zram_copy_bio_page(struct bio *bio, struct bvec_iter iter,
			       struct page *page, bool to_bio)
{
	char *linear = kmap_atomic(page);
	char *pos = linear;

	iter.bi_size = PAGE_SIZE;
	while (iter.bi_size) {
		struct bio_vec bvec = bio_iter_iovec(bio, iter);
		char *buf = kmap_atomic(bvec.bv_page);

		if (to_bio)
			memcpy(buf + bvec.bv_offset, pos, bvec.bv_len);
		else
			memcpy(pos, buf + bvec.bv_offset, bvec.bv_len);
		kunmap_atomic(buf);
		if (to_bio)
			flush_dcache_page(bvec.bv_page);
		pos += bvec.bv_len;
		bio_advance_iter(bio, &iter, bvec.bv_len);
	}
	kunmap_atomic(linear);
}

static void zram_backing_read_done(struct zram_read_io *io, int err)
{
	struct zram *zram = io->zram;
	struct bio *parent = io->parent;

	if (err)
		cmpxchg(&parent->bi_error, 0, err);
	if (io->src)
		__free_page(io->src);
	if (io->fragmented)
		__free_page(io->dst);
	zram_backing_put(zram->backing, io->block, io->ppr);
	zram_end_io_acct(zram, REQ_OP_READ, io->start_time, err);
	bio_put(&io->bio);
	zram_meta_put(zram);
	bio_endio(parent);
}

static int zram_unpack_object(struct zram_read_io *io)
{
	struct zram_wb_header header;
	struct zcomp_strm *stream;
	int ret = -EIO;
	void *src, *dst;

	if (io->offset > PAGE_SIZE - sizeof(header) ||
	    !io->size || io->size > PAGE_SIZE - sizeof(header) - io->offset)
		return -EIO;

	src = kmap_atomic(io->src);
	memcpy(&header, src + io->offset, sizeof(header));
	if (le32_to_cpu(header.index) == io->index &&
	    le32_to_cpu(header.size) == io->size) {
		const void *payload = src + io->offset + sizeof(header);

		dst = kmap_atomic(io->dst);
		stream = zcomp_stream_get(io->zram->comp);
		ret = zcomp_decompress(stream, payload, io->size, dst);
		zcomp_stream_put(io->zram->comp);
		kunmap_atomic(dst);
	}
	kunmap_atomic(src);
	if (ret)
		return -EIO;

	if (io->fragmented)
		zram_copy_bio_page(io->parent, io->iter, io->dst, true);
	else
		flush_dcache_page(io->dst);
	return 0;
}

static void zram_packed_read_work(struct work_struct *work)
{
	struct zram_read_io *io = container_of(work, struct zram_read_io, work);
	int ret = zram_unpack_object(io);

	zram_backing_read_done(io, ret);
}

static void zram_backing_read_endio(struct bio *bio)
{
	struct zram_read_io *io = container_of(bio, struct zram_read_io, bio);
	struct zram_backing *backing = io->zram->backing;

	if (!bio->bi_error && io->src) {
		/* Use per-CPU compressor streams in process context. */
		queue_work(backing->read_wq, &io->work);
		return;
	}
	zram_backing_read_done(io, bio->bi_error);
}

static int zram_submit_backing_read(struct zram *zram, struct bio *parent,
		struct bvec_iter iter, unsigned long block, unsigned long start,
		unsigned int location, struct page **bounce, bool ppr)
{
	struct zram_backing *backing = zram->backing;
	struct page *src = NULL;
	struct zram_read_io *io;
	struct bio *bio;
	int ret = -ENOMEM;

	if (location) {
		src = alloc_page(GFP_NOIO);
		if (!src)
			goto put_block;
	}
	bio = bio_alloc_bioset(GFP_NOIO, 0, backing->bio_set);
	if (!bio)
		goto free_src;

	io = container_of(bio, struct zram_read_io, bio);
	io->zram = zram;
	io->parent = parent;
	io->block = block;
	io->start_time = start;
	io->src = src;
	io->fragmented = false;
	io->ppr = ppr;

	if (src) {
		bio->bi_io_vec = &io->vec;
		bio->bi_max_vecs = 1;
		if (bio_add_page(bio, src, PAGE_SIZE, 0) != PAGE_SIZE) {
			ret = -EIO;
			goto put_bio;
		}
		io->iter = iter;
		io->index = iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
		io->offset = location >> ZRAM_LOGICAL_BLOCK_SHIFT;
		io->size = location & (ZRAM_LOGICAL_BLOCK_SIZE - 1);
		io->fragmented = *bounce != NULL;
		io->dst = *bounce;
		if (!io->fragmented)
			io->dst = bio_iter_iovec(parent, iter).bv_page;
		*bounce = NULL; /* The packed read now owns the bounce page. */
		INIT_WORK(&io->work, zram_packed_read_work);
	} else {
		/* The parent holds its destination pages and vectors. */
		bio_set_flag(bio, BIO_CLONED);
		bio->bi_io_vec = parent->bi_io_vec;
		bio->bi_iter = iter;
		bio->bi_iter.bi_size = PAGE_SIZE;
	}

	bio->bi_iter.bi_sector = (sector_t)block << SECTORS_PER_PAGE_SHIFT;
	bio->bi_bdev = backing->bdev;
	bio->bi_end_io = zram_backing_read_endio;
	bio_set_op_attrs(bio, REQ_OP_READ, parent->bi_opf & REQ_SYNC);
	bio_inc_remaining(parent);
	/* Retain metadata and the parent until I/O and unpacking finish. */
	atomic_inc(&zram->refcount);
	zram_backing_submit_read(backing);
	submit_bio(bio);
	return 0;

put_bio:
	bio_put(bio);
free_src:
	if (src)
		__free_page(src);
put_block:
	zram_backing_put(backing, block, ppr);
	return ret;
}

static int zram_read_backed_page(struct zram *zram, struct bio *bio,
		struct bvec_iter iter, struct page *page, struct page **bounce)
{
	struct zram_meta *meta = zram->meta;
	unsigned long start = zram_start_io_acct(zram, REQ_OP_READ,
					       SECTORS_PER_PAGE);
	u32 index = iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
	char *mem;
	int ret;

	zram_slot_lock(meta, index);
	zram_slot_accessed(meta, index);
	if (zram_test_flag(meta, index, ZRAM_WB)) {
		unsigned long block = zram_get_element(meta, index);
		unsigned int location = zram_get_obj_size(meta, index);
		bool expired = zram_test_flag(meta, index, ZRAM_WB_EXPIRE);
		bool ppr = zram_test_flag(meta, index, ZRAM_WB_PPR);

		zram_set_flag(meta, index, ZRAM_WB_EXPIRE);
		zram_backing_read_ref(zram->backing, block, !expired, ppr);
		zram_slot_unlock(meta, index);
		ret = zram_submit_backing_read(zram, bio, iter, block, start,
					       location, bounce, ppr);
		if (!ret)
			return 1; /* Endio owns the accounting and destination. */
	} else {
		mem = kmap_atomic(page);
		ret = zram_decompress_page_locked(zram, mem, index);
		kunmap_atomic(mem);
		zram_slot_unlock(meta, index);
		flush_dcache_page(page);
	}
	zram_end_io_acct(zram, REQ_OP_READ, start, ret);
	return ret;
}

static void zram_backed_make_request(struct zram *zram, struct bio *bio)
{
	struct bvec_iter iter = bio->bi_iter;
	bool write = bio_op(bio) == REQ_OP_WRITE;
	int ret = 0;

	if (!write && bio_op(bio) != REQ_OP_READ) {
		bio_io_error(bio);
		return;
	}

	/*
	 * With a backing device, physical and logical page sizes are equal.
	 * Assemble fragmented writes so they never need a read-modify-write
	 * from backing storage while inside generic_make_request().
	 */
	while (iter.bi_size) {
		struct bio_vec bvec = bio_iter_iovec(bio, iter);
		struct page *bounce = NULL;
		u32 index = iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;

		if (bvec.bv_len != PAGE_SIZE || bvec.bv_offset) {
			bounce = alloc_page(GFP_NOIO);
			if (!bounce) {
				int op = write ? REQ_OP_WRITE : REQ_OP_READ;
				unsigned long start;

				ret = -ENOMEM;
				start = zram_start_io_acct(zram, op,
							   SECTORS_PER_PAGE);
				zram_end_io_acct(zram, op, start, ret);
				break;
			}
			if (write)
				zram_copy_bio_page(bio, iter, bounce, false);
			bvec.bv_page = bounce;
			bvec.bv_offset = 0;
			bvec.bv_len = PAGE_SIZE;
		}

		if (write)
			ret = zram_bvec_rw(zram, &bvec, index, 0, true);
		else {
			ret = zram_read_backed_page(zram, bio, iter,
						    bvec.bv_page, &bounce);
			if (!ret && bounce)
				zram_copy_bio_page(bio, iter, bounce, true);
		}
		if (bounce)
			__free_page(bounce);
		if (ret < 0)
			break;
		bio_advance_iter(bio, &iter, PAGE_SIZE);
	}
	if (ret < 0)
		cmpxchg(&bio->bi_error, 0, ret);
	bio_endio(bio);
}
#endif

static void __zram_make_request(struct zram *zram, struct bio *bio)
{
	int offset;
	u32 index;
	struct bio_vec bvec;
	struct bvec_iter iter;

	index = bio->bi_iter.bi_sector >> SECTORS_PER_PAGE_SHIFT;
	offset = (bio->bi_iter.bi_sector &
		  (SECTORS_PER_PAGE - 1)) << SECTOR_SHIFT;

	if (unlikely(bio_op(bio) == REQ_OP_DISCARD)) {
		zram_bio_discard(zram, index, offset, bio);
		bio_endio(bio);
		return;
	}

#ifdef CONFIG_ZRAM_WRITEBACK
	if (zram->backing) {
		zram_backed_make_request(zram, bio);
		return;
	}
#endif
	bio_for_each_segment(bvec, bio, iter) {
		int max_transfer_size = PAGE_SIZE - offset;

		if (bvec.bv_len > max_transfer_size) {
			/*
			 * zram_bvec_rw() can only make operation on a single
			 * zram page. Split the bio vector.
			 */
			struct bio_vec bv;

			bv.bv_page = bvec.bv_page;
			bv.bv_len = max_transfer_size;
			bv.bv_offset = bvec.bv_offset;

			if (zram_bvec_rw(zram, &bv, index, offset,
					 op_is_write(bio_op(bio))) < 0)
				goto out;

			bv.bv_len = bvec.bv_len - max_transfer_size;
			bv.bv_offset += max_transfer_size;
			if (zram_bvec_rw(zram, &bv, index + 1, 0,
					 op_is_write(bio_op(bio))) < 0)
				goto out;
		} else
			if (zram_bvec_rw(zram, &bvec, index, offset,
					 op_is_write(bio_op(bio))) < 0)
				goto out;

		update_position(&index, &offset, &bvec);
	}

	bio_endio(bio);
	return;

out:
	bio_io_error(bio);
}

/*
 * Handler function for all zram I/O requests.
 */
static blk_qc_t zram_make_request(struct request_queue *queue, struct bio *bio)
{
	struct zram *zram = queue->queuedata;

	if (unlikely(!zram_meta_get(zram)))
		goto error;

	blk_queue_split(queue, &bio, queue->bio_split);

	if (!valid_io_request(zram, bio->bi_iter.bi_sector,
					bio->bi_iter.bi_size)) {
		atomic64_inc(&zram->stats.invalid_io);
		goto put_zram;
	}

	__zram_make_request(zram, bio);
	zram_meta_put(zram);
	return BLK_QC_T_NONE;
put_zram:
	zram_meta_put(zram);
error:
	bio_io_error(bio);
	return BLK_QC_T_NONE;
}

static void zram_slot_free_notify(struct block_device *bdev,
				unsigned long index)
{
	struct zram *zram;
	struct zram_meta *meta;

	zram = bdev->bd_disk->private_data;
	if (!zram || !zram_meta_get(zram))
		return;
	meta = zram->meta;

	if (index < (zram->disksize >> PAGE_SHIFT)) {
		zram_slot_lock(meta, index);
		zram_free_page(zram, index);
		zram_slot_unlock(meta, index);
		atomic64_inc(&zram->stats.notify_free);
	}
	zram_meta_put(zram);
}

#ifdef CONFIG_ZRAM_WRITEBACK
static int zram_rw_page_read_resident(struct zram *zram, struct page *page,
				      u32 index)
{
	struct zram_meta *meta = zram->meta;
	unsigned long start_time;
	char *mem;
	int ret;

	zram_slot_lock(meta, index);
	if (zram_test_flag(meta, index, ZRAM_WB)) {
		zram_slot_unlock(meta, index);
		return -EOPNOTSUPP;
	}
	start_time = zram_start_io_acct(zram, REQ_OP_READ, SECTORS_PER_PAGE);
	zram_slot_accessed(meta, index);
	mem = kmap_atomic(page);
	ret = zram_decompress_page_locked(zram, mem, index);
	kunmap_atomic(mem);
	zram_slot_unlock(meta, index);
	if (!ret)
		flush_dcache_page(page);
	zram_end_io_acct(zram, REQ_OP_READ, start_time, ret);
	return ret;
}
#endif

static int zram_rw_page(struct block_device *bdev, sector_t sector,
		       struct page *page, bool is_write)
{
	int offset, err = -EIO;
	u32 index;
	struct zram *zram;
	struct bio_vec bv;

	zram = bdev->bd_disk->private_data;
	if (unlikely(!zram_meta_get(zram)))
		goto out;

	if (!valid_io_request(zram, sector, PAGE_SIZE)) {
		atomic64_inc(&zram->stats.invalid_io);
		err = -EINVAL;
		goto put_zram;
	}

	index = sector >> SECTORS_PER_PAGE_SHIFT;
	offset = (sector & (SECTORS_PER_PAGE - 1)) << SECTOR_SHIFT;

#ifdef CONFIG_ZRAM_WRITEBACK
	/*
	 * Keep RAM-resident and inline reads synchronous; only slots already
	 * moved to backing storage need the bio path for async endio.
	 */
	if (!is_write && zram->backing) {
		err = offset ? -EOPNOTSUPP :
		      zram_rw_page_read_resident(zram, page, index);
		goto put_zram;
	}
#endif

	bv.bv_page = page;
	bv.bv_len = PAGE_SIZE;
	bv.bv_offset = 0;

	err = zram_bvec_rw(zram, &bv, index, offset, is_write);
put_zram:
	zram_meta_put(zram);
out:
	/*
	 * If I/O fails, just return error(ie, non-zero) without
	 * calling page_endio.
	 * It causes resubmit the I/O with bio request by upper functions
	 * of rw_page(e.g., swap_readpage, __swap_writepage) and
	 * bio->bi_end_io does things to handle the error
	 * (e.g., SetPageError, set_page_dirty and extra works).
	 */
	if (err == 0)
		page_endio(page, is_write, 0);
	return err;
}

static void zram_reset_device(struct zram *zram)
{
#ifdef CONFIG_ZRAM_WRITEBACK
	unsigned long flags;
#endif
	u64 disksize;

	lockdep_assert_held(&zram->init_lock);

#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	if (zram->backing)
		zram_lru_stop(zram->backing);
#endif
	zram->limit_pages = 0;

	if (!init_done(zram))
		goto reset_backing;

	disksize = zram->disksize;
	/* Drop the device's reference and wait for the last I/O put. */
	zram_meta_put(zram);
	wait_for_completion(&zram->io_done);

	/* Reset stats */
	memset(&zram->stats, 0, sizeof(zram->stats));
	zram->disksize = 0;

	set_capacity(zram->disk, 0);
	part_stat_set_all(&zram->disk->part0, 0);

	zram_meta_free(zram->meta, disksize);
	zcomp_destroy(zram->comp);
	zram->meta = NULL;
	zram->comp = NULL;
reset_backing:
	zram_reset_backing(zram);
#ifdef CONFIG_ZRAM_WRITEBACK
	/* The init lock has drained writeback and excludes quota stores. */
	spin_lock_irqsave(&zram->wb_quota.lock, flags);
	WARN_ON_ONCE(zram->wb_quota.in_flight);
	zram->wb_quota.in_flight = 0;
	zram->wb_quota.remaining = 0;
	zram->wb_quota.enabled = false;
	spin_unlock_irqrestore(&zram->wb_quota.lock, flags);
#endif
}

static ssize_t disksize_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	u64 disksize;
	struct zcomp *comp;
	struct zram_meta *meta;
	struct zram *zram = dev_to_zram(dev);
	int err;

	disksize = memparse(buf, NULL);
	if (!disksize || disksize > (((u64)U32_MAX + 1) << PAGE_SHIFT))
		return -EINVAL;

	disksize = PAGE_ALIGN(disksize);
	if ((disksize >> PAGE_SHIFT) > SIZE_MAX / sizeof(struct zram_table_entry))
		return -EOVERFLOW;
	down_write(&zram->init_lock);
	if (init_done(zram)) {
		pr_info("Cannot change disksize for initialized device\n");
		err = -EBUSY;
		goto out_unlock;
	}

	meta = zram_meta_alloc(zram, disksize);
	if (!meta) {
		err = -ENOMEM;
		goto out_unlock;
	}

	comp = zcomp_create(zram->compressor);
	if (IS_ERR(comp)) {
		pr_err("Cannot initialise %s compressing backend\n",
				zram->compressor);
		err = PTR_ERR(comp);
		goto out_free_meta;
	}

	zram->meta = meta;
	zram->comp = comp;
	zram->disksize = disksize;
	set_capacity(zram->disk, zram->disksize >> SECTOR_SHIFT);
	/* Publish the initialized metadata to zram_meta_get(). */
	atomic_set_release(&zram->refcount, 1);
	zram_revalidate_disk(zram);
	up_write(&zram->init_lock);

	return len;

out_free_meta:
	zram_meta_free(meta, disksize);
out_unlock:
	up_write(&zram->init_lock);
	return err;
}

static ssize_t reset_store(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t len)
{
	int ret;
	unsigned short do_reset;
	struct zram *zram;
	struct block_device *bdev;

	ret = kstrtou16(buf, 10, &do_reset);
	if (ret)
		return ret;

	if (!do_reset)
		return -EINVAL;

	if (!READ_ONCE(zram_ready) || !try_module_get(THIS_MODULE))
		return -ENODEV;

	zram = dev_to_zram(dev);
	bdev = zram->bdev;

	mutex_lock(&bdev->bd_mutex);
	/* Do not reset an active device or claimed device */
	if (bdev->bd_openers || zram->claim) {
		mutex_unlock(&bdev->bd_mutex);
		module_put(THIS_MODULE);
		return -EBUSY;
	}

	/* From now on, anyone can't open /dev/zram[0-9] */
	zram->claim = true;
	mutex_unlock(&bdev->bd_mutex);

	/* Make sure all the pending I/O are finished */
	fsync_bdev(bdev);
	down_write(&zram->init_lock);
	zram_reset_device(zram);
	zram_revalidate_disk(zram);
	up_write(&zram->init_lock);

	mutex_lock(&bdev->bd_mutex);
	zram->claim = false;
	mutex_unlock(&bdev->bd_mutex);
	module_put(THIS_MODULE);

	return len;
}

static int zram_open(struct block_device *bdev, fmode_t mode)
{
	int ret = 0;
	struct zram *zram;

	WARN_ON(!mutex_is_locked(&bdev->bd_mutex));

	zram = bdev->bd_disk->private_data;
	if (!zram || !READ_ONCE(zram_ready))
		return -ENXIO;

	/* zram was claimed to reset so open request fails */
	if (zram->claim)
		ret = -EBUSY;

	return ret;
}

static const struct block_device_operations zram_devops = {
	.open = zram_open,
	.swap_slot_free_notify = zram_slot_free_notify,
#if defined(CONFIG_PROCESS_RECLAIM) && defined(CONFIG_ZRAM_WRITEBACK)
	.swap_slot_backed = zram_swap_slot_backed,
	.swap_writeback = zram_swap_writeback,
	.swap_prefetch = zram_swap_prefetch,
#endif
	.rw_page = zram_rw_page,
	.owner = THIS_MODULE
};

static DEVICE_ATTR_WO(compact);
static DEVICE_ATTR_RW(disksize);
static DEVICE_ATTR_RO(initstate);
static DEVICE_ATTR_WO(reset);
static DEVICE_ATTR_RO(orig_data_size);
static DEVICE_ATTR_RO(mem_used_total);
static DEVICE_ATTR_RW(mem_limit);
static DEVICE_ATTR_RW(mem_used_max);
static DEVICE_ATTR_RW(max_comp_streams);
static DEVICE_ATTR_RW(comp_algorithm);

static struct attribute *zram_disk_attrs[] = {
#ifdef CONFIG_ZRAM_WRITEBACK
	&dev_attr_backing_dev.attr,
	&dev_attr_bd_stat.attr,
	&dev_attr_idle.attr,
	&dev_attr_writeback.attr,
	&dev_attr_writeback_limit.attr,
	&dev_attr_writeback_limit_enable.attr,
#endif
	&dev_attr_disksize.attr,
	&dev_attr_initstate.attr,
	&dev_attr_reset.attr,
	&dev_attr_num_reads.attr,
	&dev_attr_num_writes.attr,
	&dev_attr_failed_reads.attr,
	&dev_attr_failed_writes.attr,
	&dev_attr_compact.attr,
	&dev_attr_invalid_io.attr,
	&dev_attr_notify_free.attr,
	&dev_attr_zero_pages.attr,
	&dev_attr_orig_data_size.attr,
	&dev_attr_compr_data_size.attr,
	&dev_attr_mem_used_total.attr,
	&dev_attr_mem_limit.attr,
	&dev_attr_mem_used_max.attr,
	&dev_attr_max_comp_streams.attr,
	&dev_attr_comp_algorithm.attr,
	&dev_attr_io_stat.attr,
	&dev_attr_mm_stat.attr,
	&dev_attr_debug_stat.attr,
	&dev_attr_same_pages.attr,
	NULL,
};

static struct attribute_group zram_disk_attr_group = {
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

	zram = kzalloc(sizeof(struct zram), GFP_KERNEL);
	if (!zram)
		return -ENOMEM;

	ret = idr_alloc(&zram_index_idr, zram, 0, MINORMASK + 1, GFP_KERNEL);
	if (ret < 0)
		goto out_free_dev;
	device_id = ret;

	init_rwsem(&zram->init_lock);
	init_completion(&zram->io_done);
#ifdef CONFIG_ZRAM_WRITEBACK
	spin_lock_init(&zram->wb_quota.lock);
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

	/* Teardown must not need to allocate the block device. */
	zram->bdev = bdget(MKDEV(zram_major, device_id));
	if (!zram->bdev) {
		ret = -ENOMEM;
		goto out_put_disk;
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
	queue_flag_clear_unlocked(QUEUE_FLAG_IO_STAT, zram->disk->queue);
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
	zram->disk->queue->limits.max_sectors = SECTORS_PER_PAGE;
	zram->disk->queue->limits.chunk_sectors = 0;
	blk_queue_max_discard_sectors(zram->disk->queue, UINT_MAX);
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
	queue_flag_set_unlocked(QUEUE_FLAG_DISCARD, zram->disk->queue);

	strlcpy(zram->compressor, default_compressor, sizeof(zram->compressor));
	disk_to_dev(zram->disk)->groups = zram_disk_attr_groups;
	add_disk(zram->disk);

	pr_info("Added device: %s\n", zram->disk->disk_name);
	return device_id;

out_put_disk:
	put_disk(zram->disk);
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
	struct block_device *bdev = zram->bdev;

	mutex_lock(&bdev->bd_mutex);
	if (bdev->bd_openers || zram->claim) {
		mutex_unlock(&bdev->bd_mutex);
		return -EBUSY;
	}

	zram->claim = true;
	mutex_unlock(&bdev->bd_mutex);

	/* Make sure all the pending I/O are finished */
	fsync_bdev(bdev);

	/* Drain disk sysfs callbacks and queued I/O before the final reset. */
	del_gendisk(zram->disk);
	blk_cleanup_queue(zram->disk->queue);
	down_write(&zram->init_lock);
	zram_reset_device(zram);
	up_write(&zram->init_lock);

	/* A pending opener can still hold a reference to the gendisk. */
	mutex_lock(&bdev->bd_mutex);
	zram->disk->private_data = NULL;
	mutex_unlock(&bdev->bd_mutex);
	bdput(bdev);

	pr_info("Removed device: %s\n", zram->disk->disk_name);
	put_disk(zram->disk);
	kfree(zram);
	return 0;
}

/* zram-control sysfs attributes */
static ssize_t hot_add_show(struct class *class,
			struct class_attribute *attr,
			char *buf)
{
	int ret;

	if (!READ_ONCE(zram_ready))
		return -ENODEV;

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

	if (!READ_ONCE(zram_ready))
		return -ENODEV;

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

/*
 * NOTE: hot_add attribute is not the usual read-only sysfs attribute. In a
 * sense that reading from this file does alter the state of your system -- it
 * creates a new un-initialized zram device and returns back this device's
 * device_id (or an error code if it fails to create a new device).
 */
static CLASS_ATTR(hot_add, 0400, hot_add_show, NULL);
static CLASS_ATTR(hot_remove, 0200, NULL, hot_remove_store);

static struct class zram_control_class = {
	.name		= "zram-control",
	.owner		= THIS_MODULE,
};

static int __init zram_register_control(void)
{
	int ret;

	ret = class_register(&zram_control_class);
	if (ret)
		return ret;

	ret = class_create_file(&zram_control_class, &class_attr_hot_add);
	if (!ret)
		ret = class_create_file(&zram_control_class, &class_attr_hot_remove);
	if (ret)
		class_unregister(&zram_control_class);

	return ret;
}

static int zram_remove_cb(int id, void *ptr, void *data)
{
	zram_remove(ptr);
	return 0;
}

static void destroy_devices(void)
{
	idr_for_each(&zram_index_idr, &zram_remove_cb, NULL);
	idr_destroy(&zram_index_idr);
	unregister_blkdev(zram_major, "zram");
	cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
}

static int __init zram_init(void)
{
	int ret;

	ret = cpuhp_setup_state_multi(CPUHP_ZCOMP_PREPARE, "block/zram:prepare",
				      zcomp_cpu_up_prepare, zcomp_cpu_dead);
	if (ret < 0)
		return ret;

	zram_major = register_blkdev(0, "zram");
	if (zram_major <= 0) {
		pr_err("Unable to get major number\n");
		cpuhp_remove_multi_state(CPUHP_ZCOMP_PREPARE);
		return -EBUSY;
	}

	while (num_devices != 0) {
		mutex_lock(&zram_index_mutex);
		ret = zram_add();
		mutex_unlock(&zram_index_mutex);
		if (ret < 0)
			goto out_error;
		num_devices--;
	}

	ret = zram_register_control();
	if (ret) {
		pr_err("Unable to register zram-control class\n");
		goto out_error;
	}

	WRITE_ONCE(zram_ready, true);
	return 0;

out_error:
	destroy_devices();
	return ret;
}

static void __exit zram_exit(void)
{
	WRITE_ONCE(zram_ready, false);
	class_unregister(&zram_control_class);
	destroy_devices();
}

module_init(zram_init);
module_exit(zram_exit);

module_param(num_devices, uint, 0);
MODULE_PARM_DESC(num_devices, "Number of pre-created zram devices");

MODULE_LICENSE("Dual BSD/GPL");
MODULE_AUTHOR("Nitin Gupta <ngupta@vflare.org>");
MODULE_DESCRIPTION("Compressed RAM Block Device");
