/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_EXTENT_TREE_H
#define FOXFS_EXTENT_TREE_H

#include <linux/types.h>
#include "block-group.h"
#include "locking.h"

struct extent_buffer;
struct foxfs_free_cluster;
struct foxfs_fs_info;
struct foxfs_root;
struct foxfs_path;
struct foxfs_ref;
struct foxfs_disk_key;
struct foxfs_delayed_ref_head;
struct foxfs_delayed_ref_root;
struct foxfs_extent_inline_ref;

enum foxfs_extent_allocation_policy {
	FOXFS_EXTENT_ALLOC_CLUSTERED,
	FOXFS_EXTENT_ALLOC_ZONED,
};

struct find_free_extent_ctl {
	/* Basic allocation info */
	u64 ram_bytes;
	u64 num_bytes;
	u64 min_alloc_size;
	u64 empty_size;
	u64 flags;

	/* Where to start the search inside the bg */
	u64 search_start;

	/* For clustered allocation */
	u64 empty_cluster;
	struct foxfs_free_cluster *last_ptr;
	bool use_cluster;

	bool delalloc;
	bool have_caching_bg;
	bool orig_have_caching_bg;

	/* Allocation is called for tree-log */
	bool for_treelog;

	/* Allocation is called for data relocation */
	bool for_data_reloc;

	/*
	 * Set to true if we're retrying the allocation on this block group
	 * after waiting for caching progress, this is so that we retry only
	 * once before moving on to another block group.
	 */
	bool retry_uncached;

	/* Whether or not the allocator is currently following a hint. */
	bool hinted;

	/* RAID index, converted from flags */
	int index;

	/*
	 * Current loop number, check find_free_extent_update_loop() for details
	 */
	int loop;

	/* If current block group is cached */
	int cached;

	/* Max contiguous hole found */
	u64 max_extent_size;

	/* Total free space from free space cache, not always contiguous */
	u64 total_free_space;

	/* Found result */
	u64 found_offset;

	/* Hint where to start looking for an empty space */
	u64 hint_byte;

	/* Allocation policy */
	enum foxfs_extent_allocation_policy policy;

	/* Size class of block groups to prefer in early loops */
	enum foxfs_block_group_size_class size_class;
};

enum foxfs_inline_ref_type {
	FOXFS_REF_TYPE_INVALID,
	FOXFS_REF_TYPE_BLOCK,
	FOXFS_REF_TYPE_DATA,
	FOXFS_REF_TYPE_ANY,
};

int foxfs_get_extent_inline_ref_type(const struct extent_buffer *eb,
				     const struct foxfs_extent_inline_ref *iref,
				     enum foxfs_inline_ref_type is_data);
u64 hash_extent_data_ref(u64 root_objectid, u64 owner, u64 offset);

int foxfs_run_delayed_refs(struct foxfs_trans_handle *trans, u64 min_bytes);
u64 foxfs_cleanup_ref_head_accounting(struct foxfs_fs_info *fs_info,
				  struct foxfs_delayed_ref_root *delayed_refs,
				  struct foxfs_delayed_ref_head *head);
int foxfs_lookup_data_extent(struct foxfs_fs_info *fs_info, u64 start, u64 len);
int foxfs_lookup_extent_info(struct foxfs_trans_handle *trans,
			     struct foxfs_fs_info *fs_info, u64 bytenr,
			     u64 offset, int metadata, u64 *refs, u64 *flags,
			     u64 *owner_root);
int foxfs_pin_extent(struct foxfs_trans_handle *trans, u64 bytenr, u64 num);
int foxfs_pin_extent_for_log_replay(struct foxfs_trans_handle *trans,
				    const struct extent_buffer *eb);
int foxfs_exclude_logged_extents(struct extent_buffer *eb);
int foxfs_cross_ref_exist(struct foxfs_inode *inode, u64 offset, u64 bytenr,
			  struct foxfs_path *path);
struct extent_buffer *foxfs_alloc_tree_block(struct foxfs_trans_handle *trans,
					     struct foxfs_root *root,
					     u64 parent, u64 root_objectid,
					     const struct foxfs_disk_key *key,
					     int level, u64 hint,
					     u64 empty_size,
					     u64 reloc_src_root,
					     enum foxfs_lock_nesting nest);
int foxfs_free_tree_block(struct foxfs_trans_handle *trans,
			  u64 root_id,
			  struct extent_buffer *buf,
			  u64 parent, int last_ref);
int foxfs_alloc_reserved_file_extent(struct foxfs_trans_handle *trans,
				     struct foxfs_root *root, u64 owner,
				     u64 offset, u64 ram_bytes,
				     struct foxfs_key *ins);
int foxfs_alloc_logged_file_extent(struct foxfs_trans_handle *trans,
				   u64 root_objectid, u64 owner, u64 offset,
				   struct foxfs_key *ins);
int foxfs_reserve_extent(struct foxfs_root *root, u64 ram_bytes, u64 num_bytes,
			 u64 min_alloc_size, u64 empty_size, u64 hint_byte,
			 struct foxfs_key *ins, bool is_data, bool delalloc);
int foxfs_inc_ref(struct foxfs_trans_handle *trans, struct foxfs_root *root,
		  struct extent_buffer *buf, bool full_backref);
int foxfs_dec_ref(struct foxfs_trans_handle *trans, struct foxfs_root *root,
		  struct extent_buffer *buf, bool full_backref);
int foxfs_set_disk_extent_flags(struct foxfs_trans_handle *trans,
				struct extent_buffer *eb, u64 flags);
int foxfs_free_extent(struct foxfs_trans_handle *trans, struct foxfs_ref *ref);

u64 foxfs_get_extent_owner_root(struct foxfs_fs_info *fs_info,
				struct extent_buffer *leaf, int slot);
int foxfs_free_reserved_extent(struct foxfs_fs_info *fs_info, u64 start, u64 len,
			       bool is_delalloc);
int foxfs_pin_reserved_extent(struct foxfs_trans_handle *trans,
			      const struct extent_buffer *eb);
int foxfs_finish_extent_commit(struct foxfs_trans_handle *trans);
int foxfs_inc_extent_ref(struct foxfs_trans_handle *trans, struct foxfs_ref *generic_ref);
int foxfs_drop_snapshot(struct foxfs_root *root, bool update_ref, bool for_reloc);
int foxfs_drop_subtree(struct foxfs_trans_handle *trans,
			struct foxfs_root *root,
			struct extent_buffer *node,
			struct extent_buffer *parent);
void foxfs_error_unpin_extent_range(struct foxfs_fs_info *fs_info, u64 start, u64 end);
int foxfs_discard_extent(struct foxfs_fs_info *fs_info, u64 bytenr,
			 u64 num_bytes, u64 *actual_bytes, bool do_remap);
int foxfs_trim_fs(struct foxfs_fs_info *fs_info, struct fstrim_range *range);
void foxfs_handle_fully_remapped_bgs(struct foxfs_fs_info *fs_info);
int foxfs_complete_bg_remapping(struct foxfs_block_group *bg);

#endif
