/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2023 Western Digital Corporation or its affiliates.
 */

#ifndef FOXFS_RAID_STRIPE_TREE_H
#define FOXFS_RAID_STRIPE_TREE_H

#include <linux/types.h>
#include <uapi/linux/foxfs_tree.h>
#include "fs.h"
#include "accessors.h"

#define FOXFS_RST_SUPP_BLOCK_GROUP_MASK    (FOXFS_BLOCK_GROUP_DUP |		\
					    FOXFS_BLOCK_GROUP_RAID1_MASK |	\
					    FOXFS_BLOCK_GROUP_RAID0 |		\
					    FOXFS_BLOCK_GROUP_RAID10)

struct foxfs_io_context;
struct foxfs_io_stripe;
struct foxfs_fs_info;
struct foxfs_ordered_extent;
struct foxfs_trans_handle;

int foxfs_delete_raid_extent(struct foxfs_trans_handle *trans, u64 start, u64 length);
int foxfs_get_raid_extent_offset(struct foxfs_fs_info *fs_info,
				 u64 logical, u64 *length, u64 map_type,
				 u32 stripe_index, struct foxfs_io_stripe *stripe);
int foxfs_insert_raid_extent(struct foxfs_trans_handle *trans,
			     struct foxfs_ordered_extent *ordered_extent);
void foxfs_cleanup_ordered_bioc_list(struct foxfs_ordered_extent *ordered);

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
int foxfs_insert_one_raid_extent(struct foxfs_trans_handle *trans,
				 struct foxfs_io_context *bioc);
#endif

static inline bool foxfs_need_stripe_tree_update(struct foxfs_fs_info *fs_info,
						 u64 map_type)
{
	u64 type = map_type & FOXFS_BLOCK_GROUP_TYPE_MASK;
	u64 profile = map_type & FOXFS_BLOCK_GROUP_PROFILE_MASK;

	if (!foxfs_fs_incompat(fs_info, RAID_STRIPE_TREE))
		return false;

	if (type != FOXFS_BLOCK_GROUP_DATA)
		return false;

	if (profile & FOXFS_RST_SUPP_BLOCK_GROUP_MASK)
		return true;

	return false;
}

static inline int foxfs_num_raid_stripes(u32 item_size)
{
	return item_size / sizeof(struct foxfs_raid_stride);
}

#endif
