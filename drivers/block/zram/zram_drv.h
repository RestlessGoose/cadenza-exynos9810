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

#ifndef _ZRAM_DRV_H_
#define _ZRAM_DRV_H_

#include <linux/completion.h>
#include <linux/list.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/zsmalloc.h>
#include <linux/crypto.h>

#include "zcomp.h"

#define SECTORS_PER_PAGE_SHIFT	(PAGE_SHIFT - SECTOR_SHIFT)
#define SECTORS_PER_PAGE	(1 << SECTORS_PER_PAGE_SHIFT)
#define ZRAM_LOGICAL_BLOCK_SHIFT 12
#define ZRAM_LOGICAL_BLOCK_SIZE	(1 << ZRAM_LOGICAL_BLOCK_SHIFT)
#define ZRAM_SECTOR_PER_LOGICAL_BLOCK	\
	(1 << (ZRAM_LOGICAL_BLOCK_SHIFT - SECTOR_SHIFT))


/* Pack the object size in the low bits and slot flags in the high bits. */
#define ZRAM_FLAG_SHIFT 24

enum zram_pageflags {
	/* Page consists of a single repeated machine word. */
	ZRAM_SAME = ZRAM_FLAG_SHIFT,
	ZRAM_ACCESS,	/* page is now accessed */
	ZRAM_WB,	/* element names a backing block, not a zsmalloc handle */
	ZRAM_WB_PENDING, /* one writeback owns the slot's pending state */
	ZRAM_WB_STALE,	/* access or replacement invalidated the snapshot */
	ZRAM_IDLE,	/* slot was idle-marked and has not been accessed */
	ZRAM_WB_EXPIRE,	/* a live backing object has been accessed */
	ZRAM_WB_PPR,	/* the backing block belongs to per-process writeback */

	__NR_ZRAM_PAGEFLAGS,
};

/*-- Data structures */

/* Allocated for each disk page */
struct zram_table_entry {
	union {
		unsigned long handle;
		unsigned long element;
	};
	unsigned long flags;
};

struct zram_stats {
	atomic64_t compr_data_size;	/* compressed size of pages stored */
	atomic64_t num_reads;	/* failed + successful */
	atomic64_t num_writes;	/* --do-- */
	atomic64_t failed_reads;	/* can happen when memory is too low */
	atomic64_t failed_writes;	/* can happen when memory is too low */
	atomic64_t invalid_io;	/* non-page-aligned I/O requests */
	atomic64_t notify_free;	/* no. of swap slot free notifications */
	atomic64_t zero_pages;		/* no. of zero filled pages */
	atomic64_t same_pages;		/* same-filled pages, including zero */
	atomic64_t pages_stored;	/* stored pages excluding zero */
	atomic_long_t max_used_pages;	/* no. of maximum pages stored */
	atomic64_t writestall;		/* no. of write slow paths */
};

struct zram_meta {
	struct zram_table_entry *table;
	struct zs_pool *mem_pool;
	size_t huge_class_size;
#ifdef CONFIG_ZRAM_LRU_WRITEBACK
	struct list_head *lru_slots;
	struct list_head lru;
	struct list_head huge_lru;
	spinlock_t lru_lock;
	unsigned long lru_count;
	unsigned long huge_lru_count;
#endif
};

struct zram_backing;

#ifdef CONFIG_ZRAM_WRITEBACK
struct zram_wb_quota {
	spinlock_t lock;
	u64 remaining;
	u64 in_flight;
	bool enabled;
};
#endif

struct zram {
	struct zram_meta *meta;
	struct zcomp *comp;
	struct gendisk *disk;
	struct block_device *bdev;
#ifdef CONFIG_ZRAM_WRITEBACK
	struct zram_backing *backing;
	struct zram_wb_quota wb_quota;
#endif
	/* Prevent concurrent execution of device init */
	struct rw_semaphore init_lock;
	/*
	 * the number of pages zram can consume for storing compressed data
	 */
	unsigned long limit_pages;

	struct zram_stats stats;
	atomic_t refcount; /* refcount for zram_meta */
	struct completion io_done;
	/*
	 * This is the limit on amount of *uncompressed* worth of data
	 * we can store in a disk.
	 */
	u64 disksize;	/* bytes */
	char compressor[CRYPTO_MAX_ALG_NAME];
	/*
	 * zram is claimed so open request will be failed
	 */
	bool claim; /* Protected by bdev->bd_mutex */
};
#endif
