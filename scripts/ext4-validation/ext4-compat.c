// SPDX-License-Identifier: GPL-2.0
#include <fcntl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	struct fsxattr attr;
	unsigned int expected;
	int fd, flags;

	if (argc != 3 || sizeof(void *) != 4)
		return 2;
	fd = open(argv[1], O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0) {
		perror("compat open");
		return 1;
	}
	if (ioctl(fd, FS_IOC_GETFLAGS, &flags)) {
		perror("compat FS_IOC_GETFLAGS");
		close(fd);
		return 1;
	}
	if (ioctl(fd, FS_IOC_FSGETXATTR, &attr)) {
		perror("compat FS_IOC_FSGETXATTR");
		close(fd);
		return 1;
	}
	if ((unsigned int)flags != strtoul(argv[2], NULL, 10) || attr.fsx_projid ||
	    !!(flags & FS_NODUMP_FL) != !!(attr.fsx_xflags & FS_XFLAG_NODUMP)) {
		fputs("compat initial flags differ from native\n", stderr);
		goto fail;
	}
	expected = attr.fsx_xflags ^ FS_XFLAG_NODUMP;
	attr.fsx_xflags = expected;
	if (ioctl(fd, FS_IOC_FSSETXATTR, &attr)) {
		perror("compat FS_IOC_FSSETXATTR");
		goto fail;
	}
	if (ioctl(fd, FS_IOC_FSGETXATTR, &attr)) {
		perror("compat FS_IOC_FSGETXATTR after set");
		goto fail;
	}
	if (attr.fsx_xflags != expected || attr.fsx_projid) {
		fputs("compat flags did not round trip after set\n", stderr);
		goto fail;
	}
	close(fd);
	printf("PASS AArch32 GETFLAGS, FSGETXATTR and FSSETXATTR (xflags %#x)\n",
	       attr.fsx_xflags);
	return 0;
fail:
	close(fd);
	return 1;
}
