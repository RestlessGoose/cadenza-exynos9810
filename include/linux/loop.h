/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_LOOP_STATFS_H
#define _LINUX_LOOP_STATFS_H

struct block_device;
struct kstatfs;

int loop_backing_statfs(struct block_device *bdev, struct kstatfs *buf);

#endif
