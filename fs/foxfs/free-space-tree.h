/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2015 Facebook.  All rights reserved.
 */

#ifndef FOXFS_FREE_SPACE_TREE_H
#define FOXFS_FREE_SPACE_TREE_H

#include <linux/bits.h>

struct foxfs_caching_control;
struct foxfs_fs_info;
struct foxfs_path;
struct foxfs_block_group;
struct foxfs_trans_handle;

/*
 * The default size for new free space bitmap items. The last bitmap in a block
 * group may be truncated, and none of the free space tree code assumes that
 * existing bitmaps are this size.
 */
#define FOXFS_FREE_SPACE_BITMAP_SIZE 256
#define FOXFS_FREE_SPACE_BITMAP_BITS (FOXFS_FREE_SPACE_BITMAP_SIZE * BITS_PER_BYTE)

void foxfs_set_free_space_tree_thresholds(struct foxfs_block_group *block_group);
int foxfs_create_free_space_tree(struct foxfs_fs_info *fs_info);
int foxfs_delete_free_space_tree(struct foxfs_fs_info *fs_info);
int foxfs_rebuild_free_space_tree(struct foxfs_fs_info *fs_info);
int foxfs_load_free_space_tree(struct foxfs_caching_control *caching_ctl);
int foxfs_add_block_group_free_space(struct foxfs_trans_handle *trans,
				     struct foxfs_block_group *block_group);
int foxfs_remove_block_group_free_space(struct foxfs_trans_handle *trans,
					struct foxfs_block_group *block_group);
int foxfs_add_to_free_space_tree(struct foxfs_trans_handle *trans,
				 u64 start, u64 size);
int foxfs_remove_from_free_space_tree(struct foxfs_trans_handle *trans,
				      u64 start, u64 size);
int foxfs_delete_orphan_free_space_entries(struct foxfs_fs_info *fs_info);
struct foxfs_free_space_info *
foxfs_search_free_space_info(struct foxfs_trans_handle *trans,
			     struct foxfs_block_group *block_group,
			     struct foxfs_path *path, int cow);
struct foxfs_root *foxfs_free_space_root(struct foxfs_block_group *block_group);

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
int __foxfs_add_to_free_space_tree(struct foxfs_trans_handle *trans,
				   struct foxfs_block_group *block_group,
				   struct foxfs_path *path, u64 start, u64 size);
int __foxfs_remove_from_free_space_tree(struct foxfs_trans_handle *trans,
					struct foxfs_block_group *block_group,
					struct foxfs_path *path, u64 start, u64 size);
int foxfs_convert_free_space_to_bitmaps(struct foxfs_trans_handle *trans,
					struct foxfs_block_group *block_group,
					struct foxfs_path *path);
int foxfs_convert_free_space_to_extents(struct foxfs_trans_handle *trans,
					struct foxfs_block_group *block_group,
					struct foxfs_path *path);
bool foxfs_free_space_test_bit(struct foxfs_block_group *block_group,
			       struct foxfs_path *path, u64 offset);
#endif

#endif
