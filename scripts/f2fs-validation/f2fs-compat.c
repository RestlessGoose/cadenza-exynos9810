#include <fcntl.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    struct fsxattr attr = {0};
    if (argc != 2)
        return 2;
    int fd = open(argv[1], O_RDWR | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 || ioctl(fd, FS_IOC_FSGETXATTR, &attr)) {
        perror("compat FSGETXATTR");
        return 1;
    }
    attr.fsx_projid = 24703;
    if (ioctl(fd, FS_IOC_FSSETXATTR, &attr) ||
        ioctl(fd, FS_IOC_FSGETXATTR, &attr)) {
        perror("compat FSSETXATTR/readback");
        return 1;
    }
    close(fd);
    if (attr.fsx_projid != 24703) {
        fputs("compat project ID did not persist\n", stderr);
        return 1;
    }
    return 0;
}
