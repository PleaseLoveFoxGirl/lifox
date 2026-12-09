/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2009 Oracle.  All rights reserved.
 */

#ifndef FOXFS_FREE_SPACE_CACHE_H
#define FOXFS_FREE_SPACE_CACHE_H

#include <linux/rbtree.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/freezer.h>
#include "fs.h"

struct inode;
struct foxfs_fs_info;
struct foxfs_path;
struct foxfs_trans_handle;
struct foxfs_trim_block_group;

/*
 * This is the trim state of an extent or bitmap.
 *
 * FOXFS_TRIM_STATE_TRIMMING is special and used to maintain the state of a
 * bitmap as we may need several trims to fully trim a single bitmap entry.
 * This is reset should any free space other than trimmed space be added to the
 * bitmap.
 */
enum foxfs_trim_state {
	FOXFS_TRIM_STATE_UNTRIMMED,
	FOXFS_TRIM_STATE_TRIMMED,
	FOXFS_TRIM_STATE_TRIMMING,
};

struct foxfs_free_space {
	struct rb_node offset_index;
	struct rb_node bytes_index;
	u64 offset;
	u64 bytes;
	u64 max_extent_size;
	unsigned long *bitmap;
	struct list_head list;
	enum foxfs_trim_state trim_state;
	s32 bitmap_extents;
};

static inline bool foxfs_free_space_trimmed(struct foxfs_free_space *info)
{
	return (info->trim_state == FOXFS_TRIM_STATE_TRIMMED);
}

static inline bool foxfs_free_space_trimming_bitmap(
					    struct foxfs_free_space *info)
{
	return (info->trim_state == FOXFS_TRIM_STATE_TRIMMING);
}

static inline bool foxfs_trim_interrupted(void)
{
	return fatal_signal_pending(current) || freezing(current);
}

/*
 * Deltas are an effective way to populate global statistics.  Give macro names
 * to make it clear what we're doing.  An example is discard_extents in
 * foxfs_free_space_ctl.
 */
enum {
	FOXFS_STAT_CURR,
	FOXFS_STAT_PREV,
	FOXFS_STAT_NR_ENTRIES,
};

struct foxfs_free_space_ctl {
	struct rb_root free_space_offset;
	struct rb_root_cached free_space_bytes;
	spinlock_t tree_lock;
	int extents_thresh;
	int free_extents;
	int total_bitmaps;
	u64 free_space;
	s32 discardable_extents[FOXFS_STAT_NR_ENTRIES];
	s64 discardable_bytes[FOXFS_STAT_NR_ENTRIES];
	struct foxfs_block_group *block_group;
};

int __init foxfs_free_space_init(void);
void __cold foxfs_free_space_exit(void);
struct inode *lookup_free_space_inode(struct foxfs_block_group *block_group,
		struct foxfs_path *path);
int foxfs_remove_free_space_inode(struct foxfs_trans_handle *trans,
				  struct inode *inode,
				  struct foxfs_block_group *block_group);

int foxfs_truncate_free_space_cache(struct foxfs_trans_handle *trans,
				    struct inode *inode);

void foxfs_init_free_space_ctl(struct foxfs_block_group *block_group,
			       struct foxfs_free_space_ctl *ctl);
int foxfs_add_free_space(struct foxfs_block_group *block_group,
			 u64 bytenr, u64 size);
int foxfs_add_free_space_unused(struct foxfs_block_group *block_group,
				u64 bytenr, u64 size);
int foxfs_add_free_space_async_trimmed(struct foxfs_block_group *block_group,
				       u64 bytenr, u64 size);
int foxfs_remove_free_space(struct foxfs_block_group *block_group,
			    u64 bytenr, u64 size);
void foxfs_remove_free_space_cache(struct foxfs_block_group *block_group);
bool foxfs_is_free_space_trimmed(struct foxfs_block_group *block_group);
u64 foxfs_find_space_for_alloc(struct foxfs_block_group *block_group,
			       u64 offset, u64 bytes, u64 empty_size,
			       u64 *max_extent_size);
void foxfs_dump_free_space(struct foxfs_block_group *block_group,
			   u64 bytes);
int foxfs_find_space_cluster(struct foxfs_block_group *block_group,
			     struct foxfs_free_cluster *cluster,
			     u64 offset, u64 bytes, u64 empty_size);
void foxfs_init_free_cluster(struct foxfs_free_cluster *cluster);
u64 foxfs_alloc_from_cluster(struct foxfs_block_group *block_group,
			     struct foxfs_free_cluster *cluster, u64 bytes,
			     u64 min_start, u64 *max_extent_size);
void foxfs_return_cluster_to_free_space(
			       struct foxfs_block_group *block_group,
			       struct foxfs_free_cluster *cluster);
int foxfs_trim_block_group(struct foxfs_block_group *block_group,
			   u64 *trimmed, u64 start, u64 end, u64 minlen);
int foxfs_trim_block_group_extents(struct foxfs_block_group *block_group,
				   u64 *trimmed, u64 start, u64 end, u64 minlen,
				   bool async);
int foxfs_trim_block_group_bitmaps(struct foxfs_block_group *block_group,
				   u64 *trimmed, u64 start, u64 end, u64 minlen,
				   u64 maxlen, bool async);
void foxfs_trim_fully_remapped_block_group(struct foxfs_block_group *bg);

bool foxfs_free_space_cache_v1_active(struct foxfs_fs_info *fs_info);
int foxfs_cleanup_free_space_cache_v1(struct foxfs_fs_info *fs_info);
/* Support functions for running our sanity tests */
#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
bool foxfs_use_bitmap(struct foxfs_free_space_ctl *ctl,
		      struct foxfs_free_space *info);
int test_add_free_space_entry(struct foxfs_block_group *cache,
			      u64 offset, u64 bytes, bool bitmap);
int test_check_exists(struct foxfs_block_group *cache, u64 offset, u64 bytes);
#endif

#endif
