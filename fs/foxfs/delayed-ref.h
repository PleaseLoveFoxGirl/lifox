/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2008 Oracle.  All rights reserved.
 */

#ifndef FOXFS_DELAYED_REF_H
#define FOXFS_DELAYED_REF_H

#include <linux/types.h>
#include <linux/refcount.h>
#include <linux/list.h>
#include <linux/rbtree.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <uapi/linux/foxfs_tree.h>
#include "fs.h"
#include "messages.h"

struct foxfs_trans_handle;
struct foxfs_fs_info;

/* these are the possible values of struct foxfs_delayed_ref_node->action */
enum foxfs_delayed_ref_action {
	/* Add one backref to the tree */
	FOXFS_ADD_DELAYED_REF = 1,
	/* Delete one backref from the tree */
	FOXFS_DROP_DELAYED_REF,
	/* Record a full extent allocation */
	FOXFS_ADD_DELAYED_EXTENT,
	/* Not changing ref count on head ref */
	FOXFS_UPDATE_DELAYED_HEAD,
} __packed;

struct foxfs_data_ref {
	/* For EXTENT_DATA_REF */

	/* Inode which refers to this data extent */
	u64 objectid;

	/*
	 * file_offset - extent_offset
	 *
	 * file_offset is the key.offset of the EXTENT_DATA key.
	 * extent_offset is foxfs_file_extent_offset() of the EXTENT_DATA data.
	 */
	u64 offset;
};

struct foxfs_tree_ref {
	/*
	 * Level of this tree block.
	 *
	 * Shared for skinny (TREE_BLOCK_REF) and normal tree ref.
	 */
	int level;

	/* For non-skinny metadata, no special member needed */
};

struct foxfs_delayed_ref_node {
	struct rb_node ref_node;
	/*
	 * If action is FOXFS_ADD_DELAYED_REF, also link this node to
	 * ref_head->ref_add_list, then we do not need to iterate the
	 * refs rbtree in the corresponding delayed ref head
	 * (struct foxfs_delayed_ref_head::ref_tree).
	 */
	struct list_head add_list;

	/* the starting bytenr of the extent */
	u64 bytenr;

	/* the size of the extent */
	u64 num_bytes;

	/* seq number to keep track of insertion order */
	u64 seq;

	/* The ref_root for this ref */
	u64 ref_root;

	/*
	 * The parent for this ref, if this isn't set the ref_root is the
	 * reference owner.
	 */
	u64 parent;

	/* ref count on this data structure */
	refcount_t refs;

	/*
	 * how many refs is this entry adding or deleting.  For
	 * head refs, this may be a negative number because it is keeping
	 * track of the total mods done to the reference count.
	 * For individual refs, this will always be a positive number
	 *
	 * It may be more than one, since it is possible for a single
	 * parent to have more than one ref on an extent
	 */
	int ref_mod;

	unsigned int action:8;
	unsigned int type:8;

	union {
		struct foxfs_tree_ref tree_ref;
		struct foxfs_data_ref data_ref;
	};
};

struct foxfs_delayed_extent_op {
	struct foxfs_disk_key key;
	bool update_key;
	bool update_flags;
	u64 flags_to_set;
};

/*
 * the head refs are used to hold a lock on a given extent, which allows us
 * to make sure that only one process is running the delayed refs
 * at a time for a single extent.  They also store the sum of all the
 * reference count modifications we've queued up.
 */
struct foxfs_delayed_ref_head {
	u64 bytenr;
	u64 num_bytes;
	/*
	 * the mutex is held while running the refs, and it is also
	 * held when checking the sum of reference modifications.
	 */
	struct mutex mutex;

	refcount_t refs;

	/* Protects 'ref_tree' and 'ref_add_list'. */
	spinlock_t lock;
	struct rb_root_cached ref_tree;
	/* accumulate add FOXFS_ADD_DELAYED_REF nodes to this ref_add_list. */
	struct list_head ref_add_list;

	struct foxfs_delayed_extent_op *extent_op;

	/*
	 * This is used to track the final ref_mod from all the refs associated
	 * with this head ref, this is not adjusted as delayed refs are run,
	 * this is meant to track if we need to do the csum accounting or not.
	 */
	int total_ref_mod;

	/*
	 * This is the current outstanding mod references for this bytenr.  This
	 * is used with lookup_extent_info to get an accurate reference count
	 * for a bytenr, so it is adjusted as delayed refs are run so that any
	 * on disk reference count + ref_mod is accurate.
	 */
	int ref_mod;

	/*
	 * The root that triggered the allocation when must_insert_reserved is
	 * set to true.
	 */
	u64 owning_root;

	/*
	 * Track reserved bytes when setting must_insert_reserved.  On success
	 * or cleanup, we will need to free the reservation.
	 */
	u64 reserved_bytes;

	/* Tree block level, for metadata only. */
	u8 level;

	/*
	 * when a new extent is allocated, it is just reserved in memory
	 * The actual extent isn't inserted into the extent allocation tree
	 * until the delayed ref is processed.  must_insert_reserved is
	 * used to flag a delayed ref so the accounting can be updated
	 * when a full insert is done.
	 *
	 * It is possible the extent will be freed before it is ever
	 * inserted into the extent allocation tree.  In this case
	 * we need to update the in ram accounting to properly reflect
	 * the free has happened.
	 */
	bool must_insert_reserved;

	bool is_data;
	bool is_system;
	bool processing;
	/*
	 * Indicate if it's currently in the data structure that tracks head
	 * refs (struct foxfs_delayed_ref_root::head_refs).
	 */
	bool tracked;
};

enum foxfs_delayed_ref_flags {
	/* Indicate that we are flushing delayed refs for the commit */
	FOXFS_DELAYED_REFS_FLUSHING,
};

struct foxfs_delayed_ref_root {
	/*
	 * Track head references.
	 * The keys correspond to the logical address of the extent ("bytenr")
	 * right shifted by fs_info->sectorsize_bits. This is both to get a more
	 * dense index space (optimizes xarray structure) and because indexes in
	 * xarrays are of "unsigned long" type, meaning they are 32 bits wide on
	 * 32 bits platforms, limiting the extent range to 4G which is too low
	 * and makes it unusable (truncated index values) on 32 bits platforms.
	 * Protected by the spinlock 'lock' defined below.
	 */
	struct xarray head_refs;

	/*
	 * Track dirty extent records.
	 * The keys correspond to the logical address of the extent ("bytenr")
	 * right shifted by fs_info->sectorsize_bits, for same reasons as above.
	 */
	struct xarray dirty_extents;

	/*
	 * Protects the xarray head_refs, its entries and the following fields:
	 * num_heads, num_heads_ready, pending_csums and run_delayed_start.
	 */
	spinlock_t lock;

	/* Total number of head refs, protected by the spinlock 'lock'. */
	unsigned long num_heads;

	/*
	 * Total number of head refs ready for processing, protected by the
	 * spinlock 'lock'.
	 */
	unsigned long num_heads_ready;

	/*
	 * Track space reserved for deleting csums of data extents.
	 * Protected by the spinlock 'lock'.
	 */
	u64 pending_csums;

	unsigned long flags;

	/*
	 * Track from which bytenr to start searching ref heads.
	 * Protected by the spinlock 'lock'.
	 */
	u64 run_delayed_start;

	/*
	 * To make qgroup to skip given root.
	 * This is for snapshot, as foxfs_qgroup_inherit() will manually
	 * modify counters for snapshot and its source, so we should skip
	 * the snapshot in new_root/old_roots or it will get calculated twice
	 */
	u64 qgroup_to_skip;
};

enum foxfs_ref_type {
	FOXFS_REF_NOT_SET,
	FOXFS_REF_DATA,
	FOXFS_REF_METADATA,
} __packed;

struct foxfs_ref {
	enum foxfs_ref_type type;
	enum foxfs_delayed_ref_action action;

	/*
	 * Whether this extent should go through qgroup record.
	 *
	 * Normally false, but for certain cases like delayed subtree scan,
	 * setting this flag can hugely reduce qgroup overhead.
	 */
	bool skip_qgroup;

	u64 bytenr;
	u64 num_bytes;
	u64 owning_root;

	/*
	 * The root that owns the reference for this reference, this will be set
	 * or ->parent will be set, depending on what type of reference this is.
	 */
	u64 ref_root;

	/* Bytenr of the parent tree block */
	u64 parent;
	union {
		struct foxfs_data_ref data_ref;
		struct foxfs_tree_ref tree_ref;
	};

#ifdef CONFIG_FOXFS_DEBUG
	/* Through which root is this modification. */
	u64 real_root;
#endif
};

extern struct kmem_cache *foxfs_delayed_ref_head_cachep;
extern struct kmem_cache *foxfs_delayed_ref_node_cachep;
extern struct kmem_cache *foxfs_delayed_extent_op_cachep;

int __init foxfs_delayed_ref_init(void);
void __cold foxfs_delayed_ref_exit(void);

static inline u64 foxfs_calc_delayed_ref_bytes(const struct foxfs_fs_info *fs_info,
					       int num_delayed_refs)
{
	u64 num_bytes;

	num_bytes = foxfs_calc_insert_metadata_size(fs_info, num_delayed_refs);

	/*
	 * We have to check the mount option here because we could be enabling
	 * the free space tree for the first time and don't have the compat_ro
	 * option set yet.
	 *
	 * We need extra reservations if we have the free space tree because
	 * we'll have to modify that tree as well.
	 */
	if (foxfs_test_opt(fs_info, FREE_SPACE_TREE))
		num_bytes *= 2;

	return num_bytes;
}

static inline u64 foxfs_calc_delayed_ref_csum_bytes(const struct foxfs_fs_info *fs_info,
						    int num_csum_items)
{
	/*
	 * Deleting csum items does not result in new nodes/leaves and does not
	 * require changing the free space tree, only the csum tree, so this is
	 * all we need.
	 */
	return foxfs_calc_metadata_size(fs_info, num_csum_items);
}

void foxfs_init_tree_ref(struct foxfs_ref *generic_ref, int level, u64 mod_root,
			 bool skip_qgroup);
void foxfs_init_data_ref(struct foxfs_ref *generic_ref, u64 ino, u64 offset,
			 u64 mod_root, bool skip_qgroup);

static inline struct foxfs_delayed_extent_op *
foxfs_alloc_delayed_extent_op(void)
{
	return kmem_cache_alloc(foxfs_delayed_extent_op_cachep, GFP_NOFS);
}

static inline void
foxfs_free_delayed_extent_op(struct foxfs_delayed_extent_op *op)
{
	if (op)
		kmem_cache_free(foxfs_delayed_extent_op_cachep, op);
}

void foxfs_put_delayed_ref(struct foxfs_delayed_ref_node *ref);

static inline u64 foxfs_ref_head_to_space_flags(
				struct foxfs_delayed_ref_head *head_ref)
{
	if (head_ref->is_data)
		return FOXFS_BLOCK_GROUP_DATA;
	else if (head_ref->is_system)
		return FOXFS_BLOCK_GROUP_SYSTEM;
	return FOXFS_BLOCK_GROUP_METADATA;
}

static inline void foxfs_put_delayed_ref_head(struct foxfs_delayed_ref_head *head)
{
	if (refcount_dec_and_test(&head->refs))
		kmem_cache_free(foxfs_delayed_ref_head_cachep, head);
}

int foxfs_add_delayed_tree_ref(struct foxfs_trans_handle *trans,
			       struct foxfs_ref *generic_ref,
			       struct foxfs_delayed_extent_op *extent_op);
int foxfs_add_delayed_data_ref(struct foxfs_trans_handle *trans,
			       struct foxfs_ref *generic_ref,
			       u64 reserved);
int foxfs_add_delayed_extent_op(struct foxfs_trans_handle *trans,
				u64 bytenr, u64 num_bytes, u8 level,
				struct foxfs_delayed_extent_op *extent_op);
void foxfs_merge_delayed_refs(struct foxfs_fs_info *fs_info,
			      struct foxfs_delayed_ref_root *delayed_refs,
			      struct foxfs_delayed_ref_head *head);

struct foxfs_delayed_ref_head *
foxfs_find_delayed_ref_head(const struct foxfs_fs_info *fs_info,
			    struct foxfs_delayed_ref_root *delayed_refs,
			    u64 bytenr);
static inline void foxfs_delayed_ref_unlock(struct foxfs_delayed_ref_head *head)
{
	mutex_unlock(&head->mutex);
}
void foxfs_delete_ref_head(const struct foxfs_fs_info *fs_info,
			   struct foxfs_delayed_ref_root *delayed_refs,
			   struct foxfs_delayed_ref_head *head);

struct foxfs_delayed_ref_head *foxfs_select_ref_head(
		const struct foxfs_fs_info *fs_info,
		struct foxfs_delayed_ref_root *delayed_refs);
void foxfs_unselect_ref_head(struct foxfs_delayed_ref_root *delayed_refs,
			     struct foxfs_delayed_ref_head *head);
struct foxfs_delayed_ref_node *foxfs_select_delayed_ref(struct foxfs_delayed_ref_head *head);

int foxfs_check_delayed_seq(struct foxfs_fs_info *fs_info, u64 seq);

void foxfs_delayed_refs_rsv_release(struct foxfs_fs_info *fs_info, int nr_refs, int nr_csums);
void foxfs_update_delayed_refs_rsv(struct foxfs_trans_handle *trans);
void foxfs_inc_delayed_refs_rsv_bg_inserts(struct foxfs_fs_info *fs_info);
void foxfs_dec_delayed_refs_rsv_bg_inserts(struct foxfs_fs_info *fs_info);
void foxfs_inc_delayed_refs_rsv_bg_updates(struct foxfs_fs_info *fs_info);
void foxfs_dec_delayed_refs_rsv_bg_updates(struct foxfs_fs_info *fs_info);
int foxfs_delayed_refs_rsv_refill(struct foxfs_fs_info *fs_info,
				  enum foxfs_reserve_flush_enum flush);
bool foxfs_check_space_for_delayed_refs(struct foxfs_fs_info *fs_info);
bool foxfs_find_delayed_tree_ref(struct foxfs_delayed_ref_head *head,
				 u64 root, u64 parent);
void foxfs_destroy_delayed_refs(struct foxfs_transaction *trans);

static inline u64 foxfs_delayed_ref_owner(const struct foxfs_delayed_ref_node *node)
{
	if (node->type == FOXFS_EXTENT_DATA_REF_KEY ||
	    node->type == FOXFS_SHARED_DATA_REF_KEY)
		return node->data_ref.objectid;
	return node->tree_ref.level;
}

static inline u64 foxfs_delayed_ref_offset(const struct foxfs_delayed_ref_node *node)
{
	if (node->type == FOXFS_EXTENT_DATA_REF_KEY ||
	    node->type == FOXFS_SHARED_DATA_REF_KEY)
		return node->data_ref.offset;
	return 0;
}

static inline u8 foxfs_ref_type(const struct foxfs_ref *ref)
{
	ASSERT(ref->type == FOXFS_REF_DATA || ref->type == FOXFS_REF_METADATA);

	if (ref->type == FOXFS_REF_DATA) {
		if (ref->parent)
			return FOXFS_SHARED_DATA_REF_KEY;
		else
			return FOXFS_EXTENT_DATA_REF_KEY;
	} else {
		if (ref->parent)
			return FOXFS_SHARED_BLOCK_REF_KEY;
		else
			return FOXFS_TREE_BLOCK_REF_KEY;
	}

	return 0;
}

#endif
