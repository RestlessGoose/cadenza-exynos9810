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
	int fd, flags;

	if (argc != 3 || sizeof(void *) != 4)
		return 2;
	fd = open(argv[1], O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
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
	close(fd);
	if ((unsigned int)flags != strtoul(argv[2], NULL, 10) || attr.fsx_projid)
		return 1;
	printf("PASS AArch32 GETFLAGS and FSGETXATTR (flags %#x, project %u)\n",
	       flags, attr.fsx_projid);
	return 0;
}
