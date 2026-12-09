/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_SUPER_H
#define FOXFS_SUPER_H

#include <linux/types.h>
#include <linux/fs.h>
#include "fs.h"

struct super_block;
struct foxfs_fs_info;

bool foxfs_check_options(const struct foxfs_fs_info *info,
			 unsigned long long *mount_opt,
			 unsigned long flags);
int foxfs_sync_fs(struct super_block *sb, int wait);
char *foxfs_get_subvol_name_from_objectid(struct foxfs_fs_info *fs_info,
					  u64 subvol_objectid);
void foxfs_set_free_space_cache_settings(struct foxfs_fs_info *fs_info);

static inline struct foxfs_fs_info *foxfs_sb(const struct super_block *sb)
{
	return sb->s_fs_info;
}

static inline void foxfs_set_sb_rdonly(struct super_block *sb)
{
	sb->s_flags |= SB_RDONLY;
	set_bit(FOXFS_FS_STATE_RO, &foxfs_sb(sb)->fs_state);
}

static inline void foxfs_clear_sb_rdonly(struct super_block *sb)
{
	sb->s_flags &= ~SB_RDONLY;
	clear_bit(FOXFS_FS_STATE_RO, &foxfs_sb(sb)->fs_state);
}

#endif
