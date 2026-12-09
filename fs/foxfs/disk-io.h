/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#ifndef FOXFS_DISK_IO_H
#define FOXFS_DISK_IO_H

#include <linux/sizes.h>
#include <linux/compiler_types.h>
#include "ctree.h"
#include "bio.h"
#include "ordered-data.h"

struct block_device;
struct super_block;
struct extent_buffer;
struct foxfs_eb_prealloc;
struct foxfs_device;
struct foxfs_fs_devices;
struct foxfs_fs_info;
struct foxfs_super_block;
struct foxfs_trans_handle;
struct foxfs_tree_parent_check;
struct foxfs_transaction;

#define FOXFS_SUPER_MIRROR_MAX	 3
#define FOXFS_SUPER_MIRROR_SHIFT 12

/*
 * Fixed blocksize for all devices, applies to specific ways of reading
 * metadata like superblock. Must meet the set_blocksize requirements.
 *
 * Do not change.
 */
#define FOXFS_BDEV_BLOCKSIZE	(4096)

static inline u64 foxfs_sb_offset(int mirror)
{
	u64 start = SZ_16K;
	if (mirror)
		return start << (FOXFS_SUPER_MIRROR_SHIFT * mirror);
	return FOXFS_SUPER_INFO_OFFSET;
}

void foxfs_check_leaked_roots(const struct foxfs_fs_info *fs_info);
void foxfs_init_fs_info(struct foxfs_fs_info *fs_info);
struct extent_buffer *read_tree_block(struct foxfs_fs_info *fs_info, u64 bytenr,
				      struct foxfs_tree_parent_check *check);
struct extent_buffer *foxfs_find_create_tree_block(
						struct foxfs_fs_info *fs_info,
						struct foxfs_eb_prealloc *pa,
						u64 bytenr, u64 owner_root,
						int level);
int foxfs_start_pre_rw_mount(struct foxfs_fs_info *fs_info);
int foxfs_check_super_csum(struct foxfs_fs_info *fs_info,
			   const struct foxfs_super_block *disk_sb);
int __cold open_ctree(struct super_block *sb, struct foxfs_fs_devices *fs_devices);
void __cold close_ctree(struct foxfs_fs_info *fs_info);
int foxfs_validate_super(const struct foxfs_fs_info *fs_info,
			 const struct foxfs_super_block *sb, int mirror_num);
int foxfs_check_features(struct foxfs_fs_info *fs_info, bool is_rw_mount);
int write_all_supers(struct foxfs_trans_handle *trans);
int foxfs_commit_super(struct foxfs_fs_info *fs_info);
struct foxfs_root *foxfs_read_tree_root(struct foxfs_root *tree_root,
					const struct foxfs_key *key);
int foxfs_insert_fs_root(struct foxfs_fs_info *fs_info,
			 struct foxfs_root *root);
void foxfs_free_fs_roots(struct foxfs_fs_info *fs_info);

struct foxfs_root *foxfs_get_fs_root(struct foxfs_fs_info *fs_info,
				     u64 objectid, bool check_ref);
struct foxfs_root *foxfs_get_new_fs_root(struct foxfs_fs_info *fs_info,
					 u64 objectid, dev_t *anon_dev);
struct foxfs_root *foxfs_get_fs_root_commit_root(struct foxfs_fs_info *fs_info,
						 struct foxfs_path *path,
						 u64 objectid);
int foxfs_global_root_insert(struct foxfs_root *root);
void foxfs_global_root_delete(struct foxfs_root *root);
struct foxfs_root *foxfs_global_root(struct foxfs_fs_info *fs_info,
				     const struct foxfs_key *key);
struct foxfs_root *foxfs_csum_root(struct foxfs_fs_info *fs_info, u64 bytenr);
struct foxfs_root *foxfs_extent_root(struct foxfs_fs_info *fs_info, u64 bytenr);

void foxfs_free_fs_info(struct foxfs_fs_info *fs_info);
void foxfs_btree_balance_dirty(struct foxfs_fs_info *fs_info);
void foxfs_btree_balance_dirty_nodelay(struct foxfs_fs_info *fs_info);
void foxfs_drop_and_free_fs_root(struct foxfs_fs_info *fs_info,
				 struct foxfs_root *root);
int foxfs_validate_extent_buffer(struct extent_buffer *eb,
				 const struct foxfs_tree_parent_check *check);
#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
struct foxfs_root *foxfs_alloc_dummy_root(struct foxfs_fs_info *fs_info);
#endif

/*
 * This function is used to grab the root, and avoid it is freed when we
 * access it. But it doesn't ensure that the tree is not dropped.
 */
static inline struct foxfs_root *foxfs_grab_root(struct foxfs_root *root)
{
	if (!root)
		return NULL;
	if (refcount_inc_not_zero(&root->refs))
		return root;
	return NULL;
}

/*
 * fs_roots_radix is indexed by unsigned long, so on 32-bit systems a subvolume
 * id above ULONG_MAX is truncated, and can conflict with other subvolumes.
 * Such subvolumes are not supported.
 */
static inline int foxfs_check_subvolid(const struct foxfs_fs_info *fs_info, u64 subvolid)
{
#if BITS_PER_LONG == 32
	if (unlikely(subvolid > ULONG_MAX)) {
		foxfs_err_rl(fs_info,
	"subvolume id %llu is too large for 32-bit systems, max supported id is %lu",
			     subvolid, ULONG_MAX);
		return -EOVERFLOW;
	}
#endif
	return 0;
}

void foxfs_put_root(struct foxfs_root *root);
void foxfs_mark_buffer_dirty(struct foxfs_trans_handle *trans,
			     struct extent_buffer *buf);
int foxfs_buffer_uptodate(struct extent_buffer *buf, u64 parent_transid,
			  const struct foxfs_tree_parent_check *check);
int foxfs_read_extent_buffer(struct extent_buffer *buf,
			     const struct foxfs_tree_parent_check *check);

int btree_csum_one_bio(struct foxfs_bio *bbio);
int foxfs_alloc_log_tree_node(struct foxfs_trans_handle *trans,
			      struct foxfs_root *root);
int foxfs_init_log_root_tree(struct foxfs_trans_handle *trans,
			     struct foxfs_fs_info *fs_info);
int foxfs_add_log_tree(struct foxfs_trans_handle *trans,
		       struct foxfs_root *root);
void foxfs_cleanup_dirty_bgs(struct foxfs_transaction *trans,
			     struct foxfs_fs_info *fs_info);
void foxfs_cleanup_one_transaction(struct foxfs_transaction *trans);
struct foxfs_root *foxfs_create_tree(struct foxfs_trans_handle *trans,
				     u64 objectid);
int foxfs_get_num_tolerated_disk_barrier_failures(u64 flags);
int foxfs_get_free_objectid(struct foxfs_root *root, u64 *objectid);
int foxfs_init_root_free_objectid(struct foxfs_root *root);

#endif
