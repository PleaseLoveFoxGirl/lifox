/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_FIEMAP_H
#define FOXFS_FIEMAP_H

#include <linux/fiemap.h>

int foxfs_fiemap(struct inode *inode, struct fiemap_extent_info *fieinfo,
		 u64 start, u64 len);

#endif /* FOXFS_FIEMAP_H */
