/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_DEFRAG_H
#define FOXFS_DEFRAG_H

#include <linux/types.h>
#include <linux/compiler_types.h>

struct file_ra_state;
struct foxfs_inode;
struct foxfs_fs_info;
struct foxfs_root;
struct foxfs_trans_handle;
struct foxfs_ioctl_defrag_range_args;

int foxfs_defrag_file(struct foxfs_inode *inode, struct file_ra_state *ra,
		      struct foxfs_ioctl_defrag_range_args *range,
		      u64 newer_than, unsigned long max_to_defrag);
int __init foxfs_auto_defrag_init(void);
void __cold foxfs_auto_defrag_exit(void);
void foxfs_add_inode_defrag(struct foxfs_inode *inode, u32 extent_thresh);
int foxfs_run_defrag_inodes(struct foxfs_fs_info *fs_info);
void foxfs_cleanup_defrag_inodes(struct foxfs_fs_info *fs_info);
int foxfs_defrag_root(struct foxfs_root *root);

static inline int foxfs_defrag_cancelled(struct foxfs_fs_info *fs_info)
{
	return signal_pending(current);
}

#endif
