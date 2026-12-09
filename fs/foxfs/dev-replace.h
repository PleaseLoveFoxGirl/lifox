/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) STRATO AG 2012.  All rights reserved.
 */

#ifndef FOXFS_DEV_REPLACE_H
#define FOXFS_DEV_REPLACE_H

#include <linux/types.h>
#include <linux/compiler_types.h>

struct foxfs_ioctl_dev_replace_args;
struct foxfs_fs_info;
struct foxfs_trans_handle;
struct foxfs_dev_replace;
struct foxfs_block_group;
struct foxfs_device;

int foxfs_init_dev_replace(struct foxfs_fs_info *fs_info);
int foxfs_run_dev_replace(struct foxfs_trans_handle *trans);
int foxfs_dev_replace_by_ioctl(struct foxfs_fs_info *fs_info,
			    struct foxfs_ioctl_dev_replace_args *args);
void foxfs_dev_replace_status(struct foxfs_fs_info *fs_info,
			      struct foxfs_ioctl_dev_replace_args *args);
int foxfs_dev_replace_cancel(struct foxfs_fs_info *fs_info);
void foxfs_dev_replace_suspend_for_unmount(struct foxfs_fs_info *fs_info);
int foxfs_resume_dev_replace_async(struct foxfs_fs_info *fs_info);
bool __pure foxfs_dev_replace_is_ongoing(struct foxfs_dev_replace *dev_replace);
bool foxfs_finish_block_group_to_copy(struct foxfs_device *srcdev,
				      struct foxfs_block_group *cache,
				      u64 physical);
void foxfs_bio_counter_inc_blocked(struct foxfs_fs_info *fs_info);
void foxfs_bio_counter_sub(struct foxfs_fs_info *fs_info, s64 amount);

static inline void foxfs_bio_counter_dec(struct foxfs_fs_info *fs_info)
{
	foxfs_bio_counter_sub(fs_info, 1);
}


#endif
