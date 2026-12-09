/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_IOCTL_H
#define FOXFS_IOCTL_H

#include <linux/types.h>

struct file;
struct dentry;
struct mnt_idmap;
struct file_kattr;
struct io_uring_cmd;
struct foxfs_inode;
struct foxfs_fs_info;
struct foxfs_ioctl_balance_args;

long foxfs_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
long foxfs_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg);
int foxfs_fileattr_get(struct dentry *dentry, struct file_kattr *fa);
int foxfs_fileattr_set(const struct mnt_idmap *idmap,
		       struct dentry *dentry, struct file_kattr *fa);
int foxfs_ioctl_get_supported_features(void __user *arg);
void foxfs_sync_inode_flags_to_i_flags(struct foxfs_inode *inode);
void foxfs_update_ioctl_balance_args(struct foxfs_fs_info *fs_info,
				     struct foxfs_ioctl_balance_args *bargs);
int foxfs_uring_cmd(struct io_uring_cmd *cmd, unsigned int issue_flags);
void foxfs_uring_read_extent_endio(void *ctx, int err);

#endif
