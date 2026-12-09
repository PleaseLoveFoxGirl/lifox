/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_VERITY_H
#define FOXFS_VERITY_H

struct inode;
struct foxfs_inode;

#ifdef CONFIG_FS_VERITY

#include <linux/fsverity.h>

extern const struct fsverity_operations foxfs_verityops;

int foxfs_drop_verity_items(struct foxfs_inode *inode);
int foxfs_get_verity_descriptor(struct inode *inode, void *buf, size_t buf_size);

#else

#include <linux/errno.h>

static inline int foxfs_drop_verity_items(struct foxfs_inode *inode)
{
	return 0;
}

static inline int foxfs_get_verity_descriptor(struct inode *inode, void *buf,
					      size_t buf_size)
{
	return -EPERM;
}

#endif

#endif
