#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <linux/fiemap.h>
#include <linux/loop.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BS 4096
#define MIB (1024 * 1024)
#define F2FS_MAGIC 0xf2f52010U
#define PIN _IOW(0xf5, 13, uint32_t)
#define GET_PIN _IOR(0xf5, 14, uint32_t)
#define GC _IOW(0xf5, 6, uint32_t)
#define CP _IO(0xf5, 7)
#define SHUTDOWN _IOR('X', 125, uint32_t)
#define NODE_COUNT _IOR(0xf5, 32, uint32_t)
#define GET_FEATURES _IOR(0xf5, 12, uint32_t)
#define GC_RANGE _IOW(0xf5, 11, struct gc_range)
#define FIXTURE_EXTENTS 64
#ifndef LOOP_SET_BLOCK_SIZE
#define LOOP_SET_BLOCK_SIZE 0x4c09
#endif
#ifndef QCMD
#define QCMD(cmd,type) ((int)(((unsigned int)(cmd) << 8) | (type)))
#endif
#define TEST_UID 24681

struct quota {
    uint64_t bhard, bsoft, space, ihard, isoft, inodes, btime, itime;
    uint32_t valid;
};

struct gc_range {
    uint32_t sync;
    uint64_t start, len;
};

static const char *options = "background_gc=off,discard,usrquota,grpquota,prjquota,"
                             "fsync_mode=nobarrier,reserve_root=4096,resgid=5678";
static const char bench_options[] = "discard,usrquota,grpquota,fsync_mode=nobarrier,"
                                    "reserve_root=32768,resgid=5678";
static char dev[64], mnt[512], image[512];
static char compat_bin[512];
static int outer = -1, root = -1;
static bool mounted;
static pid_t gc_pid = -1;
static void *buffer;
static const char *stage = "setup";
static unsigned skips;
static bool benchmarking;
static dev_t host_device;

static void check(bool ok, const char *what)
{
    if (ok)
        return;
    fprintf(stderr, "FAIL [%s] %s (errno=%d %s)\n", stage, what, errno, strerror(errno));
    exit(1);
}

static void pass(const char *what) { printf("PASS [%s] %s\n", stage, what); }
static void skip(const char *what) { ++skips; printf("SKIP [%s] %s\n", stage, what); }

static uint64_t now_ns(void)
{
    struct timespec ts;
    check(clock_gettime(CLOCK_MONOTONIC, &ts) == 0, "monotonic clock");
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* API 24 Bionic has no wrappers for these calls. The ARM64 kernel has both. */
static int fixture_syncfs(int fd)
{
    return syscall(SYS_syncfs, fd);
}

static int submit_range_writeback(int fd, off_t offset, off_t length)
{
    return syscall(SYS_sync_file_range, fd, offset, length, SYNC_FILE_RANGE_WRITE);
}

static void child_lifetime(pid_t parent)
{
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
        _exit(2);
}

static void cleanup(void)
{
    if (gc_pid > 0) {
        kill(gc_pid, SIGTERM);
        waitpid(gc_pid, NULL, 0);
    }
    if (root >= 0)
        close(root);
    if (mounted && umount2(mnt, 0))
        fprintf(stderr, "FAIL cleanup: cannot unmount %s: %s\n", mnt, strerror(errno));
    if (outer >= 0)
        close(outer);
    free(buffer);
}

static int attach(int backing, bool direct, char path[64])
{
    struct stat b, lb;
    struct loop_info64 li = {0};
    char *active = NULL;
    size_t n = 0;
    FILE *f;
    int fd = -1;
    int ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
    if (ctl < 0)
        ctl = open("/dev/block/loop-control", O_RDWR | O_CLOEXEC);
    check(ctl >= 0 && fstat(backing, &b) == 0 && S_ISREG(b.st_mode), "loop control and owned regular backing");
    int index = ioctl(ctl, LOOP_CTL_GET_FREE);
    close(ctl);
    check(index >= 0, "allocate a free loop index");
    f = fopen("/sys/block/zram0/backing_dev", "r");
    if (f) {
        if (getline(&active, &n, f) > 0) {
            char *base = strrchr(active, '/');
            char name[32];
            snprintf(name, sizeof(name), "loop%d", index);
            check(!base || strncmp(base + 1, name, strlen(name)) ||
                  (base[1 + strlen(name)] && base[1 + strlen(name)] != '\n'),
                  "loop is distinct from active zram0 backing");
        }
        fclose(f);
    }
    free(active);
    for (int tries = 0; tries < 40 && fd < 0; ++tries) {
        snprintf(path, 64, "/dev/block/loop%d", index);
        fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) {
            snprintf(path, 64, "/dev/loop%d", index);
            fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        }
        if (fd < 0)
            usleep(50000);
    }
    check(fd >= 0 && fstat(fd, &lb) == 0 && S_ISBLK(lb.st_mode) &&
          major(lb.st_rdev) == 7 && minor(lb.st_rdev) == (unsigned)index,
          "loop device identity");
    check(ioctl(fd, LOOP_GET_STATUS64, &li) == -1 && errno == ENXIO, "loop is unbound");
    check(ioctl(fd, LOOP_SET_FD, backing) == 0, "attach exclusively to a free loop");
    if (ioctl(fd, LOOP_GET_STATUS64, &li) || li.lo_inode != (uint64_t)b.st_ino ||
        li.lo_device != (uint64_t)b.st_dev) {
        ioctl(fd, LOOP_CLR_FD, 0);
        close(fd);
        check(false, "loop owns the test file");
    }
    li.lo_flags |= LO_FLAGS_AUTOCLEAR;
    if (ioctl(fd, LOOP_SET_STATUS64, &li) != 0) {
        int saved = errno;
        ioctl(fd, LOOP_CLR_FD, 0);
        errno = saved;
        check(false, "loop autoclear");
    }
    if (direct) {
        unsigned logical;
        check(ioctl(fd, LOOP_SET_BLOCK_SIZE, (unsigned long)BS) == 0 &&
              ioctl(fd, LOOP_SET_DIRECT_IO, 1UL) == 0 &&
              ioctl(fd, LOOP_GET_STATUS64, &li) == 0 &&
              (li.lo_flags & LO_FLAGS_DIRECT_IO) && (li.lo_flags & LO_FLAGS_AUTOCLEAR) &&
              ioctl(fd, BLKSSZGET, &logical) == 0 && logical == BS, "nested loop direct I/O");
    }
    return fd;
}

static int tool_status(char *const argv[])
{
    int status;
    pid_t parent = getpid();
    pid_t pid = fork();
    check(pid >= 0, "fork filesystem tool");
    if (!pid) {
        child_lifetime(parent);
        execvp(argv[0], argv);
        perror(argv[0]);
        _exit(127);
    }
    check(waitpid(pid, &status, 0) == pid, "wait for filesystem tool");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static bool child(char *const argv[]) { return tool_status(argv) == 0; }

static void verify_mount(void)
{
    struct stat a, b;
    struct statfs fs;
    check(fstat(outer, &a) == 0 && fstat(root, &b) == 0 && fstatfs(root, &fs) == 0 &&
          b.st_dev == a.st_rdev && (unsigned)fs.f_type == F2FS_MAGIC, "mount belongs to the test loop");
}

static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const unsigned char *p)
{
    return (uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32;
}

enum {
    SUPER_OFFSET = 1024,
    SUPER_LOG_BLOCKSIZE = 16,
    SUPER_LOG_BLOCKS_PER_SEG = 20,
    SUPER_CP_BLKADDR = 76,
    SUPER_CHECKSUM_OFFSET = 32,
    SUPER_FEATURE = 2180,
    SUPER_CRC = BS - SUPER_OFFSET - 4,
    SB_CHKSUM = 0x800,
    SB_CASEFOLD = 0x1000,
    CP_VERSION = 0,
    CP_FLAGS = 132,
    CP_PACK_BLOCKS = 136,
    CP_CHECKSUM_OFFSET = 164,
    CP_DISABLED_FLAG = 0x00001000,
};

struct checkpoint {
    uint64_t version;
    uint32_t flags;
    uint32_t blocks;
    unsigned pack;
};

static uint32_t crc32_seeded(const unsigned char *data, uint32_t size)
{
    uint32_t crc = F2FS_MAGIC;
    for (uint32_t i = 0; i < size; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1) ? UINT32_C(0xedb88320) : 0);
    }
    return crc;
}

static bool checkpoint_crc(const unsigned char *page)
{
    uint32_t offset = le32(page + CP_CHECKSUM_OFFSET);
    return offset >= CP_CHECKSUM_OFFSET + sizeof(uint32_t) &&
           offset <= BS - sizeof(uint32_t) &&
           crc32_seeded(page, offset) == le32(page + offset);
}

static bool read_block(int fd, unsigned char *page, uint64_t block,
                       const char *view, const char *part)
{
    off_t offset = (off_t)(block * BS);
    ssize_t n;
    do {
        n = pread(fd, page, BS, offset);
    } while (n < 0 && errno == EINTR);
    if (n == BS)
        return true;
    if (n < 0) {
        int saved = errno;
        printf("%s: read %s at block %" PRIu64 " failed: %s\n",
               view, part, block, strerror(saved));
    } else {
        printf("%s: short read of %s at block %" PRIu64 ": %zd bytes\n",
               view, part, block, n);
    }
    return false;
}

static bool read_checkpoint(int fd, unsigned char *page, const char *view,
                            struct checkpoint *selected)
{
    uint32_t start = 0;
    uint32_t blocks_per_segment = 0;
    *selected = (struct checkpoint){0};

    /* Cadenza uses 4 KiB filesystem blocks and 512 blocks per segment. */
    for (unsigned i = 0; i < 2; i++) {
        if (!read_block(fd, page, i, view, "superblock"))
            continue;
        const unsigned char *sb = page + SUPER_OFFSET;
        if (le32(sb) == F2FS_MAGIC && le32(sb + SUPER_LOG_BLOCKSIZE) == 12 &&
            le32(sb + SUPER_LOG_BLOCKS_PER_SEG) == 9) {
            start = le32(sb + SUPER_CP_BLKADDR);
            blocks_per_segment = 1U << le32(sb + SUPER_LOG_BLOCKS_PER_SEG);
            printf("%s: superblock %u, cp_blkaddr=%u, blocksize=%u, blocks_per_seg=%u\n",
                   view, i + 1, start, BS, blocks_per_segment);
            break;
        }
    }
    if (!start) {
        printf("%s: no supported superblock geometry\n", view);
        return false;
    }

    for (unsigned i = 0; i < 2; i++) {
        uint64_t block = (uint64_t)start + i * blocks_per_segment;
        if (!read_block(fd, page, block, view, "checkpoint header"))
            continue;
        if (!checkpoint_crc(page)) {
            printf("%s: checkpoint pack %u at block %" PRIu64 " has invalid header CRC\n",
                   view, i + 1, block);
            continue;
        }
        struct checkpoint cp = {
            .version = le64(page + CP_VERSION),
            .flags = le32(page + CP_FLAGS),
            .blocks = le32(page + CP_PACK_BLOCKS),
            .pack = i + 1,
        };
        if (cp.blocks < 2 || cp.blocks > blocks_per_segment) {
            printf("%s: checkpoint pack %u has invalid block count %u\n",
                   view, cp.pack, cp.blocks);
            continue;
        }
        uint64_t last = block + cp.blocks - 1;
        if (!read_block(fd, page, last, view, "checkpoint trailer"))
            continue;
        if (!checkpoint_crc(page) || le64(page + CP_VERSION) != cp.version) {
            printf("%s: checkpoint pack %u has invalid trailer CRC or version at block %" PRIu64 "\n",
                   view, cp.pack, last);
            continue;
        }

        printf("%s: pack %u first=%" PRIu64 " last=%" PRIu64
               " version=0x%" PRIx64 " flags=%#x blocks=%u\n",
               view, cp.pack, block, last, cp.version, cp.flags, cp.blocks);
        /* As in ver_after(), prefer the first pack on a tie. */
        uint64_t delta = cp.version - selected->version;
        if (!selected->pack || (delta && delta <= INT64_MAX))
            *selected = cp;
    }
    if (!selected->pack) {
        printf("%s: no valid checkpoint pack\n", view);
        return false;
    }

    printf("%s: selected pack=%u version=0x%" PRIx64 " flags=%#x disabled=%u\n",
           view, selected->pack, selected->version, selected->flags,
           !!(selected->flags & CP_DISABLED_FLAG));
    return true;
}

static bool same_checkpoint(const struct checkpoint *left,
                            const struct checkpoint *right)
{
    return left->pack == right->pack && left->version == right->version &&
           left->flags == right->flags && left->blocks == right->blocks;
}

static struct checkpoint dump_checkpoint(int expected_disabled)
{
    struct stat original, direct_stat, backing_stat;
    struct loop_info64 loop;
    struct checkpoint direct_cp = {0}, backing_cp, buffered_cp;
    bool direct_ok = false, backing_ok = false, buffered_ok = false;

    if (outer >= 0 && !mounted && fstat(outer, &original) == 0 &&
        ioctl(outer, LOOP_GET_STATUS64, &loop) == 0) {
        int direct = open(dev, O_RDONLY | O_DIRECT | O_CLOEXEC | O_NOFOLLOW);
        if (direct < 0)
            printf("Loop O_DIRECT open failed: %s\n", strerror(errno));
        else if (fstat(direct, &direct_stat) == 0 && S_ISBLK(direct_stat.st_mode) &&
                 direct_stat.st_rdev == original.st_rdev)
            direct_ok = read_checkpoint(direct, buffer, "loop O_DIRECT", &direct_cp);
        else
            puts("Loop O_DIRECT device identity check failed");
        if (direct >= 0)
            close(direct);

        int backing = open(image, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (backing < 0)
            printf("Backing image open failed: %s\n", strerror(errno));
        else if (fstat(backing, &backing_stat) == 0 && S_ISREG(backing_stat.st_mode) &&
                 loop.lo_device == (uint64_t)backing_stat.st_dev &&
                 loop.lo_inode == (uint64_t)backing_stat.st_ino &&
                 !loop.lo_offset && !loop.lo_sizelimit)
            backing_ok = read_checkpoint(backing, buffer, "backing image", &backing_cp);
        else
            puts("Backing image identity check failed");
        if (backing >= 0)
            close(backing);

        /* The old reader is retained solely to diagnose stale block pages. */
        buffered_ok = read_checkpoint(outer, buffer, "buffered loop (diagnostic)", &buffered_cp);
    }

    bool agree = direct_ok && backing_ok && same_checkpoint(&direct_cp, &backing_cp);
    if (agree && buffered_ok && !same_checkpoint(&direct_cp, &buffered_cp))
        puts("Buffered loop view differs from the two fresh checkpoint reads");
    if (expected_disabled >= 0) {
        errno = 0;
        check(agree, "loop O_DIRECT and backing image agree on the selected checkpoint");
        check(!!(direct_cp.flags & CP_DISABLED_FLAG) == expected_disabled,
              "selected on-disk checkpoint mode");
    }
    return direct_cp;
}

static int mount_try(unsigned long flags, const char *cp)
{
    char opts[256];
    snprintf(opts, sizeof(opts), "%s%s%s", options, cp ? "," : "", cp ? cp : "");
    unsigned long effective = flags | MS_NODEV | MS_NOSUID | MS_NOATIME;
    int ret = mount(dev, mnt, "f2fs", effective, opts);
    if (ret) {
        int saved = errno;
        fprintf(stderr, "mount device=%s target=%s options=%s flags=%#lx: errno=%d %s\n",
                dev, mnt, opts, effective, saved, strerror(saved));
        errno = saved;
    }
    return ret;
}

static void mount_test(unsigned long flags, const char *cp)
{
    if (flags & MS_REMOUNT)
        verify_mount();
    uint64_t start = now_ns();
    int ret = mount_try(flags, cp);
    uint64_t elapsed = now_ns() - start;
    if (ret && !(flags & MS_REMOUNT)) {
        int saved = errno;
        dump_checkpoint(-1);
        errno = saved;
    }
    check(ret == 0, "mount/remount fixture");
    mounted = true;
    if (root < 0)
        root = open(mnt, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    verify_mount();
    if (benchmarking)
        printf("timing mount ns=%" PRIu64 " options=%s\n", elapsed, options);
}

static void unmount_test(void)
{
    verify_mount();
    close(root);
    root = -1;
    uint64_t start = now_ns();
    check(umount2(mnt, 0) == 0, "unmount fixture");
    mounted = false;
    if (benchmarking)
        printf("timing unmount ns=%" PRIu64 "\n", now_ns() - start);
}

static void mode(bool disabled)
{
    FILE *f = fopen("/proc/self/mounts", "r");
    char *line = NULL;
    size_t len = 0;
    bool found = false;
    check(f != NULL, "read mount options");
    while (getline(&line, &len, f) > 0)
        if (strstr(line, mnt)) {
            found = true;
            check(disabled == (strstr(line, "checkpoint=disable") != NULL), "reported checkpoint state");
            break;
        }
    free(line);
    fclose(f);
    check(found, "fixture mount listed");
}

static int open_file(const char *name, int flags)
{
    int fd = openat(root, name, flags | O_CLOEXEC | O_NOFOLLOW, 0600);
    check(fd >= 0, name);
    return fd;
}

static void write_page(int fd, off_t offset, int byte)
{
    memset(buffer, byte, BS);
    check(pwrite(fd, buffer, BS, offset) == BS, "page write");
}

static void read_page(int fd, off_t offset, unsigned char byte)
{
    check(pread(fd, buffer, BS, offset) == BS, "page read");
    for (size_t i = 0; i < BS; ++i)
        check(((unsigned char *)buffer)[i] == byte, "exact page content");
}

static void state(int byte, bool write)
{
    int fd = open_file("marker", write ? O_RDWR | O_CREAT : O_RDONLY);
    if (write) {
        write_page(fd, 0, byte);
        check(fsync(fd) == 0, "marker fsync");
    }
    read_page(fd, 0, byte);
    close(fd);
}

static void absent(const char *name)
{
    struct stat st;
    check(fstatat(root, name, &st, AT_SYMLINK_NOFOLLOW) == -1 && errno == ENOENT, "rolled-back name is absent");
}

static uint64_t direct_bytes(void)
{
    char path[96], line[160];
    snprintf(path, sizeof(path), "/proc/fs/f2fs/%s/iostat_info", strrchr(dev, '/') + 1);
    FILE *f = fopen(path, "r");
    if (!f)
        return UINT64_MAX;
    unsigned long long bytes;
    while (fgets(line, sizeof(line), f))
        if (sscanf(line, "app direct: %llu", &bytes) == 1) {
            fclose(f);
            return bytes;
        }
    fclose(f);
    return UINT64_MAX;
}

static void iostat_enable(void)
{
    char path[96];
    snprintf(path, sizeof(path), "/sys/fs/f2fs/%s/iostat_enable", strrchr(dev, '/') + 1);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        check(write(fd, "1\n", 2) == 2, "activate iostat only for test loop");
        close(fd);
    }
}

static void backing(bool create, int value)
{
    const char *name = "per_boot/zram_swap";
    if (create)
        check(mkdirat(root, "per_boot", 0700) == 0 || errno == EEXIST, "make disposable per_boot");
    int fd = open_file(name, O_RDWR | (create ? O_CREAT | O_EXCL : 0));
    struct stat st;
    uint32_t pin = 1, gc = UINT32_MAX;
    if (create)
        check(ftruncate(fd, 16 * MIB) == 0, "size sparse backing file");
    errno = 0;
    int pin_rc = ioctl(fd, PIN, &pin);
    int pin_errno = errno;
    errno = 0;
    int get_pin_rc = ioctl(fd, GET_PIN, &gc);
    int get_pin_errno = errno;
    printf("PIN diagnostic: create=%d pin_rc=%d pin_errno=%d "
           "get_pin_rc=%d get_pin_errno=%d gc=%u\n",
           create, pin_rc, pin_errno,
           get_pin_rc, get_pin_errno, gc);
    check(pin_rc >= 0 && get_pin_rc == 0 &&
          (uint32_t)pin_rc == gc &&
          (!create || gc == 0),
          "pin and GC failure count");
    pin = 0;
    check(ioctl(fd, PIN, &pin) == 0 && fsync(fd) == 0, "unpin");
    gc = UINT32_MAX;
    check(ioctl(fd, GET_PIN, &gc) == 0 && gc == 0,
          "unpin resets GC failure count");
    close(fd);
    fd = open_file(name, O_RDWR);
    pin = 1;
    pin_rc = ioctl(fd, PIN, &pin);
    gc = UINT32_MAX;
    get_pin_rc = ioctl(fd, GET_PIN, &gc);
    check(pin_rc >= 0 && get_pin_rc == 0 &&
          (uint32_t)pin_rc == gc && gc == 0,
          "re-pin after reopening starts with zero GC failures");
    check(fstat(fd, &st) == 0 && st.st_blocks * 512 < st.st_size, "backing remains sparse");
    if (create)
        check(st.st_blocks == 0, "new backing has no allocated data extents");

    char nested[64];
    int loop = attach(fd, true, nested);
    if (create) {
        int direct = open_file(name, O_RDWR | O_DIRECT);
        uint64_t before = direct_bytes();
        write_page(direct, 3 * BS, value);
        uint64_t after = direct_bytes();
        if (before != UINT64_MAX && after != UINT64_MAX)
            check(after >= before + BS, "F2FS counted actual direct backing write");
        else
            skip("per-filesystem DIO counter is unavailable");
        close(direct);
        write_page(loop, 1024 * BS, value);
        check(fstat(fd, &st) == 0 && st.st_blocks > 0 && st.st_blocks * 512 < st.st_size,
              "sparse backing allocated on demand");
    }
    read_page(loop, 3 * BS, value);
    read_page(loop, 1024 * BS, value);
    read_page(loop, 5 * BS, 0);
    close(loop);
    close(fd);
    pass("pinned sparse backing, loop DIO, exact readback and detach");
}

static bool query_quota(unsigned type, unsigned id, struct quota *q)
{
    return syscall(SYS_quotactl, QCMD(0x800007U, type), dev, id, q) == 0;
}

static bool get_quota(struct quota *q) { return query_quota(0, TEST_UID, q); }

static void quota_orphan(void)
{
    struct quota before = {0}, after = {0};
    struct quota group_before = {0}, group_after = {0};
    check(get_quota(&before), "query baseline user quota");
    check(query_quota(1, TEST_UID, &group_before), "query baseline group quota");
    int fd = open_file("orphan", O_RDWR | O_CREAT | O_EXCL);
    check(fchown(fd, TEST_UID, TEST_UID) == 0, "set quota identity");
    for (unsigned i = 0; i < 16; ++i)
        write_page(fd, i * BS, 0x42);
    check(fsync(fd) == 0 && get_quota(&after) &&
          after.space >= before.space + 16 * BS && after.inodes == before.inodes + 1,
          "charged quota");
    check(query_quota(1, TEST_UID, &group_after) &&
          group_after.space >= group_before.space + 16 * BS &&
          group_after.inodes == group_before.inodes + 1, "charged group quota");
    check(unlinkat(root, "orphan", 0) == 0 && fixture_syncfs(root) == 0, "checkpoint open orphan");
    uint32_t how = 2;
    verify_mount();
    check(ioctl(root, SHUTDOWN, &how) == 0, "no-sync shutdown of test filesystem");
    close(fd);
    unmount_test();
    mount_test(0, NULL);
    absent("orphan");
    check(get_quota(&after) && after.space == before.space && after.inodes == before.inodes,
          "orphan replay releases exact quota");
    check(query_quota(1, TEST_UID, &group_after) &&
          group_after.space == group_before.space && group_after.inodes == group_before.inodes,
          "orphan replay releases exact group quota");
    pass("checkpointed user and group quotas recovered after no-sync filesystem shutdown");
}

static void seed_gc_file(int fd, unsigned mib)
{
    /* Close several 2 MiB data segments, then leave live blocks in each. */
    memset(buffer, 0x55, MIB);
    for (unsigned i = 0; i < mib; i++)
        check(pwrite(fd, buffer, MIB, (off_t)i * MIB) == MIB, "seed GC data segments");
    check(fsync(fd) == 0, "flush GC seed data");
    for (unsigned i = 1; i < mib - 2; i += 2)
        check(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                        (off_t)i * MIB, MIB / 2) == 0, "fragment closed GC segments");
}

static void gc_races(void)
{
    int fd = open_file("ranges", O_RDWR | O_CREAT | O_DIRECT);
    int spare = open_file("gc-spare", O_RDWR | O_CREAT | O_DIRECT);
    seed_gc_file(fd, 8);
    seed_gc_file(spare, 8);
    check(fixture_syncfs(root) == 0, "checkpoint partially valid GC segments");
    int ready[2];
    check(pipe(ready) == 0, "create GC start handshake");
    pid_t parent = getpid();
    gc_pid = fork();
    check(gc_pid >= 0, "start GC racer");
    if (!gc_pid) {
        child_lifetime(parent);
        uint32_t sync = 1;
        unsigned good = 0, empty = 0, partial = 0, busy = 0;
        close(ready[0]);
        if (write(ready[1], "g", 1) != 1)
            _exit(2);
        close(ready[1]);
        for (int i = 0; i < 200; ++i) {
            if (ioctl(root, GC, &sync) == 0)
                good++;
            else if (errno == ENODATA)
                empty++;
            else if (errno == EAGAIN)
                partial++;
            else if (errno == EBUSY)
                busy++;
            else {
                perror("fixture GC ioctl");
                _exit(2);
            }
            usleep(1000);
        }
        printf("GC attempts: reclaimed=%u no-victim=%u incomplete=%u busy=%u\n",
               good, empty, partial, busy);
        _exit(good ? 0 : 3);
    }
    close(ready[1]);
    char token;
    check(read(ready[0], &token, 1) == 1 && token == 'g', "GC racer ready");
    close(ready[0]);
    for (unsigned round = 0; round < 24; ++round) {
        for (off_t i = 0; i < 64; ++i)
            write_page(fd, i * BS, 0x55);
        check(fsync(fd) == 0, "range fsync");
        check(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, BS, BS) == 0, "punch hole");
        check(fallocate(fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE, 2 * BS, BS) == 0, "zero range");
        read_page(fd, BS, 0);
        read_page(fd, 2 * BS, 0);
        read_page(fd, 3 * BS, 0x55);
        check(ftruncate(fd, 0) == 0 && ftruncate(fd, 64 * BS) == 0, "truncate and regrow");
        read_page(fd, 3 * BS, 0);
    }
    int st;
    check(waitpid(gc_pid, &st, 0) == gc_pid, "join GC racer");
    gc_pid = -1;
    check(WIFEXITED(st) && (WEXITSTATUS(st) == 0 || WEXITSTATUS(st) == 3), "GC issued successfully or had no victims");
    if (WEXITSTATUS(st) == 3)
        skip("GC racer found no reclaimable victim during range validation");
    read_page(spare, 3 * BS, 0x55);
    read_page(spare, MIB, 0);
    close(spare);
    check(unlinkat(root, "ranges", 0) == 0 &&
          unlinkat(root, "gc-spare", 0) == 0, "drop range fixtures");
    close(fd);
    pass("truncate, hole punch, zero-range and exact DIO");
}

static void pressure(void)
{
    int fd = open_file("fill", O_RDWR | O_CREAT | O_DIRECT);
    bool full = false;
    memset(buffer, 0xa5, MIB);
    for (unsigned i = 0; i < 512; ++i) {
        ssize_t n = pwrite(fd, buffer, MIB, (off_t)i * MIB);
        if (n < 0 && errno == ENOSPC) {
            full = true;
            break;
        }
        check(n >= 0, "pressure write");
        if (n < MIB) {
            check(n % BS == 0, "aligned partial write under pressure");
            errno = 0;
            n = pwrite(fd, buffer, BS, (off_t)i * MIB + n);
            check(n < 0 && errno == ENOSPC, "short pressure write must reach ENOSPC");
            full = true;
            break;
        }
    }
    check(full, "bounded pressure reached ENOSPC");
    struct statfs fs;
    check(fstatfs(root, &fs) == 0 && fs.f_bavail <= fs.f_bfree, "reserved/free accounting under pressure");
    close(fd);
    int pinned = open_file("per_boot/zram_swap", O_RDWR | O_DIRECT);
    errno = 0;
    ssize_t n = pwrite(pinned, buffer, BS, 2048 * BS);
    check(n == BS || (n < 0 && errno == ENOSPC), "pinned allocation under pressure returns success or ENOSPC");
    if (n == BS)
        read_page(pinned, 2048 * BS, 0xa5);
    close(pinned);
    check(unlinkat(root, "fill", 0) == 0, "free pressure file while paused");
    pass("bounded ENOSPC, statfs accounting and pinned allocation under pressure");
}

static void exact_sparse_dio(void)
{
    int fd = open_file("sparse-dio", O_CREAT | O_EXCL | O_RDWR | O_DIRECT);
    struct stat st;
    off_t offset = 33 * BS;

    write_page(fd, offset, 0x74);
    check(fstat(fd, &st) == 0 && st.st_size == offset + BS, "exact extending DIO size");
    read_page(fd, 0, 0);
    read_page(fd, offset - BS, 0);
    read_page(fd, offset, 0x74);
    check(pread(fd, buffer, BS, offset + BS) == 0, "direct read stops at exact EOF");
    write_page(fd, 5 * BS, 0x27);
    check(fsync(fd) == 0, "flush sparse DIO");
    close(fd);
    fd = open_file("sparse-dio", O_RDONLY);
    check(fstat(fd, &st) == 0 && st.st_size == offset + BS, "buffered exact EOF");
    read_page(fd, 4 * BS, 0);
    read_page(fd, 5 * BS, 0x27);
    read_page(fd, offset, 0x74);
    close(fd);
    check(unlinkat(root, "sparse-dio", 0) == 0, "remove sparse DIO fixture");
    pass("extending and in-hole direct writes preserve holes, EOF and exact data");
}

static void fsync_race(unsigned rounds)
{
    int fd = open_file("fsync-race", O_RDWR | O_CREAT | O_EXCL);
    int peer = open_file("writeback-race", O_RDWR | O_CREAT | O_EXCL);
    int started[2];
    check(pipe(started) == 0, "create fsync race handshake");
    pid_t parent = getpid();
    gc_pid = fork();
    check(gc_pid >= 0, "start checkpoint and writeback racer");
    if (!gc_pid) {
        child_lifetime(parent);
        close(started[0]);
        for (unsigned i = 0; i < rounds; i++) {
            write_page(peer, i * BS, 0x56);
            if (i == 0 && write(started[1], "w", 1) != 1)
                _exit(2);
            check(submit_range_writeback(peer, i * BS, BS) == 0,
                  "submit asynchronous writeback");
            if (i % 8 == 0)
                check(fsync(peer) == 0 && ioctl(root, CP) == 0, "peer fsync/checkpoint");
        }
        _exit(fsync(peer) ? 2 : 0);
    }
    close(started[1]);
    char token;
    check(read(started[0], &token, 1) == 1 && token == 'w', "peer started writeback");
    close(started[0]);
    for (unsigned i = 0; i < rounds; i++) {
        write_page(fd, i * BS, 0x35);
        check(fsync(fd) == 0, "foreground append fsync");
    }
    int status;
    check(waitpid(gc_pid, &status, 0) == gc_pid, "join checkpoint racer");
    gc_pid = -1;
    check(WIFEXITED(status) && !WEXITSTATUS(status), "all peer writes and checkpoints completed");
    close(fd);
    close(peer);
    unmount_test();
    mount_test(0, NULL);
    fd = open_file("fsync-race", O_RDONLY | O_DIRECT);
    peer = open_file("writeback-race", O_RDONLY | O_DIRECT);
    for (unsigned i = 0; i < rounds; i++) {
        read_page(fd, i * BS, 0x35);
        read_page(peer, i * BS, 0x56);
    }
    close(fd);
    close(peer);
    check(unlinkat(root, "fsync-race", 0) == 0 && unlinkat(root, "writeback-race", 0) == 0,
          "remove fsync fixtures");
    pass("concurrent append/fsync, node writeback and checkpoints persisted both files");
}

static struct fsxattr get_project(int fd)
{
    struct fsxattr fa = {0};
    check(ioctl(fd, FS_IOC_FSGETXATTR, &fa) == 0, "FS_IOC_FSGETXATTR");
    return fa;
}

static void set_project(int fd, unsigned id, bool inherit)
{
    struct fsxattr fa = get_project(fd);
    fa.fsx_projid = id;
    if (inherit)
        fa.fsx_xflags |= FS_XFLAG_PROJINHERIT;
    else
        fa.fsx_xflags &= ~FS_XFLAG_PROJINHERIT;
    check(ioctl(fd, FS_IOC_FSSETXATTR, &fa) == 0, "FS_IOC_FSSETXATTR");
}

static void project_recovery(void)
{
    const unsigned old_id = 24701, new_id = 24702;
    struct quota old = {0}, new = {0};
    uint32_t nodes_before, nodes_after, shutdown = 2;

    check(ioctl(root, NODE_COUNT, &nodes_before) == 0 && nodes_before > 0, "valid node count");
    check(mkdirat(root, "project", 0700) == 0, "create project directory");
    int dir = openat(root, "project", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    check(dir >= 0, "open project directory");
    set_project(dir, old_id, true);
    int fd = open_file("project/member", O_RDWR | O_CREAT | O_EXCL);
    check(get_project(fd).fsx_projid == old_id &&
          (get_project(dir).fsx_xflags & FS_XFLAG_PROJINHERIT), "native inheritance");
    write_page(fd, 0, 0x61);
    check(fsync(fd) == 0 && ioctl(root, CP) == 0, "checkpoint inherited file");
    check(ioctl(root, NODE_COUNT, &nodes_after) == 0 && nodes_after >= nodes_before + 2,
          "valid node count includes both new inode nodes");
    pass("Samsung valid-node-count ioctl tracks creation");
    check(query_quota(2, old_id, &old) && old.inodes == 2 && old.space >= BS,
          "old project accounts for its directory and file");
    close(dir);
    close(fd);
    unmount_test();
    struct checkpoint before = dump_checkpoint(0);
    mount_test(0, NULL);
    fd = open_file("project/member", O_RDWR);
    set_project(fd, new_id, false);
    write_page(fd, BS, 0x62);
    check(fsync(fd) == 0, "fsync project transfer and append");
    check(query_quota(2, new_id, &new) && new.inodes == 1 && new.space == 2 * BS &&
          query_quota(2, old_id, &old) && old.inodes == 1, "project accounting transferred");
    check(ioctl(root, SHUTDOWN, &shutdown) == 0, "no-sync shutdown after project fsync");
    close(fd);
    unmount_test();
    struct checkpoint stopped = dump_checkpoint(0);
    mount_test(0, NULL);
    fd = open_file("project/member", O_RDONLY | O_DIRECT);
    struct stat st;
    struct fsxattr recovered = get_project(fd);
    errno = 0;
    bool new_ok = query_quota(2, new_id, &new);
    int new_errno = errno;
    errno = 0;
    bool old_ok = query_quota(2, old_id, &old);
    int old_errno = errno;
    check(fstat(fd, &st) == 0, "stat recovered project member");
    printf("PROJECT diagnostic: actual_id=%u expected_id=%u size=%lld\n",
           recovered.fsx_projid, new_id, (long long)st.st_size);
    printf("PROJECT new: ok=%d errno=%d inodes=%llu space=%llu\n",
           new_ok, new_errno,
           (unsigned long long)new.inodes,
           (unsigned long long)new.space);
    printf("PROJECT old: ok=%d errno=%d inodes=%llu space=%llu\n",
           old_ok, old_errno,
           (unsigned long long)old.inodes,
           (unsigned long long)old.space);
    check(recovered.fsx_projid == new_id &&
          !(recovered.fsx_xflags & FS_XFLAG_PROJINHERIT) &&
          st.st_size == 2 * BS && new_ok &&
          new.inodes == 1 && new.space == 2 * BS &&
          old_ok && old.inodes == 1,
          "project, size and quota persisted without double charging");
    read_page(fd, 0, 0x61);
    read_page(fd, BS, 0x62);
    close(fd);
    if (before.version == stopped.version)
        pass("project quota transfer and append recovered from fsync without a newer checkpoint");
    else
        skip("fsync selected a newer checkpoint; project persistence verified, roll-forward not isolated");
    pass("native fsxattr project transfer, inheritance, quota accounting and persistence");

    /* Metadata-only fsync recovery: no append, truncate, or i_size change. */
    const unsigned meta_id = 24704;
    struct quota meta_q = {0}, old_before_meta = {0};
    fd = open_file("project/meta-only", O_RDWR | O_CREAT | O_EXCL);
    check(get_project(fd).fsx_projid == old_id, "inherit old project on meta-only file");
    write_page(fd, 0, 0x73);
    check(fsync(fd) == 0 && ioctl(root, CP) == 0, "checkpoint meta-only fixture");
    close(fd);
    unmount_test();
    struct checkpoint meta_before = dump_checkpoint(0);
    mount_test(0, NULL);
    check(query_quota(2, old_id, &old_before_meta) && old_before_meta.inodes == 2 &&
          old_before_meta.space >= BS, "baseline old quota before meta-only transfer");
    fd = open_file("project/meta-only", O_RDWR);
    struct fsxattr meta_attr = get_project(fd);
    meta_attr.fsx_projid = meta_id;
    meta_attr.fsx_xflags &= ~FS_XFLAG_PROJINHERIT;
    meta_attr.fsx_xflags |= FS_XFLAG_NODUMP;
    check(ioctl(fd, FS_IOC_FSSETXATTR, &meta_attr) == 0, "metadata-only FS_IOC_FSSETXATTR");
    check(fsync(fd) == 0, "fsync metadata-only project and flag update");
    check(query_quota(2, meta_id, &meta_q) && meta_q.inodes == 1 && meta_q.space == BS &&
          query_quota(2, old_id, &old) && old.inodes == old_before_meta.inodes - 1 &&
          old.space == old_before_meta.space - BS,
          "runtime quota reflects metadata-only transfer");
    check(ioctl(root, SHUTDOWN, &shutdown) == 0, "no-sync shutdown after meta-only fsync");
    close(fd);
    unmount_test();
    struct checkpoint meta_stopped = dump_checkpoint(0);
    mount_test(0, NULL);
    for (unsigned pass_idx = 0; pass_idx < 2; pass_idx++) {
        fd = open_file("project/meta-only", O_RDONLY | O_DIRECT);
        check(fstat(fd, &st) == 0, "stat recovered meta-only file");
        struct fsxattr meta_rec = get_project(fd);
        errno = 0;
        bool meta_ok = query_quota(2, meta_id, &meta_q);
        int meta_errno = errno;
        errno = 0;
        old_ok = query_quota(2, old_id, &old);
        old_errno = errno;
        printf("PROJECT meta-only pass=%u: actual_id=%u expected_id=%u xflags=%#x size=%lld\n",
               pass_idx, meta_rec.fsx_projid, meta_id, meta_rec.fsx_xflags,
               (long long)st.st_size);
        printf("PROJECT meta-only quota: ok=%d errno=%d inodes=%llu space=%llu old_ok=%d old_errno=%d old_inodes=%llu old_space=%llu\n",
               meta_ok, meta_errno,
               (unsigned long long)meta_q.inodes,
               (unsigned long long)meta_q.space,
               old_ok, old_errno,
               (unsigned long long)old.inodes,
               (unsigned long long)old.space);
        check(meta_rec.fsx_projid == meta_id &&
              (meta_rec.fsx_xflags & FS_XFLAG_NODUMP) &&
              !(meta_rec.fsx_xflags & FS_XFLAG_PROJINHERIT) &&
              st.st_size == BS && meta_ok &&
              meta_q.inodes == 1 && meta_q.space == BS &&
              old_ok && old.inodes == old_before_meta.inodes - 1 &&
              old.space == old_before_meta.space - BS,
              "metadata-only project, flags, size and quota recovered and persisted");
        read_page(fd, 0, 0x73);
        close(fd);
        if (pass_idx == 0) {
            unmount_test();
            mount_test(0, NULL);
        }
    }
    if (meta_before.version == meta_stopped.version)
        pass("metadata-only project transfer and flag update recovered from fsync without a newer checkpoint");
    else
        skip("fsync selected a newer checkpoint; metadata-only persistence verified, roll-forward not isolated");

    if (!access(compat_bin, X_OK)) {
        char target[1024];
        snprintf(target, sizeof(target), "%s/compat-member", mnt);
        fd = open_file("compat-member", O_RDWR | O_CREAT | O_EXCL);
        close(fd);
        char *args[] = { compat_bin, target, NULL };
        int status = tool_status(args);
        if (status == 127)
            skip("32-bit Android ELF execution unavailable");
        else {
            check(status == 0, "32-bit fsxattr helper");
            fd = open_file("compat-member", O_RDONLY);
            check(get_project(fd).fsx_projid == 24703, "native readback of compat project ID");
            close(fd);
            pass("compat GET/SET fsxattr and native readback");
        }
    } else {
        skip("32-bit helper missing");
    }
}

static void store_le32(unsigned char *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = value >> (8 * i);
}

static void read_superblocks(unsigned char *pages)
{
    struct stat block, attached;
    int fd = open(dev, O_RDONLY | O_DIRECT | O_NOFOLLOW | O_CLOEXEC);
    check(!mounted && fd >= 0 && fstat(fd, &block) == 0 &&
          fstat(outer, &attached) == 0 && S_ISBLK(block.st_mode) &&
          block.st_rdev == attached.st_rdev, "read raw superblocks from owned, unmounted loop");
    check(read_block(fd, pages, 0, "superblock O_DIRECT", "copy 1") &&
          read_block(fd, pages + BS, 1, "superblock O_DIRECT", "copy 2"),
          "read both full superblock pages");
    close(fd);
}

static void verify_super_crc(const unsigned char *p)
{
    p += SUPER_OFFSET;
    check(le32(p) == F2FS_MAGIC && le32(p + SUPER_CHECKSUM_OFFSET) == SUPER_CRC &&
          (le32(p + SUPER_FEATURE) & SB_CHKSUM) &&
          crc32_seeded(p, SUPER_CRC) == le32(p + SUPER_CRC),
          "valid existing superblock checksum");
}

static void write_superblock(unsigned index, const void *page)
{
    struct stat block, attached;
    int fd = open(dev, O_RDWR | O_DIRECT | O_NOFOLLOW | O_CLOEXEC);
    check(index < 2 && !mounted && fd >= 0 && fstat(fd, &block) == 0 &&
          fstat(outer, &attached) == 0 && block.st_rdev == attached.st_rdev,
          "write only to an owned, unmounted scratch loop");
    check(pwrite(fd, page, BS, index * BS) == BS && fsync(fd) == 0 &&
          ioctl(fd, BLKFLSBUF) == 0, "publish scratch superblock and invalidate buffered loop view");
    close(fd);
}

static void superblock_features(void)
{
    unsigned char *pages = buffer;
    unsigned char *changed = pages + 2 * BS;
    unsigned char *after = pages + 4 * BS;
    const unsigned modes[] = {0, MS_RDONLY};
    uint32_t features;

    stage = "superblock-checksum";
    read_superblocks(pages);
    verify_super_crc(pages);
    verify_super_crc(pages + BS);
    mount_test(0, NULL);
    check(ioctl(root, GET_FEATURES, &features) == 0 && (features & SB_CHKSUM),
          "GET_FEATURES reports checksum-bearing volume");
    unmount_test();
    read_superblocks(pages);
    memcpy(changed, pages, BS);
    changed[BS - 1] ^= 1;
    write_superblock(0, changed);
    mount_test(0, NULL);
    unmount_test();
    read_superblocks(pages);
    verify_super_crc(pages);
    verify_super_crc(pages + BS);
    pass("mount selected the good copy and repaired the bad CRC");

    stage = "unsupported-feature";
    memcpy(changed, pages, 2 * BS);
    unsigned char *second = changed + BS + SUPER_OFFSET;
    store_le32(second + SUPER_FEATURE, le32(second + SUPER_FEATURE) | SB_CASEFOLD);
    store_le32(second + SUPER_CRC, crc32_seeded(second, SUPER_CRC));
    write_superblock(1, changed + BS);
    verify_super_crc(changed + BS);
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
        int ret = mount_try(modes[i], NULL);
        int error = errno;
        if (!ret)
            mounted = true;
        check(ret == -1 && error == EOPNOTSUPP, "unsupported feature refuses mount before repair");
        read_superblocks(after);
        check(!memcmp(after, changed, 2 * BS), "both raw superblocks unchanged after refusal");
    }
    write_superblock(1, pages + BS);
    pass("mixed supported/unsupported copies rejected read-write and read-only without writes");
}

static uint64_t sys_value(const char *name)
{
    char path[192];
    unsigned long long value;
    snprintf(path, sizeof(path), "/sys/fs/f2fs/%s/%s", strrchr(dev, '/') + 1, name);
    FILE *f = fopen(path, "r");
    if (!f)
        return UINT64_MAX;
    int parsed = fscanf(f, "%llu", &value);
    fclose(f);
    return parsed == 1 ? value : UINT64_MAX;
}

static bool sys_set(const char *name, const char *value)
{
    char path[192];
    verify_mount();
    snprintf(path, sizeof(path), "/sys/fs/f2fs/%s/%s", strrchr(dev, '/') + 1, name);
    int fd = open(path, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return false;
    bool ok = write(fd, value, strlen(value)) == (ssize_t)strlen(value);
    close(fd);
    return ok;
}

static void cap_rejection(void)
{
    uint32_t pin = 1;
    int fd = open_file("cap-pressure", O_RDWR | O_CREAT | O_EXCL | O_DIRECT);
    check(sys_set("gc_pin_file_thresh", "65535\n"), "prevent automatic unpin during cap fixture");
    memset(buffer, 0x19, MIB);
    for (unsigned i = 0; i < 96; i++)
        check(pwrite(fd, buffer, MIB, (off_t)i * MIB) == MIB, "populate capped fixture");
    check(fsync(fd) == 0, "flush cap fixture");
    int cap_pin_rc = ioctl(fd, PIN, &pin);
    uint32_t cap_gc = UINT32_MAX;
    check(cap_pin_rc >= 0 && ioctl(fd, GET_PIN, &cap_gc) == 0 &&
          (uint32_t)cap_pin_rc == cap_gc, "pin the cap fixture");
    for (unsigned i = 0; i < 88; i++)
        check(fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                        (off_t)i * MIB + BS, MIB - BS) == 0, "make holes in closed pinned segments");
    check(ioctl(root, CP) == 0, "checkpoint fragmented pinned segments");
    uint64_t unusable = sys_value("unusable");
    if (unusable && unusable != UINT64_MAX) {
        int ret = mount_try(MS_REMOUNT, "checkpoint=disable:0");
        int error = errno;
        check(ret && error == EAGAIN, "zero cap rejects inadmissible pinned fragmentation");
        mode(false);
        pass("over-cap pause rejected and previous checkpoint mode preserved");
    } else {
        skip("fixture did not create verified unusable blocks above overprovision");
    }
    close(fd);
    check(unlinkat(root, "cap-pressure", 0) == 0, "remove cap-pressure fixture");
}

static struct fiemap *read_extents(int fd, uint64_t length, unsigned count)
{
    struct fiemap *map = calloc(1, sizeof(*map) + count * sizeof(struct fiemap_extent));
    check(map != NULL, "allocate FIEMAP request");
    map->fm_length = length;
    map->fm_extent_count = count;
    check(ioctl(fd, FS_IOC_FIEMAP, map) == 0, "read fixture FIEMAP");
    return map;
}

static uint64_t first_extent(int fd)
{
    struct fiemap *map = read_extents(fd, BS, 1);
    check(map->fm_mapped_extents == 1 &&
          map->fm_extents[0].fe_physical % BS == 0, "get allocated extent for GC");
    uint64_t physical = map->fm_extents[0].fe_physical;
    free(map);
    return physical;
}

static void pin_gc_race(void)
{
    int fd = open_file("pin-race", O_RDWR | O_CREAT | O_EXCL | O_DIRECT);
    uint32_t pin = 1, failures, observed = 0;
    seed_gc_file(fd, 12);
    check(ioctl(root, CP) == 0, "checkpoint GC pin victim");
    check(sys_set("gc_pin_file_thresh", "65535\n"), "keep fixture pinned across bounded trials");
    struct gc_range range = { .sync = 1, .start = first_extent(fd) / BS, .len = 1 };
    int pin_rc = ioctl(fd, PIN, &pin);
    check(pin_rc >= 0 && ioctl(fd, GET_PIN, &failures) == 0 &&
          (uint32_t)pin_rc == failures, "pin closed dirty GC victim");
    uint64_t physical = first_extent(fd);
    int ret = ioctl(root, GC_RANGE, &range);
    check(ret == 0 || errno == EAGAIN || errno == ENODATA, "initial pinned victim GC outcome");
    check(ioctl(fd, GET_PIN, &failures) == 0 && first_extent(fd) == physical,
          "selected pinned address stays fixed");
    observed += failures > 0;
    pid_t parent = getpid();
    gc_pid = fork();
    check(gc_pid >= 0, "start range GC during pin toggles");
    if (!gc_pid) {
        child_lifetime(parent);
        for (unsigned i = 0; i < 48; i++) {
            ret = ioctl(root, GC_RANGE, &range);
            if (ret && errno != EAGAIN && errno != ENODATA)
                _exit(2);
            usleep(1000);
        }
        _exit(0);
    }
    for (unsigned i = 0; i < 32; i++) {
        pin = 0;
        check(ioctl(fd, PIN, &pin) == 0, "unpin during GC competition");
        usleep(1000);
        pin = 1;
        check(ioctl(fd, PIN, &pin) >= 0, "pin during GC competition");
        physical = first_extent(fd);
        usleep(1000);
        check(first_extent(fd) == physical && ioctl(fd, GET_PIN, &failures) == 0,
              "extent is stable after successful pin");
        observed += failures > 0;
    }
    int status;
    check(waitpid(gc_pid, &status, 0) == gc_pid, "join pin GC racer");
    gc_pid = -1;
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "range GC completed");
    read_page(fd, 0, 0x55);
    read_page(fd, MIB, 0);
    close(fd);
    check(unlinkat(root, "pin-race", 0) == 0, "delete pin race file");
    if (observed)
        pass("foreground relocation met a pinned victim; pin/GC races preserved addresses and data");
    else
        skip("pin transitions verified address stability but saw no confirmed pinned GC victim");
}

static void discard_reuse(void)
{
    const char *saved = options;
    struct fstrim_range trim = { .len = UINT64_MAX, .minlen = BS };
    int ready[2];
    uint64_t *window;

    options = "background_gc=off,nodiscard,usrquota,grpquota,prjquota,"
              "fsync_mode=nobarrier,reserve_root=4096,resgid=5678";
    mount_test(MS_REMOUNT, NULL);
    int fd = open_file("discard-seed", O_RDWR | O_CREAT | O_EXCL | O_DIRECT);
    seed_gc_file(fd, 16);
    struct fiemap *before = read_extents(fd, UINT64_MAX, FIXTURE_EXTENTS);
    close(fd);
    check(unlinkat(root, "discard-seed", 0) == 0 && ioctl(root, CP) == 0,
          "free mapped data and publish discard candidates");

    /* This probe uses an empty requested range, leaving the seeded extents for the racer. */
    struct fstrim_range probe = { .start = UINT64_MAX - BS, .len = BS, .minlen = BS };
    int ret = ioctl(root, FITRIM, &probe);
    check(ret == -1, "out-of-range FITRIM rejected");
    if (errno == EOPNOTSUPP || errno == ENOTTY) {
        skip("loop does not expose FITRIM");
        goto out;
    }
    check(errno == EINVAL, "FITRIM probe returned expected errno");
    window = mmap(NULL, 2 * sizeof(*window), PROT_READ | PROT_WRITE,
                  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(window != MAP_FAILED && pipe(ready) == 0, "create discard race handshake");
    pid_t parent = getpid();
    gc_pid = fork();
    check(gc_pid >= 0, "start synchronous FITRIM");
    if (!gc_pid) {
        child_lifetime(parent);
        close(ready[0]);
        if (write(ready[1], "t", 1) != 1)
            _exit(2);
        close(ready[1]);
        window[0] = now_ns();
        if (ioctl(root, FITRIM, &trim)) {
            perror("fixture FITRIM");
            _exit(2);
        }
        window[1] = now_ns();
        printf("FITRIM completed_bytes=%" PRIu64 "\n", (uint64_t)trim.len);
        _exit(trim.len ? 0 : 3);
    }
    close(ready[1]);
    char token;
    check(read(ready[0], &token, 1) == 1 && token == 't', "FITRIM worker ready");
    close(ready[0]);
    fd = open_file("discard-reuse", O_RDWR | O_CREAT | O_EXCL | O_DIRECT);
    uint64_t alloc_start = now_ns();
    for (unsigned i = 0; i < 256; i++)
        write_page(fd, i * BS, (i % 251) + 1);
    check(fsync(fd) == 0, "flush data allocated during FITRIM");
    uint64_t alloc_end = now_ns();
    int status;
    check(waitpid(gc_pid, &status, 0) == gc_pid, "join FITRIM worker");
    gc_pid = -1;
    check(WIFEXITED(status) && (WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 3),
          "FITRIM returned successfully");
    for (unsigned i = 0; i < 256; i++)
        read_page(fd, i * BS, (i % 251) + 1);
    struct fiemap *after = read_extents(fd, UINT64_MAX, FIXTURE_EXTENTS);
    bool reused = false;
    for (unsigned i = 0; i < before->fm_mapped_extents; i++) {
        const struct fiemap_extent *old = &before->fm_extents[i];
        for (unsigned j = 0; j < after->fm_mapped_extents; j++) {
            const struct fiemap_extent *new = &after->fm_extents[j];
            if (old->fe_physical < new->fe_physical + new->fe_length &&
                new->fe_physical < old->fe_physical + old->fe_length)
                reused = true;
        }
    }
    free(after);
    close(fd);
    check(unlinkat(root, "discard-reuse", 0) == 0, "remove block reuse fixture");
    if (WEXITSTATUS(status) == 0) {
        pass("synchronous discard completed and replacement data verified");
        if (reused && alloc_start < window[1] && window[0] < alloc_end)
            pass("FIEMAP confirms reuse of freed addresses during the FITRIM workload window");
        else
            skip("did not confirm same-address reuse with overlapping FITRIM; exact data verified");
    } else {
        skip("FITRIM completed with zero reported trimmed bytes");
    }
    check(munmap(window, 2 * sizeof(*window)) == 0, "free discard timings");
out:
    free(before);
    options = saved;
    mount_test(MS_REMOUNT, NULL);
}

#define SAMPLES 1024
struct sample { uint64_t start, end; };

static int sort_ns(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static void summarize(const char *label, const struct sample *samples, unsigned count,
                      size_t bytes)
{
    uint64_t elapsed[SAMPLES], first = UINT64_MAX, last = 0;
    check(count && count <= SAMPLES, "bounded sample count");
    for (unsigned i = 0; i < count; i++) {
        elapsed[i] = samples[i].end - samples[i].start;
        if (samples[i].start < first)
            first = samples[i].start;
        if (samples[i].end > last)
            last = samples[i].end;
    }
    qsort(elapsed, count, sizeof(elapsed[0]), sort_ns);
    printf("metric name=%s ops=%u bytes_per_op=%zu window_ns=%" PRIu64
           " p50_ns=%" PRIu64 " p95_ns=%" PRIu64 " p99_ns=%" PRIu64 " max_ns=%" PRIu64 "\n",
           label, count, bytes, last - first, elapsed[(50 * count + 99) / 100 - 1],
           elapsed[(95 * count + 99) / 100 - 1], elapsed[(99 * count + 99) / 100 - 1],
           elapsed[count - 1]);
}

static void print_file(const char *path)
{
    char line[512];
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    while (fgets(line, sizeof(line), f))
        printf("%s %s", path, line);
    fclose(f);
}

static void disk_stat(const char *label, dev_t device)
{
    char path[128];
    unsigned long long field[7];
    snprintf(path, sizeof(path), "/sys/dev/block/%u:%u/stat", major(device), minor(device));
    FILE *f = fopen(path, "r");
    if (!f) {
        printf("counter %s %u:%u unavailable\n", label, major(device), minor(device));
        return;
    }
    int count = 0;
    while (count < 7 && fscanf(f, "%llu", &field[count]) == 1)
        count++;
    if (count == 7)
        printf("counter %s dev=%u:%u block_writes=%llu sectors_written_512=%llu\n",
               label, major(device), minor(device), field[4], field[6]);
    fclose(f);
}

static void snapshot(const char *phase)
{
    struct stat st;
    struct statfs fs;
    char path[192], line[512], partition[128];
    const char *name = strrchr(dev, '/') + 1;
    printf("snapshot %s timestamp_ns=%" PRIu64 "\n", phase, now_ns());
    disk_stat("backing_mount_block_device", host_device);
    check(fstat(outer, &st) == 0, "get fixture block identity for counters");
    disk_stat("loop_block_device", st.st_rdev);
    if (!mounted)
        return;
    if (!strcmp(phase, "mounted")) {
        FILE *mounts = fopen("/proc/self/mounts", "r");
        if (mounts) {
            while (fgets(line, sizeof(line), mounts))
                if (strstr(line, mnt)) {
                    printf("effective_mount %s", line);
                    break;
                }
            fclose(mounts);
        }
    }
    check(fstatfs(root, &fs) == 0, "read fixture occupancy");
    printf("fixture blocks=%" PRIu64 " free=%" PRIu64 " available=%" PRIu64
           " unit=%ld unusable=%" PRIu64 " dirty_segments=%" PRIu64 "\n",
           (uint64_t)fs.f_blocks, (uint64_t)fs.f_bfree, (uint64_t)fs.f_bavail,
           (long)fs.f_bsize, sys_value("unusable"), sys_value("dirty_segments"));
    snprintf(path, sizeof(path), "/proc/fs/f2fs/%s/iostat_info", name);
    print_file(path);
    snprintf(partition, sizeof(partition), "partition info(%s)", name);
    FILE *f = fopen("/sys/kernel/debug/f2fs/status", "r");
    if (f) {
        bool own = false;
        while (fgets(line, sizeof(line), f)) {
            if (strstr(line, "partition info("))
                own = strstr(line, partition) != NULL;
            if (own && (strstr(line, " calls:") || strstr(line, "Try to move") ||
                        strstr(line, "undiscard:") || strstr(line, "Utilization:")))
                printf("f2fs_status %s", line);
        }
        fclose(f);
    }
}

static void bench_io(int fd, bool write, bool random, size_t bytes,
                     struct sample *samples, unsigned count)
{
    uint32_t state = 0x98201327;
    for (unsigned i = 0; i < count; i++) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        off_t offset = random ? (off_t)(state % 4096) * BS : (off_t)i * bytes;
        samples[i].start = now_ns();
        ssize_t n = write ? pwrite(fd, buffer, bytes, offset) : pread(fd, buffer, bytes, offset);
        samples[i].end = now_ns();
        check(n == (ssize_t)bytes, "complete benchmark I/O");
    }
}

static void small_files(void)
{
    enum { FILES = 64 };
    struct sample create[FILES], modify[FILES], rename_time[FILES], flush[FILES];
    memset(buffer, 0x28, BS);
    for (unsigned i = 0; i < FILES; i++) {
        char name[32], dest[32];
        snprintf(name, sizeof(name), "small-%u", i);
        snprintf(dest, sizeof(dest), "renamed-%u", i);
        create[i].start = now_ns();
        int fd = open_file(name, O_RDWR | O_CREAT | O_EXCL);
        check(write(fd, buffer, BS) == BS, "small file initial write");
        create[i].end = now_ns();
        modify[i].start = now_ns();
        check(pwrite(fd, buffer, BS, 0) == BS, "small file overwrite");
        modify[i].end = now_ns();
        rename_time[i].start = now_ns();
        check(renameat(root, name, root, dest) == 0, "small file rename");
        rename_time[i].end = now_ns();
        flush[i].start = now_ns();
        check(fsync(fd) == 0, "small file fsync");
        flush[i].end = now_ns();
        close(fd);
    }
    summarize("small_create_write", create, FILES, BS);
    summarize("small_modify", modify, FILES, BS);
    summarize("small_rename", rename_time, FILES, 0);
    summarize("small_fsync", flush, FILES, 0);
    for (unsigned i = 0; i < FILES; i++) {
        char name[32];
        snprintf(name, sizeof(name), "renamed-%u", i);
        check(unlinkat(root, name, 0) == 0, "remove small file");
    }
}

static void benchmark_contention(int fd, bool gc)
{
    enum { EVENTS = 32, OPS = 128 };
    struct sample *events = mmap(NULL, EVENTS * sizeof(*events), PROT_READ | PROT_WRITE,
                                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    struct sample samples[OPS], overlap[OPS];
    unsigned matched = 0, completed = 0;
    int ready[2];
    check(events != MAP_FAILED && pipe(ready) == 0, "setup bounded contention phase");
    pid_t parent = getpid();
    gc_pid = fork();
    check(gc_pid >= 0, "start benchmark contender");
    if (!gc_pid) {
        child_lifetime(parent);
        int peer = gc ? -1 : open_file("bench-writeback", O_CREAT | O_EXCL | O_RDWR);
        uint32_t one = 1;
        close(ready[0]);
        if (write(ready[1], "s", 1) != 1)
            _exit(2);
        close(ready[1]);
        for (unsigned i = 0; i < EVENTS; i++) {
            uint64_t start = now_ns();
            if (gc) {
                if (ioctl(root, GC, &one)) {
                    if (errno != EAGAIN && errno != ENODATA && errno != EBUSY)
                        _exit(2);
                    continue;
                }
            } else {
                check(pwrite(peer, buffer, MIB, (off_t)i * MIB) == MIB, "peer writes 1 MiB");
                check(submit_range_writeback(peer, (off_t)i * MIB, MIB) == 0,
                      "peer queues writeback");
                check(fdatasync(peer) == 0, "peer waits for writeback");
            }
            events[i] = (struct sample){ start, now_ns() };
        }
        if (peer >= 0)
            close(peer);
        _exit(0);
    }
    close(ready[1]);
    char token;
    check(read(ready[0], &token, 1) == 1 && token == 's', "contender ready");
    close(ready[0]);
    for (unsigned i = 0; i < OPS; i++) {
        samples[i].start = now_ns();
        if (gc)
            check(pread(fd, buffer, BS, ((i * 619) % 4096) * BS) == BS, "foreground GC read");
        else
            check(pwrite(fd, buffer, BS, (off_t)i * BS) == BS && fsync(fd) == 0,
                  "foreground write and fsync");
        samples[i].end = now_ns();
        if (gc)
            usleep(800);
    }
    int status;
    check(waitpid(gc_pid, &status, 0) == gc_pid, "join benchmark contender");
    gc_pid = -1;
    check(WIFEXITED(status) && !WEXITSTATUS(status), "benchmark contender status");
    for (unsigned j = 0; j < EVENTS; j++)
        completed += events[j].end != 0;
    for (unsigned i = 0; i < OPS; i++) {
        for (unsigned j = 0; j < EVENTS; j++)
            if (events[j].end > samples[i].start && events[j].start < samples[i].end) {
                overlap[matched++] = samples[i];
                break;
            }
    }
    printf("contention kind=%s completed=%u overlapping_foreground_ops=%u\n",
           gc ? "foreground_gc" : "writeback", completed, matched);
    if (matched)
        summarize(gc ? "read_4k_during_successful_gc" : "write_fsync_during_writeback",
                  overlap, matched, BS);
    else
        skip(gc ? "no sampled I/O overlapped successful GC" :
                  "no foreground fsync overlapped the peer writeback window");
    check(munmap(events, EVENTS * sizeof(*events)) == 0, "free contender timing");
    if (!gc)
        check(unlinkat(root, "bench-writeback", 0) == 0, "remove peer file");
}

static void benchmark(void)
{
    struct sample samples[SAMPLES];
    const char *names[] = {"buffered", "direct"};
    uint64_t logical = 0;
    cpu_set_t mask;
    if (sched_getaffinity(0, sizeof(mask), &mask) == 0) {
        printf("context allowed_cpus=");
        for (unsigned i = 0; i < CPU_SETSIZE; i++)
            if (CPU_ISSET(i, &mask))
                printf("%u,", i);
        printf(" start_cpu=%d\n", sched_getcpu());
    }
    snapshot("before-mount");
    mount_test(0, NULL);
    iostat_enable();
    snapshot("mounted");
    int fd = open_file("bench-data", O_RDWR | O_CREAT | O_EXCL | O_DIRECT);
    memset(buffer, 0x59, MIB);
    for (unsigned i = 0; i < 16; i++)
        check(pwrite(fd, buffer, MIB, (off_t)i * MIB) == MIB, "seed deterministic benchmark file");
    check(fsync(fd) == 0, "flush deterministic seed");
    close(fd);
    for (unsigned i = 0; i < 2; i++) {
        fd = open_file("bench-data", O_RDWR | (i ? O_DIRECT : 0));
        for (unsigned write = 0; write < 2; write++) {
            char label[80];
            snprintf(label, sizeof(label), "%s_random_4k_%s", names[i], write ? "write" : "read");
            bench_io(fd, write, true, BS, samples, SAMPLES);
            summarize(label, samples, SAMPLES, BS);
            snprintf(label, sizeof(label), "%s_seq_128k_%s", names[i], write ? "write" : "read");
            bench_io(fd, write, false, 128 * 1024, samples, 128);
            summarize(label, samples, 128, 128 * 1024);
            if (write)
                logical += SAMPLES * BS + 128 * 128 * 1024;
        }
        uint64_t start = now_ns();
        check(fsync(fd) == 0, "flush benchmark data");
        printf("timing %s_batch_fsync ns=%" PRIu64 "\n", names[i], now_ns() - start);
        close(fd);
    }
    printf("workload logical_bytes_requested_by_measured_random_seq_writes=%" PRIu64 "\n", logical);
    small_files();
    fd = open_file("bench-data", O_RDWR);
    benchmark_contention(fd, false);
    close(fd);
    fd = open_file("bench-data", O_RDWR | O_DIRECT);
    for (unsigned i = 0; i < 12; i++) {
        write_page(fd, i * BS, 0x59);
        samples[i].start = now_ns();
        check(ioctl(root, CP) == 0, "explicit benchmark checkpoint");
        samples[i].end = now_ns();
    }
    summarize("dirty_explicit_checkpoint", samples, 12, 0);
    snapshot("steady-state");

    int frag = open_file("bench-fragment", O_RDWR | O_CREAT | O_EXCL | O_DIRECT);
    seed_gc_file(frag, 40);
    int fill = open_file("bench-fill", O_RDWR | O_CREAT | O_EXCL | O_DIRECT);
    unsigned allocations = 0;
    unsigned target_mib = 264;
    memset(buffer, 0x15, MIB);
    for (; allocations < target_mib; allocations++) {
        struct statfs fs;
        check(fstatfs(root, &fs) == 0, "monitor low-space fixture");
        if (fs.f_bavail < 8192)
            break;
        samples[allocations].start = now_ns();
        ssize_t n = pwrite(fill, buffer, MIB, (off_t)allocations * MIB);
        samples[allocations].end = now_ns();
        if (n < MIB && (n >= 0 || errno == ENOSPC))
            break;
        check(n == MIB, "fragmented file allocation");
    }
    if (allocations)
        summarize("fragmented_low_space_allocating_write", samples, allocations, MIB);
    else
        skip("no complete allocation sample in the low-space phase");
    uint64_t flush_start = now_ns();
    check(fsync(fill) == 0, "flush low-space fixture");
    printf("timing fragmented_low_space_fsync ns=%" PRIu64 "\n", now_ns() - flush_start);
    snapshot("fragmented-low-space");
    benchmark_contention(fd, true);
    close(fd);
    close(fill);
    close(frag);
    check(unlinkat(root, "bench-fill", 0) == 0 && unlinkat(root, "bench-fragment", 0) == 0,
          "free measured fragment and filler files");
    check(ioctl(root, CP) == 0, "publish reclaim and discard work");
    snapshot("discard-after-checkpoint");
    for (unsigned i = 0; i < 3; i++) {
        sleep(1);
        snapshot("discard-drain-sample");
    }

    backing(true, 0x4c);
    int pinned = open_file("per_boot/zram_swap", O_RDWR);
    char nested[64];
    int loop = attach(pinned, true, nested);
    memset(buffer, 0x4c, BS);
    bench_io(loop, true, true, BS, samples, 256);
    summarize("pinned_sparse_nested_loop_write_4k", samples, 256, BS);
    bench_io(loop, false, true, BS, samples, 256);
    summarize("pinned_sparse_nested_loop_read_4k", samples, 256, BS);
    check(fsync(loop) == 0, "drain nested loop");
    close(loop);
    close(pinned);
    snapshot("before-unmount");
    unmount_test();
    snapshot("after-unmount");
    pass("bounded loop-backed benchmark completed");
}

static void offline_fsck(void)
{
    stage = "fsck";
    if (access("/system/bin/fsck.f2fs", X_OK)) {
        skip("offline fsck.f2fs is missing");
    } else {
        check(!mounted, "check only the unmounted fixture");

        int fd = open(dev, O_RDWR | O_CLOEXEC);
        check(fd >= 0, "open unmounted fixture for cache flush");
        check(fsync(fd) == 0, "synchronize fixture block device");
        check(ioctl(fd, BLKFLSBUF) == 0,
              "invalidate stale buffered loop cache before fsck");
        close(fd);

        dump_checkpoint(0);

        char *fsck[] = { "/system/bin/fsck.f2fs", "--dry-run",
                         "--no-kernel-check", dev, NULL };
        int fsck_rc = tool_status(fsck);
        printf("FSCK diagnostic: exit_status=%d\n", fsck_rc);
        if (fsck_rc == 64) {
            skip("Samsung fsck returned 64, also observed on a pristine image; inspect consistency report");
        } else {
            check(fsck_rc == 0,
                  "offline dry-run fsck of the re-enabled fixture");
            pass("offline dry-run fsck completed");
        }
    }
}

static void correctness(void)
{
    stage = "enabled";
    mount_test(0, NULL);
    mode(false);
    iostat_enable();
    state(0x21, true);
    backing(true, 0x31);
    stage = "sparse-extension";
    exact_sparse_dio();
    stage = "range-gc";
    gc_races();
    stage = "pin-gc";
    pin_gc_race();
    stage = "discard-reuse";
    discard_reuse();
    stage = "fsync-race";
    fsync_race(32);
    stage = "quota-orphan";
    quota_orphan();
    check(ioctl(root, CP) == 0 && fixture_syncfs(root) == 0, "ordinary checkpoint");
    pass("normal checkpoint and exclusive filesystem operation");

    stage = "rollback";
    mount_test(MS_REMOUNT, "checkpoint=disable:100%");
    mode(true);
    unmount_test();
    struct checkpoint retained = dump_checkpoint(1);
    mount_test(0, "checkpoint=disable:100%");
    mode(true);
    iostat_enable();
    errno = 0;
    check(ioctl(root, CP) < 0 && errno == EINVAL, "explicit checkpoint denied while paused");
    state(0x22, true);
    int fd = open_file("discard-me", O_RDWR | O_CREAT);
    write_page(fd, 0, 0x12);
    close(fd);
    int old = open_file("per_boot/zram_swap", O_RDWR | O_DIRECT);
    write_page(old, 3 * BS, 0x71);
    check(fixture_syncfs(root) == 0, "flush overwrite attempt against retained backing");
    read_page(old, 3 * BS, 0x71);
    close(old);
    check(unlinkat(root, "per_boot/zram_swap", 0) == 0, "unlink old pinned backing during pause");
    backing(true, 0x32);
    gc_races();
    struct fstrim_range trim = { .len = UINT64_MAX, .minlen = BS };
    check(ioctl(root, FITRIM, &trim) < 0 &&
          (errno == EINVAL || errno == EOPNOTSUPP || errno == ENOTTY), "FITRIM rejected while paused");
    if (errno == EINVAL)
        pass("FITRIM rejected on retained checkpoint");
    else
        skip("cannot exercise paused FITRIM on this loop");
    check(fixture_syncfs(root) == 0, "sync while paused");
    unmount_test();
    struct checkpoint after_pause = dump_checkpoint(1);
    check(same_checkpoint(&retained, &after_pause), "paused GC and allocation did not replace checkpoint");
    mount_test(MS_RDONLY, NULL);
    mode(true);
    state(0x21, false);
    absent("discard-me");
    unmount_test();
    mount_test(0, "checkpoint=enable");
    mode(false);
    backing(false, 0x31);
    pass("exact rollback and reattachment of original sparse backing");

    stage = "enable-and-persist";
    mount_test(MS_REMOUNT, "checkpoint=disable:65536");
    mode(true);
    state(0x23, true);
    struct quota commit_before = {0}, commit_after = {0};
    check(get_quota(&commit_before), "read user quota before resume");
    int qfile = open_file("committed-quota", O_RDWR | O_CREAT | O_EXCL);
    check(fchown(qfile, TEST_UID, TEST_UID) == 0, "set committed quota identity");
    write_page(qfile, 0, 0x35);
    close(qfile);
    mount_test(MS_REMOUNT, "checkpoint=enable");
    mode(false);
    unmount_test();
    mount_test(0, NULL);
    state(0x23, false);
    check(get_quota(&commit_after) && commit_after.inodes == commit_before.inodes + 1 &&
          commit_after.space == commit_before.space + BS, "journaled quota persisted across resume");
    qfile = open_file("committed-quota", O_RDONLY);
    read_page(qfile, 0, 0x35);
    close(qfile);
    pass("quota counters and contents survived resume");
    mount_test(MS_REMOUNT, "checkpoint=disable:100%");
    mode(true);
    errno = 0;
    check(mount_try(MS_REMOUNT | MS_RDONLY, "checkpoint=enable") != 0,
          "read-only transition fails without committing");
    mode(true);
    check(mount_try(MS_REMOUNT, "checkpoint=disable:101%") != 0, "invalid cap is rejected");
    mode(true);
    state(0x24, true);
    mount_test(MS_REMOUNT, "checkpoint=enable");
    mode(false);
    unmount_test();
    mount_test(0, NULL);
    state(0x24, false);
    pass("repeated transitions, rejected operations and exact committed contents");

    stage = "pressure";
    mount_test(MS_REMOUNT, "checkpoint=disable:100%");
    iostat_enable();
    check(unlinkat(root, "per_boot/zram_swap", 0) == 0, "replace test backing");
    backing(true, 0x33);
    pressure();
    mount_test(MS_REMOUNT, "checkpoint=enable");
    mode(false);
    unmount_test();
    mount_test(0, NULL);
    state(0x24, false);
    backing(false, 0x33);
    absent("fill");
    unmount_test();
    dump_checkpoint(0);
    offline_fsck();
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc == 3 && !strcmp(argv[1], "inspect")) {
        struct checkpoint cp;
        check(posix_memalign(&buffer, BS, BS) == 0, "allocate aligned checkpoint buffer");
        int fd = open(argv[2], O_RDONLY | O_DIRECT | O_CLOEXEC | O_NOFOLLOW);
        check(fd >= 0 && read_checkpoint(fd, buffer, "image O_DIRECT", &cp),
              "read validated checkpoint from an offline image");
        close(fd);
        free(buffer);
        return 0;
    }

    check(argc == 4 && geteuid() == 0, "usage: f2fs-session correctness|features|benchmark|stress WORK COMPAT");
    const char *suite = argv[1];
    bool features = !strcmp(suite, "features"), stress = !strcmp(suite, "stress");
    benchmarking = !strcmp(suite, "benchmark");
    check(features || stress || benchmarking || !strcmp(suite, "correctness"), "known suite");
    if (benchmarking)
        options = bench_options;
    check(snprintf(mnt, sizeof(mnt), "%s/mnt", argv[2]) < (int)sizeof(mnt) &&
          snprintf(image, sizeof(image), "%s/volume.img", argv[2]) < (int)sizeof(image) &&
          snprintf(compat_bin, sizeof(compat_bin), "%s", argv[3]) < (int)sizeof(compat_bin),
          "fixture paths");
    struct statfs stage_fs;
    struct stat dir;
    check(lstat(argv[2], &dir) == 0 && S_ISDIR(dir.st_mode) && dir.st_uid == geteuid() &&
          (dir.st_mode & 077) == 0, "own a private scratch directory");
    check(statfs(argv[2], &stage_fs) == 0 && stage_fs.f_bsize > 0 &&
          (uint64_t)stage_fs.f_bavail * stage_fs.f_bsize >= 1024ULL * MIB,
          "scratch staging needs at least 1 GiB available");
    host_device = dir.st_dev;
    check(mkdir(mnt, 0700) == 0, "mkdir new mountpoint");
    int img = open(image, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    check(img >= 0 && ftruncate(img, 384 * MIB) == 0, "create new 384 MiB sparse image");
    check(posix_memalign(&buffer, BS, MIB) == 0 && atexit(cleanup) == 0, "test buffer and cleanup");
    outer = attach(img, false, dev);
    close(img);
    printf("Fixture device %s mounted only at %s\n", dev, mnt);
    char *format = features ? "quota,extra_attr,project_quota,sb_checksum" :
                   benchmarking ? "quota,extra_attr" : "quota,extra_attr,project_quota";
    char *mkfs[] = { "/system/bin/make_f2fs", "-f", "-t", "0", "-O", format, dev, NULL };
    check(child(mkfs), "format the newly created fixture");

    if (features) {
        superblock_features();
        stage = "project";
        mount_test(0, NULL);
        project_recovery();
        stage = "capped-admission";
        cap_rejection();
        unmount_test();
        offline_fsck();
    } else if (benchmarking) {
        stage = "benchmark";
        benchmark();
    } else if (stress) {
        stage = "extended-stress";
        mount_test(0, NULL);
        for (unsigned i = 0; i < 3; i++) {
            gc_races();
            pin_gc_race();
            fsync_race(64);
            discard_reuse();
        }
        unmount_test();
        offline_fsck();
    } else {
        correctness();
    }
    printf("RESULT %s PASS, %u skips\n", suite, skips);
    return 0;
}
