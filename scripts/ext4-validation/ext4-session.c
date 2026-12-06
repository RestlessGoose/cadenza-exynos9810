// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <linux/magic.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define MIB (1024 * 1024)
#define IMAGE_SIZE (128 * MIB)
#define ALIGN 4096
#define SKIP 77
#define QUOTA_ID 41001
#define QUOTA_PROJECT 41002
#define MOUNT_FLAGS (MS_NOATIME | MS_NOSUID | MS_NODEV)

static int image_fd = -1, loop_fd = -1;
static bool attached, mounted, cleaned;
static char image[PATH_MAX], target[PATH_MAX], device[64];
static struct stat image_id, loop_id;
static const char *options;
static atomic_bool workers_running;

static void require(bool ok, const char *check)
{
	if (!ok) {
		fprintf(stderr, "FAIL %s (errno=%d %s)\n", check, errno,
			strerror(errno));
		if (atomic_load(&workers_running))
			_exit(1);
		exit(1);
	}
}

static bool unsupported(int error)
{
	return error == EOPNOTSUPP || error == ENOTTY || error == ENOSYS;
}

static bool image_matches(void)
{
	struct stat st;

	return !lstat(image, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
	       st.st_dev == image_id.st_dev && st.st_ino == image_id.st_ino &&
	       st.st_size == IMAGE_SIZE;
}

static bool loop_matches(void)
{
	struct loop_info64 li = {0};
	struct stat st;

	return loop_fd >= 0 && !lstat(device, &st) && S_ISBLK(st.st_mode) &&
	       st.st_rdev == loop_id.st_rdev && image_matches() &&
	       ioctl(loop_fd, LOOP_GET_STATUS64, &li) == 0 &&
	       li.lo_inode == (uint64_t)image_id.st_ino &&
	       li.lo_device == (uint64_t)image_id.st_dev &&
	       !li.lo_offset && !li.lo_sizelimit;
}

static bool mount_matches(void)
{
	struct stat st;
	struct statfs fs;

	return loop_matches() && !stat(target, &st) && st.st_dev == loop_id.st_rdev &&
	       !statfs(target, &fs) && fs.f_type == EXT4_SUPER_MAGIC;
}

static bool wait_for_detach(void)
{
	char attr[96];

	snprintf(attr, sizeof(attr), "/sys/dev/block/7:%u/loop/backing_file",
		 minor(loop_id.st_rdev));
	for (int tries = 0; tries < 40; tries++) {
		if (access(attr, F_OK))
			return errno == ENOENT;
		usleep(50000);
	}
	return false;
}

static bool detach_image(bool invalidate)
{
	bool ok = true, verify_detach = attached;

	if (chdir("/"))
		return false;
	if (mounted) {
		if (!mount_matches() || umount2(target, 0))
			return false;
		mounted = false;
	}
	if (attached) {
		if (!loop_matches())
			return false;
		if (invalidate && (fsync(loop_fd) || ioctl(loop_fd, BLKFLSBUF, 0)))
			ok = false;
		if (!loop_matches() || ioctl(loop_fd, LOOP_CLR_FD, 0))
			return false;
		attached = false;
	}
	if (loop_fd >= 0) {
		close(loop_fd);
		loop_fd = -1;
	}
	return (!verify_detach || wait_for_detach()) && ok;
}

static void cleanup(void)
{
	if (!cleaned && !detach_image(true))
		fprintf(stderr, "FAIL cleanup could not verify unmount, invalidation or detach\n");
	if (image_fd >= 0)
		close(image_fd);
}

static const char *system_tool(const char *first, const char *second)
{
	if (!access(first, X_OK))
		return first;
	if (!access(second, X_OK))
		return second;
	return NULL;
}

/* No shell expansion. A timed-out parent must not leave a tool alive. */
static int command(char *const args[])
{
	int status;
	pid_t result, parent = getpid(), child = fork();

	require(child >= 0, "fork tool");
	if (!child) {
		if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
			_exit(125);
		execv(args[0], args);
		perror(args[0]);
		_exit(126);
	}
	do {
		result = waitpid(child, &status, 0);
	} while (result < 0 && errno == EINTR);
	require(result == child, "wait for tool");
	return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void format_image(const char *tool, unsigned int blocksize, bool quota)
{
	char bs[16], features[192];
	int status;

	snprintf(bs, sizeof(bs), "%u", blocksize);
	snprintf(features, sizeof(features),
		 "none,has_journal,extent,filetype,dir_index,ext_attr,sparse_super,"
		 "large_file,huge_file,flex_bg,metadata_csum,extra_isize%s",
		 quota ? ",quota,project" : "");
	char *args[] = {
		(char *)tool, "-F", "-t", "ext4", "-b", bs, "-I", "256",
		"-O", features, "-J", "size=4", "-m", "0", "-E",
		quota ? "lazy_itable_init=0,lazy_journal_init=0,nodiscard,quotatype=usrquota:grpquota:prjquota"
		      : "lazy_itable_init=0,lazy_journal_init=0,nodiscard",
		image, NULL,
	};

	require(image_matches(), "verify regular file before mke2fs");
	status = command(args);
	printf("mke2fs exit %d\n", status);
	require(status == 0 && image_matches(), "format owned regular image");
}

static void attach_image(void)
{
	const char *ctl_path = "/dev/loop-control";
	int ctl = open(ctl_path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	int index;

	if (ctl < 0) {
		ctl_path = "/dev/block/loop-control";
		ctl = open(ctl_path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	}
	require(ctl >= 0, "open loop-control");
	struct stat ctl_id;
	require(!fstat(ctl, &ctl_id) && S_ISCHR(ctl_id.st_mode) &&
		major(ctl_id.st_rdev) == 10 && minor(ctl_id.st_rdev) == 237,
		"verify loop-control device identity");
	index = ioctl(ctl, LOOP_CTL_GET_FREE);
	close(ctl);
	require(index >= 0, "find unused loop");
	/* Android ueventd may create the node after LOOP_CTL_GET_FREE returns. */
	for (int tries = 0; tries < 100; tries++) {
		snprintf(device, sizeof(device), "/dev/block/loop%d", index);
		loop_fd = open(device, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
		if (loop_fd >= 0)
			break;
		if (errno != ENOENT)
			break;
		snprintf(device, sizeof(device), "/dev/loop%d", index);
		loop_fd = open(device, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
		if (loop_fd >= 0 || errno != ENOENT)
			break;
		usleep(50000);
	}
	require(loop_fd >= 0 && !fstat(loop_fd, &loop_id) &&
		S_ISBLK(loop_id.st_mode) && major(loop_id.st_rdev) == 7 &&
		minor(loop_id.st_rdev) == (unsigned int)index, "verify loop device node");
	struct loop_info64 li = {0};

	require(ioctl(loop_fd, LOOP_GET_STATUS64, &li) < 0 && errno == ENXIO,
		"loop is unbound");
	require(ioctl(loop_fd, LOOP_SET_FD, image_fd) == 0, "bind disposable image");
	attached = true;
	require(loop_matches(), "verify bound loop backing inode");
	require(!ioctl(loop_fd, LOOP_GET_STATUS64, &li), "read owned loop status");
	li.lo_flags |= LO_FLAGS_AUTOCLEAR;
	require(!ioctl(loop_fd, LOOP_SET_STATUS64, &li) && loop_matches() &&
		!ioctl(loop_fd, LOOP_GET_STATUS64, &li) &&
		(li.lo_flags & LO_FLAGS_AUTOCLEAR), "arm owned loop autoclear");
	printf("Owned fixture %s -> %s\n", image, device);
}

static void mount_image(unsigned long flags)
{
	require(loop_matches(), "verify loop before mount");
	require(!mount(device, target, "ext4", MOUNT_FLAGS | flags, options),
		"mount owned EXT4");
	mounted = true;
	require(mount_matches() && !chdir(target), "verify EXT4 mount and enter it");
}

static void remount_image(bool readonly)
{
	struct statvfs fs;
	require(mount_matches(), "verify EXT4 before remount");
	require(!mount(NULL, target, NULL, MOUNT_FLAGS | MS_REMOUNT |
		       (readonly ? MS_RDONLY : 0), options), "remount owned EXT4");
	require(mount_matches() && !statvfs(target, &fs) &&
		!!(fs.f_flag & ST_RDONLY) == readonly, "verify remount mode");
}

static void unmount_image(void)
{
	require(!chdir("/") && mounted && mount_matches() && !umount2(target, 0),
		"unmount owned EXT4");
	mounted = false;
}

static int new_file(const char *path)
{
	int fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
	require(fd >= 0, path);
	return fd;
}

static int old_file(const char *path, int flags)
{
	int fd = open(path, flags | O_CLOEXEC | O_NOFOLLOW);
	require(fd >= 0, path);
	return fd;
}

static void transfer_all(int fd, void *buf, size_t size, off_t off, bool write)
{
	size_t done = 0;
	while (done < size) {
		ssize_t n = write ? pwrite(fd, (char *)buf + done, size - done, off + done)
				  : pread(fd, (char *)buf + done, size - done, off + done);
		if (n < 0 && errno == EINTR)
			continue;
		require(n > 0, write ? "write complete range" : "read complete range");
		done += (size_t)n;
	}
}

/* Vary bytes within a page and by both caller seed and file offset. */
static unsigned char pattern(unsigned int seed, uint64_t position)
{
	return (seed + position * 17 + (position >> 7) * 3 + (position >> 12) * 29) & 255;
}

static void content_from(int fd, off_t off, size_t len, off_t origin,
			 unsigned int seed, bool write, bool zeros)
{
	_Alignas(ALIGN) unsigned char buf[ALIGN];
	for (size_t done = 0; done < len; ) {
		size_t span = len - done < sizeof(buf) ? len - done : sizeof(buf);
		if (!write)
			transfer_all(fd, buf, span, off + done, false);
		for (size_t i = 0; i < span; i++) {
			unsigned char expected = zeros ? 0 : pattern(seed, origin + done + i);
			if (write)
				buf[i] = expected;
			else
				require(buf[i] == expected, "exact data or hole content");
		}
		if (write)
			transfer_all(fd, buf, span, off + done, true);
		done += span;
	}
}

static void content(int fd, off_t off, size_t len, unsigned int seed,
		    bool write, bool zeros)
{
	content_from(fd, off, len, off, seed, write, zeros);
}

static void file_size(int fd, off_t size)
{
	struct stat st;
	require(!fstat(fd, &st) && st.st_size == size, "exact file size");
}

static void sync_dir(const char *path)
{
	int fd = old_file(path, O_RDONLY | O_DIRECTORY);
	require(!fsync(fd), "directory fsync");
	close(fd);
}

static void io_suite(void)
{
	int fd = new_file("buffered");
	content(fd, 0, ALIGN, 3, true, false);
	content(fd, 4 * ALIGN, ALIGN, 3, true, false);
	require(!fdatasync(fd), "buffered fdatasync");
	close(fd);
	require(!mkdir("src", 0700) && !mkdir("dst", 0700), "create directories");
	fd = new_file("src/before");
	content(fd, 0, ALIGN, 9, true, false);
	require(!fsync(fd), "file fsync before rename");
	close(fd);
	sync_dir("src");
	require(!rename("src/before", "dst/after"), "rename across directories");
	sync_dir("src");
	sync_dir("dst");
	sync_dir(".");

	fd = new_file("direct");
	close(fd);
	fd = open("direct", O_RDWR | O_DIRECT | O_CLOEXEC | O_NOFOLLOW);
	bool dio = fd >= 0;
	if (dio) {
		content(fd, 2 * ALIGN, 2 * ALIGN, 29, true, false);
		require(!fsync(fd), "direct write fsync");
		content(fd, 0, 2 * ALIGN, 0, false, true);
		content(fd, 2 * ALIGN, 2 * ALIGN, 29, false, false);
		close(fd);
	} else {
		require(unsupported(errno) || errno == EINVAL, "open O_DIRECT");
		puts("SKIP direct I/O open unsupported");
	}

	remount_image(true);
	require(open("readonly-probe", O_CREAT | O_WRONLY | O_CLOEXEC, 0600) < 0 &&
		errno == EROFS, "read-only write rejected");
	remount_image(false);
	unmount_image();
	mount_image(0);

	fd = old_file("buffered", O_RDONLY);
	file_size(fd, 5 * ALIGN);
	content(fd, 0, ALIGN, 3, false, false);
	content(fd, ALIGN, 3 * ALIGN, 0, false, true);
	content(fd, 4 * ALIGN, ALIGN, 3, false, false);
	close(fd);
	require(access("src/before", F_OK) < 0 && errno == ENOENT, "old name absent");
	fd = old_file("dst/after", O_RDONLY);
	content(fd, 0, ALIGN, 9, false, false);
	close(fd);
	if (dio) {
		fd = old_file("direct", O_RDONLY | O_DIRECT);
		file_size(fd, 4 * ALIGN);
		content(fd, 0, 2 * ALIGN, 0, false, true);
		content(fd, 2 * ALIGN, 2 * ALIGN, 29, false, false);
		close(fd);
	}
	puts("PASS clean file and directory persistence and exact buffered data");
}

struct move_extent {
	uint32_t reserved, donor_fd;
	uint64_t orig_start, donor_start, len, moved_len;
};

#define EXT4_IOC_MOVE_EXT _IOWR('f', 15, struct move_extent)

static void ranges_suite(void)
{
	int fd = new_file("ranges");
	require(!fallocate(fd, 0, 0, 8 * ALIGN), "preallocate unwritten extents");
	content(fd, 0, 8 * ALIGN, 0, false, true);
	content(fd, ALIGN, 6 * ALIGN, 42, true, false);
	require(!fsync(fd), "sync unwritten conversion");
	require(!fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
			   2 * ALIGN, ALIGN), "hole punch");
	require(!fallocate(fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE,
			   4 * ALIGN, ALIGN), "zero range");
	content(fd, ALIGN, ALIGN, 42, false, false);
	content(fd, 2 * ALIGN, ALIGN, 0, false, true);
	content(fd, 3 * ALIGN, ALIGN, 42, false, false);
	content(fd, 4 * ALIGN, ALIGN, 0, false, true);
	content(fd, 5 * ALIGN, 2 * ALIGN, 42, false, false);
	require(!ftruncate(fd, 6 * ALIGN + 17) && !ftruncate(fd, 8 * ALIGN),
		"truncate and re-extend");
	content(fd, 6 * ALIGN, 17, 42, false, false);
	content(fd, 6 * ALIGN + 17, 2 * ALIGN - 17, 0, false, true);
	close(fd);

	fd = new_file("shift");
	content(fd, 0, 4 * ALIGN, 12, true, false);
	if (fallocate(fd, FALLOC_FL_INSERT_RANGE, ALIGN, ALIGN)) {
		require(unsupported(errno), "insert range");
		puts("SKIP insert range unsupported");
	} else {
		file_size(fd, 5 * ALIGN);
		content(fd, 0, ALIGN, 12, false, false);
		content(fd, ALIGN, ALIGN, 0, false, true);
		content_from(fd, 2 * ALIGN, 3 * ALIGN, ALIGN, 12, false, false);
	}
	if (fallocate(fd, FALLOC_FL_COLLAPSE_RANGE, ALIGN, ALIGN)) {
		require(unsupported(errno), "collapse range");
		puts("SKIP collapse range unsupported");
	} else {
		struct stat st;
		require(!fstat(fd, &st), "collapsed size");
		if (st.st_size == 4 * ALIGN)
			content(fd, 0, 4 * ALIGN, 12, false, false);
		else {
			require(st.st_size == 3 * ALIGN, "valid collapsed length");
			content(fd, 0, ALIGN, 12, false, false);
			content_from(fd, ALIGN, 2 * ALIGN, 2 * ALIGN, 12, false, false);
		}
	}
	close(fd);

	fd = new_file("original");
	int donor = new_file("donor");
	struct move_extent move = {.donor_fd = donor, .len = 16};
	content(fd, 0, 16 * ALIGN, 62, true, false);
	require(!fsync(fd) && !fallocate(donor, 0, 0, 16 * ALIGN), "prepare move extents");
	if (ioctl(fd, EXT4_IOC_MOVE_EXT, &move)) {
		require(unsupported(errno), "move extents");
		puts("SKIP move extent unsupported");
	} else {
		require(move.moved_len == move.len, "full move length");
		puts("PASS move extent full length");
	}
	require(!fsync(fd), "sync original after extent move");
	content(fd, 0, 16 * ALIGN, 62, false, false);
	close(donor);
	close(fd);

	unmount_image();
	mount_image(0);
	fd = old_file("original", O_RDONLY);
	content(fd, 0, 16 * ALIGN, 62, false, false);
	close(fd);
	fd = old_file("ranges", O_RDONLY);
	content(fd, 2 * ALIGN, ALIGN, 0, false, true);
	content(fd, 3 * ALIGN, ALIGN, 42, false, false);
	content(fd, 4 * ALIGN, ALIGN, 0, false, true);
	close(fd);
	puts("PASS extent operations and clean remount verification");
}

#define WRITERS 3
#define ROUNDS 100
static pthread_barrier_t start_writers;

static void *writer(void *arg)
{
	unsigned int index = (uintptr_t)arg;
	char path[32], temporary[32], renamed[32];

	snprintf(path, sizeof(path), "writer-%u", index);
	snprintf(temporary, sizeof(temporary), "tmp-%u", index);
	snprintf(renamed, sizeof(renamed), "renamed-%u", index);
	int fd = new_file(path);
	int barrier = pthread_barrier_wait(&start_writers);

	require(barrier == 0 || barrier == PTHREAD_BARRIER_SERIAL_THREAD,
		"start concurrent writeback");
	for (int i = 0; i < ROUNDS; i++) {
		content(fd, i * 4 * ALIGN, 4 * ALIGN, index, true, false);
		require(!(i % 2 ? fsync(fd) : fdatasync(fd)), "concurrent fsync/fdatasync");
		int entry = new_file(temporary);
		content(entry, 0, ALIGN, index + i, true, false);
		require(!fdatasync(entry), "sync allocated temporary file");
		close(entry);
		require(!rename(temporary, renamed) && !unlink(renamed), "concurrent rename and free");
	}
	close(fd);
	return NULL;
}

static void stress_suite(void)
{
	pthread_t threads[WRITERS];
	require(!pthread_barrier_init(&start_writers, NULL, WRITERS), "initialize writer barrier");
	atomic_store(&workers_running, true);
	for (uintptr_t i = 0; i < WRITERS; i++)
		require(!pthread_create(&threads[i], NULL, writer, (void *)i), "start writer");
	for (unsigned int i = 0; i < WRITERS; i++)
		require(!pthread_join(threads[i], NULL), "join writer");
	atomic_store(&workers_running, false);
	pthread_barrier_destroy(&start_writers);
	sync_dir(".");
	unmount_image();
	mount_image(0);
	for (unsigned int i = 0; i < WRITERS; i++) {
		char path[32];
		snprintf(path, sizeof(path), "writer-%u", i);
		int fd = old_file(path, O_RDONLY);
		file_size(fd, ROUNDS * 4 * ALIGN);
		content(fd, 0, ROUNDS * 4 * ALIGN, i, false, false);
		close(fd);
	}
	puts("PASS concurrent metadata churn, allocating writeback and fsync/fdatasync");
}

static void pressure_suite(void)
{
	int guard = new_file("pressure-guard");
	int fill = new_file("fill");
	bool enospc = false;

	content(guard, 0, ALIGN, 83, true, false);
	require(!fsync(guard), "commit ENOSPC guard");
	for (off_t offset = 0; offset < IMAGE_SIZE + MIB; offset += MIB) {
		if (fallocate(fill, 0, offset, MIB)) {
			require(errno == ENOSPC, "bounded ENOSPC reported");
			printf("ENOSPC after %" PRId64 " bytes preallocated\n", (int64_t)offset);
			enospc = true;
			break;
		}
		require(!fdatasync(fill), "writeback under allocation pressure");
	}
	require(enospc, "allocation must stop within image capacity");
	content(guard, 0, ALIGN, 83, false, false);
	close(fill);
	require(!unlink("fill") && !fsync(guard), "free pressure allocation");
	close(guard);
	fill = new_file("post-pressure");
	require(!fallocate(fill, 0, 0, MIB), "allocate again after releasing pressure");
	close(fill);
	puts("PASS bounded ENOSPC and allocation recovery");
}

struct quota_record {
	uint64_t bhard, bsoft, space, ihard, isoft, inodes, btime, itime;
	uint32_t valid;
};

static void quotas(struct quota_record *records)
{
	for (unsigned int type = 0; type < 3; type++) {
		unsigned int id = type == 2 ? QUOTA_PROJECT : QUOTA_ID;
		require(loop_matches(), "verify loop before quota query");
		require(!syscall(SYS_quotactl, (0x800007U << 8) | type, device, id,
				 &records[type]), "read user, group or project quota");
		printf("quota[%u] id %u space %" PRIu64 " inodes %" PRIu64 "\n",
		       type, id, records[type].space, records[type].inodes);
	}
}

static void quota_suite(void)
{
	struct quota_record before[3] = {0}, charged[3] = {0}, after[3] = {0};
	struct fsxattr attr;
	require(!mkdir("project", 0700), "create project directory");
	int dir = old_file("project", O_RDONLY | O_DIRECTORY);
	require(!ioctl(dir, FS_IOC_FSGETXATTR, &attr), "get ext4 project flags");
	attr.fsx_projid = QUOTA_PROJECT;
	attr.fsx_xflags |= FS_XFLAG_PROJINHERIT;
	require(!ioctl(dir, FS_IOC_FSSETXATTR, &attr) && !fsync(dir), "set project inheritance");
	sync_dir(".");
	quotas(before);
	int fd = new_file("project/charged");
	require(!fchown(fd, QUOTA_ID, QUOTA_ID) &&
		!ioctl(fd, FS_IOC_FSGETXATTR, &attr) &&
		attr.fsx_projid == QUOTA_PROJECT, "charge new file to inherited project");
	content(fd, 0, MIB, 54, true, false);
	require(!fsync(fd) && !fsync(dir), "sync charged data and quota metadata");
	quotas(charged);
	for (unsigned int i = 0; i < 3; i++)
		require(charged[i].space == before[i].space + MIB &&
			charged[i].inodes == before[i].inodes + 1, "exact quota charge");
	close(fd);
	close(dir);
	remount_image(true);
	remount_image(false);
	quotas(after);
	for (unsigned int i = 0; i < 3; i++)
		require(after[i].space == charged[i].space &&
			after[i].inodes == charged[i].inodes, "quota resumed after remount");
	unmount_image();
	mount_image(0);
	quotas(after);
	for (unsigned int i = 0; i < 3; i++)
		require(after[i].space == charged[i].space &&
			after[i].inodes == charged[i].inodes, "persistent quota charge");
	fd = old_file("project/charged", O_RDONLY);
	content(fd, 0, MIB, 54, false, false);
	close(fd);
	require(!unlink("project/charged"), "unlink charged file");
	sync_dir("project");
	quotas(after);
	for (unsigned int i = 0; i < 3; i++)
		require(after[i].space == before[i].space &&
			after[i].inodes == before[i].inodes, "exact quota release");
	puts("PASS user/group/project charge, remount, persistence and release");
}

static uint64_t physical_start(int fd, uint64_t *length)
{
	struct fiemap *map = calloc(1, sizeof(*map) + sizeof(struct fiemap_extent));
	uint64_t physical;

	require(map != NULL, "allocate FIEMAP query");
	map->fm_length = UINT64_MAX;
	map->fm_flags = FIEMAP_FLAG_SYNC;
	map->fm_extent_count = 1;
	require(!ioctl(fd, FS_IOC_FIEMAP, map) && map->fm_mapped_extents == 1 &&
		map->fm_extents[0].fe_logical == 0 && map->fm_extents[0].fe_length >= ALIGN &&
		!(map->fm_extents[0].fe_flags & (FIEMAP_EXTENT_UNKNOWN | FIEMAP_EXTENT_DELALLOC)),
		"map stable physical start");
	physical = map->fm_extents[0].fe_physical;
	if (length)
		*length = map->fm_extents[0].fe_length;
	free(map);
	return physical;
}

static bool trim_request(int dir, uint64_t start, uint64_t len,
			 uint64_t minlen, uint64_t *trimmed)
{
	struct fstrim_range range = {.start = start, .len = len, .minlen = minlen};
	require(mount_matches(), "verify loop mount before FITRIM");
	if (ioctl(dir, FITRIM, &range)) {
		require(unsupported(errno), "FITRIM");
		puts("SKIP FITRIM unsupported by loop stack");
		return false;
	}
	printf("FITRIM start %" PRIu64 " len %" PRIu64 " min %" PRIu64
	       " trimmed %" PRIu64 "\n", start, len, minlen, (uint64_t)range.len);
	require(range.len <= len && range.len <= IMAGE_SIZE && !(range.len % ALIGN),
		"FITRIM returned length within requested interval");
	if (trimmed)
		*trimmed = range.len;
	return true;
}

static void trim_suite(void)
{
	int dir = old_file(".", O_RDONLY | O_DIRECTORY);
	int left = new_file("left"), tmp = new_file("candidate"), right = new_file("right");
	content(left, 0, ALIGN, 71, true, false);
	require(!fsync(left) && !fallocate(tmp, 0, 0, 512 * 1024) &&
		!fsync(tmp), "create discard candidate");
	content(right, 0, ALIGN, 72, true, false);
	require(!fsync(right), "commit right guard");
	uint64_t contiguous, partial, full = 0;
	uint64_t start = physical_start(tmp, &contiguous);
	uint64_t left_p = physical_start(left, NULL);
	uint64_t right_p = physical_start(right, NULL);
	printf("guard physical offsets %" PRIu64 " and %" PRIu64 ", freed start %" PRIu64 "\n",
	       left_p, right_p, start);
	if (left_p + ALIGN != start || right_p != start + 512 * 1024 ||
	    contiguous < 512 * 1024)
		puts("SKIP physical adjacency assertion; guard contents still checked");
	close(tmp);
	require(!unlink("candidate") && !fsync(dir), "release trim candidate");
	close(left);
	close(right);
	close(dir);
	/* Wait for any deferred-free processing before measuring this range. */
	unmount_image();
	mount_image(0);
	dir = old_file(".", O_RDONLY | O_DIRECTORY);
	if (trim_request(dir, start + 1, 7 * ALIGN, ALIGN, &partial)) {
		if (partial)
			require(contiguous < 7 * ALIGN || partial == 6 * ALIGN,
				"unaligned partial trim rounds inward");
		else
			puts("SKIP positive partial length (geometry or discard granularity)");
		require(trim_request(dir, start, 16 * ALIGN, ALIGN, NULL) &&
			trim_request(dir, start, 16 * ALIGN, 2 * ALIGN, NULL) &&
			trim_request(dir, 0, UINT64_MAX, ALIGN, &full) &&
			trim_request(dir, 0, UINT64_MAX, ALIGN, NULL), "repeat partial and full FITRIM");
		require(full > 0, "full FITRIM scanned free clusters");
		tmp = new_file("after-trim");
		content(tmp, 0, 16 * ALIGN, 73, true, false);
		require(!fsync(tmp), "sync allocation after trim");
		close(tmp);
		require(!unlink("after-trim") && !fsync(dir) &&
			trim_request(dir, 0, UINT64_MAX, ALIGN, NULL), "scan after freeing new data");
		puts("PASS partial, repeated and full FITRIM requests");
	}
	close(dir);
	unmount_image();
	mount_image(0);
	left = old_file("left", O_RDONLY);
	right = old_file("right", O_RDONLY);
	content(left, 0, ALIGN, 71, false, false);
	content(right, 0, ALIGN, 72, false, false);
	close(left);
	close(right);
	puts("PASS trim guard contents after clean remount");
}

static void abi_suite(const char *compat)
{
	static const unsigned char acl[] = {
		2,0,0,0, 1,0,6,0,255,255,255,255, 2,0,4,0,41,160,0,0,
		4,0,0,0,255,255,255,255, 16,0,4,0,255,255,255,255,
		32,0,0,0,255,255,255,255,
	};
	char label[512], attr[512];
	struct fsxattr fsx;
	int fd = new_file("abi");
	int flags;

	require(!ioctl(fd, FS_IOC_GETFLAGS, &flags) &&
		!ioctl(fd, FS_IOC_FSGETXATTR, &fsx) && !fsx.fsx_projid,
		"native GETFLAGS and FSGETXATTR");
	printf("native inode flags %#x project %u\n", flags, fsx.fsx_projid);
	require(!fsetxattr(fd, "user.cadenza", "probe", 5, 0) &&
		fgetxattr(fd, "user.cadenza", attr, sizeof(attr)) == 5 &&
		!memcmp(attr, "probe", 5), "user xattr round trip");
	require(!fsetxattr(fd, "system.posix_acl_access", acl, sizeof(acl), 0) &&
		fgetxattr(fd, "system.posix_acl_access", attr, sizeof(attr)) == (ssize_t)sizeof(acl) &&
		!memcmp(attr, acl, sizeof(acl)), "extended POSIX ACL round trip");

	ssize_t len = fgetxattr(fd, "security.selinux", label, sizeof(label));
	if (len < 0) {
		require(unsupported(errno) || errno == ENODATA || errno == EACCES ||
			errno == EPERM, "read security label");
		puts("SKIP security.selinux unavailable in this mount context");
	} else {
		printf("security.selinux %.*s\n", (int)len, label);
		if (fsetxattr(fd, "security.selinux", label, len, XATTR_REPLACE)) {
			require(unsupported(errno) || errno == EACCES || errno == EPERM,
				"write security label");
			puts("SKIP security label write denied by ROM policy");
		} else {
			require(fgetxattr(fd, "security.selinux", attr, sizeof(attr)) == len &&
				!memcmp(attr, label, len), "security label round trip");
		}
	}

	char expected[24];
	snprintf(expected, sizeof(expected), "%u", (unsigned int)flags);
	char *args[] = {(char *)compat, "abi", expected, NULL};
	int status = command(args);
	/* Close the test file before an assertion can enter atexit cleanup. */
	int sync_status = fsync(fd);
	int sync_errno = errno;
	close(fd);
	if (status == 126)
		puts("SKIP compat executable unavailable on this ROM");
	else
		require(status == 0, "AArch32 ioctl results match native");
	errno = sync_errno;
	require(!sync_status, "sync xattrs and ACL");
	unmount_image();
	mount_image(0);
	fd = old_file("abi", O_RDONLY);
	if (status == 0) {
		struct fsxattr after;
		int after_flags;

		require(!ioctl(fd, FS_IOC_GETFLAGS, &after_flags) &&
			!ioctl(fd, FS_IOC_FSGETXATTR, &after) &&
			after_flags == (flags ^ FS_NODUMP_FL) &&
			after.fsx_xflags == (fsx.fsx_xflags ^ FS_XFLAG_NODUMP) &&
			after.fsx_projid == fsx.fsx_projid,
			"persistent AArch32 FSSETXATTR verified natively");
		puts("PASS native verification of persistent AArch32 FSSETXATTR");
	}
	require(fgetxattr(fd, "user.cadenza", attr, sizeof(attr)) == 5 &&
		!memcmp(attr, "probe", 5) &&
		fgetxattr(fd, "system.posix_acl_access", attr, sizeof(attr)) == (ssize_t)sizeof(acl) &&
		!memcmp(attr, acl, sizeof(acl)), "persistent xattr and ACL");
	close(fd);
	puts("PASS native ABI, persistent user xattr and POSIX ACL");
}

int main(int argc, char **argv)
{
	struct stat dir;
	struct statvfs staging;
	const char *suite, *mkfs, *checker;
	bool quota, small;
	int sector, status;

	setvbuf(stdout, NULL, _IOLBF, 0);
	require(argc == 4 && getuid() == 0, "usage: ext4-session SUITE SCRATCH COMPAT (root)");
	suite = argv[1];
	quota = !strcmp(suite, "quota");
	small = !strcmp(suite, "io1k");
	require(quota || small || !strcmp(suite, "io4k") || !strcmp(suite, "ranges") ||
		!strcmp(suite, "stress") || !strcmp(suite, "pressure") ||
		!strcmp(suite, "trim") || !strcmp(suite, "abi"), "valid suite");
	require(!strncmp(argv[2], "/data/local/tmp/cadenza-ext4-scratch.",
			 strlen("/data/local/tmp/cadenza-ext4-scratch.")) &&
		!strchr(argv[2] + strlen("/data/local/tmp/"), '/') &&
		!lstat(argv[2], &dir) && S_ISDIR(dir.st_mode) &&
		dir.st_uid == 0 && (dir.st_mode & 0777) == 0700, "private root-owned scratch directory");
	require(!statvfs(argv[2], &staging) &&
		(uint64_t)staging.f_bavail * staging.f_frsize >= 2 * IMAGE_SIZE,
		"at least 256 MiB free in staging filesystem");
	require(snprintf(image, sizeof(image), "%s/volume.img", argv[2]) < (int)sizeof(image) &&
		snprintf(target, sizeof(target), "%s/mnt", argv[2]) < (int)sizeof(target),
		"scratch paths fit");
	mkfs = system_tool("/system/bin/mke2fs", "/vendor/bin/mke2fs");
	checker = system_tool("/system/bin/e2fsck", "/vendor/bin/e2fsck");
	require(mkfs && checker, "ROM mke2fs and e2fsck are required");
	require(!unshare(CLONE_NEWNS) && !mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL),
		"isolate and make mount namespace private");
	require(!mkdir(target, 0700), "create exclusive mount point");
	image_fd = open(image, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
	require(image_fd >= 0 && !ftruncate(image_fd, IMAGE_SIZE) &&
		!fstat(image_fd, &image_id) && image_matches(), "create owned regular image");
	require(!atexit(cleanup), "install cleanup");
	format_image(mkfs, small ? 1024 : 4096, quota);
	attach_image();
	require(!ioctl(loop_fd, BLKSSZGET, &sector) && sector > 0, "read loop logical sector size");
	if (small && sector > 1024) {
		require(detach_image(true), "release unsupported 1 KiB fixture");
		cleaned = true;
		puts("RESULT io1k SKIP loop sector size exceeds filesystem block size");
		return SKIP;
	}

	if (quota)
		options = "journal_checksum,data=ordered,noauto_da_alloc,discard,errors=remount-ro,"
			  "usrquota,grpquota,prjquota";
	else if (!strcmp(suite, "trim"))
		options = "journal_checksum,data=ordered,noauto_da_alloc,nodiscard,errors=remount-ro";
	else
		options = "journal_checksum,data=ordered,noauto_da_alloc,discard,errors=remount-ro";
	printf("Mount options %s; block size %d; loop logical sector %d\n",
	       options, small ? 1024 : 4096, sector);
	mount_image(0);
	if (small || !strcmp(suite, "io4k"))
		io_suite();
	else if (!strcmp(suite, "ranges"))
		ranges_suite();
	else if (!strcmp(suite, "stress"))
		stress_suite();
	else if (!strcmp(suite, "pressure"))
		pressure_suite();
	else if (quota)
		quota_suite();
	else if (!strcmp(suite, "trim"))
		trim_suite();
	else
		abi_suite(argv[3]);

	require(detach_image(true), "unmount, sync, invalidate and detach verified loop");
	cleaned = true;
	require(image_matches() && !fsync(image_fd) &&
		!posix_fadvise(image_fd, 0, 0, POSIX_FADV_DONTNEED),
		"flush and invalidate the backing file cache before e2fsck");
	char *args[] = {(char *)checker, "-f", "-n", image, NULL};
	status = command(args);
	printf("e2fsck raw exit %d\n", status);
	require(status == 0, "offline e2fsck must exit zero");
	printf("RESULT %s PASS\n", suite);
	return 0;
}
