#!/usr/bin/env python3
"""Exercise this tree's discard BIO allocation and SCSI preparation on a host.

Compile the actual kernel function bodies against single-threaded shims.
The shims supply memory, tracing and the device command boundary. No block
devices are opened and no commands are sent to hardware.
"""

import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]


def extract(path, *names):
    source = (ROOT / path).read_text()
    functions = []
    for name in names:
        pattern = rf"^[A-Za-z_]\w*[\w *]*\b{re.escape(name)}\([^;{{}}]*\)\s*\{{"
        match = re.search(pattern, source, re.MULTILINE)
        if not match:
            raise ValueError(f"{name} definition missing in {path}")
        depth = 1
        for end in range(match.end(), len(source)):
            depth += (source[end] == "{") - (source[end] == "}")
            if not depth:
                functions.append(source[match.start():end + 1])
                break
        else:
            raise ValueError(f"unterminated definition of {name}")
    return "\n\n".join(functions)


SHIMS = r"""
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef unsigned gfp_t;
typedef uint32_t block_t;
typedef uint64_t sector_t;
typedef uint64_t u64;
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min_t(type, a, b) min((type)(a), (type)(b))
#define READ_ONCE(x) (x)
#define unlikely(x) (x)
#define WARN_ON_ONCE(x) (assert(!(x)), false)
#define BUG_ON(x) assert(!(x))
#define GFP_NOFS 1
#define GFP_NOIO 1
#define GFP_ATOMIC 1
#define __GFP_ZERO 2
#define __GFP_DIRECT_RECLAIM 4
#define BVEC_POOL_OFFSET 12
#define UIO_MAXIOV 1024
#define BIO_INLINE_VECS 4
#define F2FS_LOG_SECTORS_PER_BLOCK 3
#define F2FS_BLKSIZE 4096
#define SECTOR_FROM_BLOCK(block) ((sector_t)(block) << F2FS_LOG_SECTORS_PER_BLOCK)
#define sector_div(n, base) ({ unsigned rem = (n) % (base); (n) /= (base); rem; })
#define smp_mb__before_atomic() ((void)0)
#define atomic_set(p, n) (*(p) = (n))
#define atomic_inc(p) (++*(p))
#define atomic_dec(p) (--*(p))
#define atomic_read(p) (*(p))
#define atomic_dec_and_test(p) (--*(p) == 0)

enum { BIO_CHAIN };
enum { REQ_OP_DISCARD = 1, REQ_OP_SECURE_ERASE, REQ_OP_WRITE_SAME, REQ_SYNC = 16 };
struct page { unsigned char data[4096]; };
struct bio_vec { struct page *bv_page; unsigned bv_len, bv_offset; };
struct bvec_iter { sector_t bi_sector; unsigned bi_size; };
struct request_queue { struct { unsigned max_discard_sectors, discard_granularity;
                                       int discard_alignment; } limits; };
struct block_device { struct request_queue *queue; unsigned logical_size; };
struct bio_set { unsigned front_pad; void *bio_pool, *bvec_pool; };
struct bio {
    struct bvec_iter bi_iter;
    struct bio_vec *bi_io_vec;
    struct bio_set *bi_pool;
    struct block_device *bi_bdev;
    unsigned bi_max_vecs, bi_vcnt, bi_phys_segments, bi_opf, bi_flags, bi_sec_flags;
    int bi_error, __bi_remaining, __bi_cnt;
    void *bi_private;
    void (*bi_end_io)(struct bio *);
    struct { void *bi_dio_inode, *key; int private_enc_mode, private_algo_mode, key_length; } fmp_ci;
    struct bio_vec bi_inline_vecs[];
};

static struct bio_set pool = { .bvec_pool = &pool };
static struct bio_set *fs_bio_set = &pool;
static const struct { int *bio_list; } fake_task = {0};
#define current (&fake_task)
#define bio_list_empty(x) ((void)(x), true)
#define bio_flagged(b, bit) (!!((b)->bi_flags & (1U << (bit))))
#define bio_set_flag(b, bit) ((b)->bi_flags |= 1U << (bit))
#define bio_clear_flag(b, bit) ((b)->bi_flags &= ~(1U << (bit)))
#define bio_op(b) ((b)->bi_opf & 15)
#define bio_sectors(b) ((b)->bi_iter.bi_size >> 9)
#define bio_set_op_attrs(b, op, flags) ((b)->bi_opf = (op) | (flags))
#define bio_iovec(b) ((b)->bi_io_vec[0])
#define bio_for_each_segment(bv, bio, iter) \
    for ((iter) = (bio)->bi_iter; (void)(bv), (void)(iter), false;)
#define bio_integrity(b) ((void)(b), false)
#define bio_integrity_clone(b, from, flags) ((void)(b), (void)(from), (void)(flags), 0)
#define bio_integrity_trim(b, s, n) ((void)(b), (void)(s), (void)(n))
#define bio_integrity_advance(b, n) ((void)(b), (void)(n))
#define bio_clone_blkcg_association(b, from) ((void)(b), (void)(from))
#define non_discard_path() (assert(!"unexpected non-discard path"), (void *)0)
#define bio_clone_fast(b, f, p) ((void)(b), (void)(f), (void)(p), non_discard_path())
#define bvec_alloc(f, n, i, p) ((void)(f), (void)(n), (void)(i), (void)(p), non_discard_path())
#define bvec_iter_advance(v, i, bytes) ((void)(v), (void)(i), (void)(bytes), (void)non_discard_path())
#define punt_bios_to_rescuer(bs) ((void)(bs), (void)non_discard_path())
#define mempool_free(p, pool) ((void)(pool), free(p))

static unsigned bios_live;
static bool fail_alloc;
static void *kmalloc(size_t bytes, gfp_t flags)
{
    (void)flags;
    if (fail_alloc)
        return NULL;
    void *p = malloc(bytes);
    assert(p);
    memset(p, 0xa5, bytes);
    bios_live++;
    return p;
}
static void *mempool_alloc(void *owner, gfp_t flags)
{
    (void)owner;
    return kmalloc(sizeof(struct bio) + BIO_INLINE_VECS * sizeof(struct bio_vec), flags);
}
static void bio_put(struct bio *bio)
{
    assert(bios_live);
    bios_live--;
    free(bio);
}
static void bio_endio(struct bio *bio);

struct request {
    struct bio *bio;
    void *rq_disk, *completion_data;
    sector_t pos;
    unsigned __data_len, resid_len, nr_phys_segments, timeout;
};
struct scatterlist { struct page *page; unsigned length, offset; };
#define for_each_bio(bio) for (; (bio); (bio) = NULL)
#define blk_queue_cluster(q) ((void)(q), 0)
#define __blk_segment_map_sg(...) ((void)non_discard_path())
static void sg_set_page(struct scatterlist *sg, struct page *page,
                        unsigned len, unsigned offset)
{
    *sg = (struct scatterlist){page, len, offset};
}
struct scsi_device { unsigned sector_size; };
struct scsi_disk { int provisioning_mode; struct scsi_device *device; };
struct scsi_cmnd {
    struct request *request;
    struct scsi_device *device;
    unsigned cmd_len, transfersize, allowed;
    unsigned char cmnd[16];
};
enum { SD_LBP_UNMAP, SD_LBP_WS16, SD_LBP_WS10, SD_LBP_ZERO };
enum { BLKPREP_OK, BLKPREP_DEFER, BLKPREP_INVALID };
enum { UNMAP = 0x42, WRITE_SAME = 0x41, WRITE_SAME_16 = 0x93 };
#define scsi_disk(p) ((struct scsi_disk *)(p))
#define blk_rq_pos(rq) ((rq)->pos)
#define blk_rq_bytes(rq) ((rq)->__data_len)
#define blk_rq_sectors(rq) (blk_rq_bytes(rq) >> 9)
#define SD_TIMEOUT 30000
#define SD_MAX_RETRIES 5
#define ilog2(n) (31U - __builtin_clz((unsigned int)(n)))
#define alloc_page(flags) ((void)(flags), calloc(1, sizeof(struct page)))
#define __free_page(page) free(page)
#define page_address(page) ((page)->data)
static void put_be(uint64_t n, void *p, unsigned bytes)
{
    unsigned char *s = p;
    while (bytes) {
        s[--bytes] = n;
        n >>= 8;
    }
}
#define put_unaligned_be16(n, p) put_be(n, p, 2)
#define put_unaligned_be32(n, p) put_be(n, p, 4)
#define put_unaligned_be64(n, p) put_be(n, p, 8)
static int scsi_init_io(struct scsi_cmnd *cmd);

struct list_head { struct list_head *head; };
struct completion { bool done; };
struct discard_cmd_control {
    struct list_head fstrim_list, wait_list;
    unsigned undiscard_blks;
    int issued_discard, issing_discard;
};
struct discard_cmd {
    struct discard_cmd_control *dcc;
    struct block_device *bdev;
    block_t start, lstart, len;
    struct completion wait;
    struct list_head list;
    int state, error;
};
struct f2fs_sb_info { struct discard_cmd_control *dcc_info; bool need_fsck, cp_error; };
struct discard_policy { int type; bool sync; };
struct rb_node { int unused; };
enum { D_PREP, D_SUBMIT, DPOLICY_FSTRIM, SBI_NEED_FSCK, FS_DISCARD };
#define SM_I(sbi) (sbi)
#define is_sbi_flag_set(sbi, flag) ((void)(flag), (sbi)->need_fsck)
#define f2fs_cp_error(sbi) ((sbi)->cp_error)
#define bdev_get_queue(bdev) ((bdev)->queue)
#define blk_queue_discard(q) ((q)->limits.max_discard_sectors != 0)
#define bdev_logical_block_size(bdev) ((bdev)->logical_size)
#define bdev_discard_alignment(bdev) ((bdev)->queue->limits.discard_alignment)
#define list_move_tail(list, dest) ((list)->head = (dest))
#define trace_f2fs_issue_discard(...) ((void)0)
#define f2fs_update_iostat(...) ((void)0)
#define __check_sit_bitmap(...) ((void)0)
#define complete_all(wait) ((wait)->done = true)
static void submit_bio(struct bio *bio);
"""

TEST = r"""
static struct discard_cmd tail;
static struct bio *pending;
static bool defer_completion;

static struct discard_cmd *__insert_discard_tree(struct f2fs_sb_info *sbi,
        struct block_device *bdev, block_t lstart, block_t start, block_t len,
        struct rb_node **p, struct rb_node *parent)
{
    assert(!p && !parent && len);
    tail = (struct discard_cmd){ .dcc = sbi->dcc_info, .bdev = bdev,
                                  .start = start, .lstart = lstart, .len = len };
    sbi->dcc_info->undiscard_blks += len;
    return &tail;
}

static int scsi_init_io(struct scsi_cmnd *cmd)
{
    struct request *rq = cmd->request;
    struct scatterlist sg;
    struct scatterlist *mapped = NULL;

    assert(rq->nr_phys_segments == 1 && rq->resid_len == cmd->transfersize);
    assert(rq->__data_len == cmd->transfersize);
    assert(__blk_bios_map_sg(rq->bio->bi_bdev->queue, rq->bio, &sg, &mapped) == 1);
    assert(mapped == &sg && sg.page == rq->completion_data &&
           sg.length == cmd->transfersize && !sg.offset);
    return BLKPREP_OK;
}

static void prepare_discard(struct bio *bio, int mode)
{
    struct scatterlist sg;
    struct scatterlist *mapped = NULL;
    struct scsi_device dev = { .sector_size = 4096 };
    struct scsi_disk disk = { .provisioning_mode = mode, .device = &dev };
    unsigned bytes = bio->bi_iter.bi_size;
    struct request rq = { .bio = bio, .rq_disk = &disk, .pos = bio->bi_iter.bi_sector,
                          .__data_len = bytes };
    struct scsi_cmnd cmd = { .request = &rq, .device = &dev };
    /* This validates the allocation contract before entering the driver. */
    assert(bio->bi_io_vec && bio->bi_max_vecs == 1 && bio->bi_vcnt == 0);
    assert(__blk_bios_map_sg(bio->bi_bdev->queue, bio, &sg, &mapped) == 0);
    assert(sd_setup_discard_cmnd(&cmd) == BLKPREP_OK);
    assert(rq.__data_len == bytes && bio->bi_vcnt == 1);
    if (mode == SD_LBP_UNMAP) {
        const unsigned char *data = ((struct page *)rq.completion_data)->data;
        assert(cmd.cmnd[0] == UNMAP && cmd.transfersize == 24 && data[1] == 22);
        assert(data[19] == (bytes >> 12));
    } else {
        assert(cmd.transfersize == 4096);
        assert(cmd.cmnd[0] == (mode == SD_LBP_WS16 ? WRITE_SAME_16 : WRITE_SAME));
    }
    free(rq.completion_data);
}

static void submit_bio(struct bio *bio)
{
    struct discard_cmd *dc = bio->bi_private;
    assert(dc->state == D_SUBMIT && dc->dcc->issing_discard == 1 && !dc->wait.done);
    assert(bio->bi_iter.bi_size == dc->len * 4096);
    if (defer_completion) {
        assert(!pending);
        pending = bio;
    } else {
        prepare_discard(bio, SD_LBP_UNMAP);
        bio_endio(bio);
    }
}

int main(void)
{
    struct request_queue queue = { .limits = { .max_discard_sectors = 64,
                                              .discard_granularity = 8192 } };
    struct block_device bdev = { .queue = &queue, .logical_size = 4096 };
    struct discard_cmd_control dcc = { .undiscard_blks = 16 };
    struct f2fs_sb_info sbi = { .dcc_info = &dcc };
    struct discard_cmd dc = { .dcc = &dcc, .bdev = &bdev, .start = 2, .lstart = 130, .len = 16 };
    struct discard_policy policy = { .type = DPOLICY_FSTRIM, .sync = true };

    assert(__submit_discard_cmd(&sbi, &policy, &dc) == 0);
    assert(dc.wait.done && !dc.error && !bios_live && dc.list.head == &dcc.fstrim_list);
    assert(dcc.issued_discard == 1 && !dcc.issing_discard && dcc.undiscard_blks == 16);
    assert(dc.len == 8 && tail.start == 10 && tail.lstart == 138 && tail.len == 8);

    fail_alloc = true;
    assert(__submit_discard_cmd(&sbi, &policy, &tail) == -ENOMEM);
    assert(tail.state == D_PREP && tail.len == 8 && dcc.issued_discard == 1 && !bios_live);
    fail_alloc = false;
    defer_completion = true;
    assert(__submit_discard_cmd(&sbi, &policy, &tail) == 0 && pending);
    assert((pending->bi_opf & REQ_SYNC) && !tail.wait.done);
    /* Exercise a later split after the queue's discard limit shrinks. */
    queue.limits.max_discard_sectors = 32;
    unsigned nsegs;
    struct bio *split = blk_bio_discard_split(&queue, pending, &pool, &nsegs);
    assert(split && nsegs == 1 && split->bi_io_vec != pending->bi_io_vec);
    assert(bio_sectors(split) == 32 && bio_sectors(pending) == 32);
    assert(split->bi_iter.bi_sector + bio_sectors(split) == pending->bi_iter.bi_sector);
    bio_chain(split, pending);
    prepare_discard(split, SD_LBP_UNMAP);
    prepare_discard(pending, SD_LBP_UNMAP);
    bio_endio(pending);
    pending = NULL;
    assert(!tail.wait.done && dcc.issing_discard == 1 && bios_live == 2);
    split->bi_error = -EIO;
    bio_endio(split);
    assert(tail.wait.done && tail.error == -EIO && !dcc.issing_discard && !bios_live);

    for (int mode = SD_LBP_WS16; mode <= SD_LBP_ZERO; mode++) {
        struct bio *bio = bio_alloc(GFP_NOFS, 1);
        bio->bi_bdev = &bdev;
        bio->bi_iter.bi_size = 8192;
        bio_set_op_attrs(bio, REQ_OP_DISCARD, 0);
        prepare_discard(bio, mode);
        bio_put(bio);
    }
    assert(discard_chunk_blocks(1, 64, 64, 16, 0) == 7);
    assert(discard_chunk_blocks(1, 64, 7, 0, 0) == 0);
    assert(SECTOR_FROM_BLOCK(discard_chunk_blocks(0, UINT_MAX, UINT_MAX, 0, 0))
           <= UINT_MAX >> 9);
    puts("PASS legacy discard BIO allocation, SCSI UNMAP/WRITE SAME, SG mapping, "
         "immediate completion, prefix/tail, allocation failure, and chained split error");
    return 0;
}
"""


def main():
    code = "\n".join((
        SHIMS,
        extract("block/bio.c", "bio_init", "bio_alloc_bioset"),
        extract("include/linux/bio.h", "bio_alloc", "bio_no_advance_iter",
                "bio_advance_iter", "bio_segments", "bio_inc_remaining"),
        extract("block/bio.c", "bio_clone_bioset", "bio_advance", "bio_split",
                "__bio_chain_endio", "bio_chain_endio", "bio_chain",
                "bio_remaining_done", "bio_endio"),
        extract("block/blk-merge.c", "blk_bio_discard_split", "__blk_bios_map_sg"),
        extract("block/blk-core.c", "blk_add_request_payload"),
        extract("drivers/scsi/sd.c", "sd_setup_discard_cmnd"),
        extract("fs/f2fs/segment.c", "f2fs_submit_discard_endio", "discard_chunk_blocks"),
        "static struct discard_cmd *__insert_discard_tree(struct f2fs_sb_info *, "
        "struct block_device *, block_t, block_t, block_t, struct rb_node **, struct rb_node *);",
        extract("fs/f2fs/segment.c", "__submit_discard_cmd"),
        TEST,
    ))
    with tempfile.TemporaryDirectory(prefix="legacy-discard-") as scratch:
        source = Path(scratch) / "test.c"
        binary = source.with_suffix("")
        source.write_text(code)
        compiler = shlex.split(os.environ.get("CC", "cc"))
        flags = shlex.split(os.environ.get("CFLAGS", "-O2"))
        subprocess.run([*compiler, "-std=gnu11", *flags, str(source), "-o", str(binary)],
                       check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
