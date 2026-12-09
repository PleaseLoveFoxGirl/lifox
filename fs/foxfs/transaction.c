// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/writeback.h>
#include <linux/pagemap.h>
#include <linux/blkdev.h>
#include <linux/uuid.h>
#include <linux/timekeeping.h>
#include "misc.h"
#include "ctree.h"
#include "disk-io.h"
#include "extent_io.h"
#include "transaction.h"
#include "locking.h"
#include "tree-log.h"
#include "volumes.h"
#include "dev-replace.h"
#include "qgroup.h"
#include "block-group.h"
#include "space-info.h"
#include "fs.h"
#include "accessors.h"
#include "extent-tree.h"
#include "root-tree.h"
#include "dir-item.h"
#include "uuid-tree.h"
#include "ioctl.h"
#include "relocation.h"
#include "scrub.h"
#include "ordered-data.h"
#include "delayed-inode.h"

static struct kmem_cache *foxfs_trans_handle_cachep;

enum {
	ENUM_BIT(TRANS_START),
	ENUM_BIT(TRANS_ATTACH),
	ENUM_BIT(TRANS_JOIN),
#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
	ENUM_BIT(TRANS_DUMMY),
#endif
	ENUM_BIT(TRANS_JOIN_NOSTART),
};

/* Those types need to hold sb intwrite lock. */
#define TRANS_SB_INTWRITER_MASK (TRANS_START | TRANS_JOIN)

#define TRANS_EXTWRITERS_MASK	(TRANS_START | TRANS_ATTACH)

/*
 * Transaction states and transitions
 *
 * No running transaction (fs tree blocks are not modified)
 * |
 * | To next stage:
 * |  Call start_transaction() variants. Except foxfs_join_transaction_nostart().
 * V
 * Transaction N [[TRANS_STATE_RUNNING]]
 * |
 * | New trans handles can be attached to transaction N by calling all
 * | start_transaction() variants.
 * |
 * | To next stage:
 * |  Call foxfs_commit_transaction() on any trans handle attached to
 * |  transaction N
 * V
 * Transaction N [[TRANS_STATE_COMMIT_PREP]]
 * |
 * | If there are simultaneous calls to foxfs_commit_transaction() one will win
 * | the race and the rest will wait for the winner to commit the transaction.
 * |
 * | The winner will wait for previous running transaction to completely finish
 * | if there is one.
 * |
 * Transaction N [[TRANS_STATE_COMMIT_START]]
 * |
 * | Then one of the following happens:
 * | - Wait for all other trans handle holders to release.
 * |   The foxfs_commit_transaction() caller will do the commit work.
 * | - Wait for current transaction to be committed by others.
 * |   Other foxfs_commit_transaction() caller will do the commit work.
 * |
 * | At this stage, only foxfs_join_transaction*() variants can attach
 * | to this running transaction.
 * | All other variants will wait for current one to finish and attach to
 * | transaction N+1.
 * |
 * | To next stage:
 * |  Caller is chosen to commit transaction N, and all other trans handle
 * |  haven been released.
 * V
 * Transaction N [[TRANS_STATE_COMMIT_DOING]]
 * |
 * | The heavy lifting transaction work is started.
 * | From running delayed refs (modifying extent tree) to creating pending
 * | snapshots, running qgroups.
 * | In short, modify supporting trees to reflect modifications of subvolume
 * | trees.
 * |
 * | At this stage, all start_transaction() calls will wait for this
 * | transaction to finish and attach to transaction N+1.
 * |
 * | To next stage:
 * |  Until all supporting trees are updated.
 * V
 * Transaction N [[TRANS_STATE_UNBLOCKED]]
 * |						    Transaction N+1
 * | All needed trees are modified, thus we only    [[TRANS_STATE_RUNNING]]
 * | need to write them back to disk and update	    |
 * | super blocks.				    |
 * |						    |
 * | At this stage, new transaction is allowed to   |
 * | start.					    |
 * | All new start_transaction() calls will be	    |
 * | attached to transid N+1.			    |
 * |						    |
 * | To next stage:				    |
 * |  Until all tree blocks and super blocks are    |
 * |  written to block devices			    |
 * V						    |
 * Transaction N [[TRANS_STATE_COMPLETED]]	    V
 *   All tree blocks and super blocks are written.  Transaction N+1
 *   This transaction is finished and all its	    [[TRANS_STATE_COMMIT_START]]
 *   data structures will be cleaned up.	    | Life goes on
 */
static const unsigned int foxfs_blocked_trans_types[TRANS_STATE_MAX] = {
	[TRANS_STATE_RUNNING]		= 0U,
	[TRANS_STATE_COMMIT_PREP]	= 0U,
	[TRANS_STATE_COMMIT_START]	= (TRANS_START | TRANS_ATTACH),
	[TRANS_STATE_COMMIT_DOING]	= (TRANS_START |
					   TRANS_ATTACH |
					   TRANS_JOIN |
					   TRANS_JOIN_NOSTART),
	[TRANS_STATE_UNBLOCKED]		= (TRANS_START |
					   TRANS_ATTACH |
					   TRANS_JOIN |
					   TRANS_JOIN_NOSTART),
	[TRANS_STATE_SUPER_COMMITTED]	= (TRANS_START |
					   TRANS_ATTACH |
					   TRANS_JOIN |
					   TRANS_JOIN_NOSTART),
	[TRANS_STATE_COMPLETED]		= (TRANS_START |
					   TRANS_ATTACH |
					   TRANS_JOIN |
					   TRANS_JOIN_NOSTART),
};

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
bool foxfs_is_dummy_transaction(const struct foxfs_trans_handle *trans)
{
	return trans->type == TRANS_DUMMY;
}

void foxfs_init_dummy_trans(struct foxfs_trans_handle *trans,
			    struct foxfs_fs_info *fs_info)
{
	memset(trans, 0, sizeof(*trans));
	trans->transid = 1;
	trans->type = TRANS_DUMMY;
	trans->fs_info = fs_info;
}
#endif

void foxfs_put_transaction(struct foxfs_transaction *transaction)
{
	if (refcount_dec_and_test(&transaction->use_count)) {
		BUG_ON(!list_empty(&transaction->list));
		WARN_ON(!xa_empty(&transaction->delayed_refs.head_refs));
		WARN_ON(!xa_empty(&transaction->delayed_refs.dirty_extents));
		if (transaction->delayed_refs.pending_csums)
			foxfs_err(transaction->fs_info,
				  "pending csums is %llu",
				  transaction->delayed_refs.pending_csums);
		/*
		 * If any block groups are found in ->deleted_bgs then it's
		 * because the transaction was aborted and a commit did not
		 * happen (things failed before writing the new superblock
		 * and calling foxfs_finish_extent_commit()), so we can not
		 * discard the physical locations of the block groups.
		 */
		while (!list_empty(&transaction->deleted_bgs)) {
			struct foxfs_block_group *cache;

			cache = list_first_entry(&transaction->deleted_bgs,
						 struct foxfs_block_group,
						 bg_list);
			/*
			 * Not strictly necessary to lock, as no other task will be using a
			 * block_group on the deleted_bgs list during a transaction abort.
			 */
			spin_lock(&transaction->fs_info->unused_bgs_lock);
			list_del_init(&cache->bg_list);
			spin_unlock(&transaction->fs_info->unused_bgs_lock);
			foxfs_unfreeze_block_group(cache);
			foxfs_put_block_group(cache);
		}
		WARN_ON(!list_empty(&transaction->dev_update_list));
		kfree(transaction);
	}
}

static noinline void switch_commit_roots(struct foxfs_trans_handle *trans)
{
	struct foxfs_transaction *cur_trans = trans->transaction;
	struct foxfs_fs_info *fs_info = trans->fs_info;
	struct foxfs_root *root, *tmp;

	/*
	 * At this point no one can be using this transaction to modify any tree
	 * and no one can start another transaction to modify any tree either.
	 */
	ASSERT(cur_trans->state == TRANS_STATE_COMMIT_DOING,
	       "cur_trans->state=%d", cur_trans->state);

	down_write(&fs_info->commit_root_sem);

	if (test_bit(FOXFS_FS_RELOC_RUNNING, &fs_info->flags))
		fs_info->last_reloc_trans = trans->transid;

	list_for_each_entry_safe(root, tmp, &cur_trans->switch_commits,
				 dirty_list) {
		list_del_init(&root->dirty_list);
		free_extent_buffer(root->commit_root);
		root->commit_root = foxfs_root_node(root);
		foxfs_extent_io_tree_release(&root->dirty_log_pages);
		foxfs_qgroup_clean_swapped_blocks(root);
	}

	/* We can free old roots now. */
	spin_lock(&cur_trans->dropped_roots_lock);
	while (!list_empty(&cur_trans->dropped_roots)) {
		root = list_first_entry(&cur_trans->dropped_roots,
					struct foxfs_root, root_list);
		list_del_init(&root->root_list);
		spin_unlock(&cur_trans->dropped_roots_lock);
		foxfs_free_log(trans, root);
		foxfs_drop_and_free_fs_root(fs_info, root);
		spin_lock(&cur_trans->dropped_roots_lock);
	}
	spin_unlock(&cur_trans->dropped_roots_lock);

	up_write(&fs_info->commit_root_sem);
}

static inline void extwriter_counter_inc(struct foxfs_transaction *trans,
					 unsigned int type)
{
	if (type & TRANS_EXTWRITERS_MASK)
		atomic_inc(&trans->num_extwriters);
}

static inline void extwriter_counter_dec(struct foxfs_transaction *trans,
					 unsigned int type)
{
	if (type & TRANS_EXTWRITERS_MASK)
		atomic_dec(&trans->num_extwriters);
}

static inline void extwriter_counter_init(struct foxfs_transaction *trans,
					  unsigned int type)
{
	atomic_set(&trans->num_extwriters, ((type & TRANS_EXTWRITERS_MASK) ? 1 : 0));
}

static inline int extwriter_counter_read(struct foxfs_transaction *trans)
{
	return atomic_read(&trans->num_extwriters);
}

/*
 * To be called after doing the chunk btree updates right after allocating a new
 * chunk (after foxfs_chunk_alloc_add_chunk_item() is called), when removing a
 * chunk after all chunk btree updates and after finishing the second phase of
 * chunk allocation (foxfs_create_pending_block_groups()) in case some block
 * group had its chunk item insertion delayed to the second phase.
 */
void foxfs_trans_release_chunk_metadata(struct foxfs_trans_handle *trans)
{
	struct foxfs_fs_info *fs_info = trans->fs_info;

	if (!trans->chunk_bytes_reserved)
		return;

	foxfs_block_rsv_release(fs_info, &fs_info->chunk_block_rsv,
				trans->chunk_bytes_reserved, NULL);
	trans->chunk_bytes_reserved = 0;
}

/*
 * either allocate a new transaction or hop into the existing one
 */
static noinline int join_transaction(struct foxfs_fs_info *fs_info,
				     unsigned int type)
{
	struct foxfs_transaction *cur_trans;

	spin_lock(&fs_info->trans_lock);
loop:
	/* The file system has been taken offline. No new transactions. */
	if (unlikely(FOXFS_FS_ERROR(fs_info))) {
		spin_unlock(&fs_info->trans_lock);
		return -EROFS;
	}

	cur_trans = fs_info->running_transaction;
	if (cur_trans) {
		if (TRANS_ABORTED(cur_trans)) {
			const int abort_error = cur_trans->aborted;

			spin_unlock(&fs_info->trans_lock);
			return abort_error;
		}
		if (foxfs_blocked_trans_types[cur_trans->state] & type) {
			spin_unlock(&fs_info->trans_lock);
			return -EBUSY;
		}
		refcount_inc(&cur_trans->use_count);
		atomic_inc(&cur_trans->num_writers);
		extwriter_counter_inc(cur_trans, type);
		spin_unlock(&fs_info->trans_lock);
		foxfs_lockdep_acquire(fs_info, foxfs_trans_num_writers);
		foxfs_lockdep_acquire(fs_info, foxfs_trans_num_extwriters);
		return 0;
	}
	spin_unlock(&fs_info->trans_lock);

	/*
	 * If we are ATTACH or TRANS_JOIN_NOSTART, we just want to catch the
	 * current transaction, and commit it. If there is no transaction, just
	 * return ENOENT.
	 */
	if (type == TRANS_ATTACH || type == TRANS_JOIN_NOSTART)
		return -ENOENT;

	cur_trans = kmalloc_obj(*cur_trans, GFP_NOFS);
	if (!cur_trans)
		return -ENOMEM;

	foxfs_lockdep_acquire(fs_info, foxfs_trans_num_writers);
	foxfs_lockdep_acquire(fs_info, foxfs_trans_num_extwriters);

	spin_lock(&fs_info->trans_lock);
	if (fs_info->running_transaction) {
		/*
		 * someone started a transaction after we unlocked.  Make sure
		 * to redo the checks above
		 */
		foxfs_lockdep_release(fs_info, foxfs_trans_num_extwriters);
		foxfs_lockdep_release(fs_info, foxfs_trans_num_writers);
		kfree(cur_trans);
		goto loop;
	} else if (unlikely(FOXFS_FS_ERROR(fs_info))) {
		spin_unlock(&fs_info->trans_lock);
		foxfs_lockdep_release(fs_info, foxfs_trans_num_extwriters);
		foxfs_lockdep_release(fs_info, foxfs_trans_num_writers);
		kfree(cur_trans);
		return -EROFS;
	}

	cur_trans->fs_info = fs_info;
	atomic_set(&cur_trans->pending_ordered, 0);
	init_waitqueue_head(&cur_trans->pending_wait);
	atomic_set(&cur_trans->num_writers, 1);
	extwriter_counter_init(cur_trans, type);
	init_waitqueue_head(&cur_trans->writer_wait);
	init_waitqueue_head(&cur_trans->commit_wait);
	cur_trans->state = TRANS_STATE_RUNNING;
	/*
	 * One for this trans handle, one so it will live on until we
	 * commit the transaction.
	 */
	refcount_set(&cur_trans->use_count, 2);
	cur_trans->flags = 0;
	cur_trans->start_time = ktime_get_seconds();

	memset(&cur_trans->delayed_refs, 0, sizeof(cur_trans->delayed_refs));

	xa_init(&cur_trans->delayed_refs.head_refs);
	xa_init(&cur_trans->delayed_refs.dirty_extents);

	/*
	 * although the tree mod log is per file system and not per transaction,
	 * the log must never go across transaction boundaries.
	 */
	smp_mb();
	if (!list_empty(&fs_info->tree_mod_seq_list))
		WARN(1, KERN_ERR "FOXFS: tree_mod_seq_list not empty when creating a fresh transaction\n");
	if (!RB_EMPTY_ROOT(&fs_info->tree_mod_log))
		WARN(1, KERN_ERR "FOXFS: tree_mod_log rb tree not empty when creating a fresh transaction\n");
	atomic64_set(&fs_info->tree_mod_seq, 0);

	spin_lock_init(&cur_trans->delayed_refs.lock);

	INIT_LIST_HEAD(&cur_trans->pending_snapshots);
	INIT_LIST_HEAD(&cur_trans->dev_update_list);
	INIT_LIST_HEAD(&cur_trans->switch_commits);
	INIT_LIST_HEAD(&cur_trans->dirty_bgs);
	INIT_LIST_HEAD(&cur_trans->dropped_roots);
	mutex_init(&cur_trans->dirty_bgs_update_mutex);
	spin_lock_init(&cur_trans->dirty_bgs_lock);
	INIT_LIST_HEAD(&cur_trans->deleted_bgs);
	spin_lock_init(&cur_trans->dropped_roots_lock);
	list_add_tail(&cur_trans->list, &fs_info->trans_list);
	foxfs_extent_io_tree_init(fs_info, &cur_trans->dirty_pages,
				  IO_TREE_TRANS_DIRTY_PAGES);
	foxfs_extent_io_tree_init(fs_info, &cur_trans->pinned_extents,
				  IO_TREE_FS_PINNED_EXTENTS);
	foxfs_set_fs_generation(fs_info, fs_info->generation + 1);
	cur_trans->transid = fs_info->generation;
	fs_info->running_transaction = cur_trans;
	cur_trans->aborted = 0;
	trace_foxfs_transaction_start(cur_trans);
	spin_unlock(&fs_info->trans_lock);

	return 0;
}

/*
 * This does all the record keeping required to make sure that a shareable root
 * is properly recorded in a given transaction.  This is required to make sure
 * the old root from before we joined the transaction is deleted when the
 * transaction commits.
 */
static int record_root_in_trans(struct foxfs_trans_handle *trans,
			       struct foxfs_root *root,
			       bool force)
{
	struct foxfs_fs_info *fs_info = root->fs_info;
	int ret = 0;

	lockdep_assert_held(&fs_info->reloc_mutex);

	if ((test_bit(FOXFS_ROOT_SHAREABLE, &root->state) &&
	    foxfs_get_root_last_trans(root) < trans->transid) || force) {
		WARN_ON(!force && root->commit_root != root->node);

		/*
		 * see below for IN_TRANS_SETUP usage rules
		 * we have the reloc mutex held now, so there
		 * is only one writer in this function
		 */
		set_bit(FOXFS_ROOT_IN_TRANS_SETUP, &root->state);

		/* make sure readers find IN_TRANS_SETUP before
		 * they find our root->last_trans update
		 */
		smp_wmb();

		spin_lock(&fs_info->fs_roots_radix_lock);
		if (foxfs_get_root_last_trans(root) == trans->transid && !force) {
			spin_unlock(&fs_info->fs_roots_radix_lock);
			clear_bit(FOXFS_ROOT_IN_TRANS_SETUP, &root->state);
			return 0;
		}
		radix_tree_tag_set(&fs_info->fs_roots_radix,
				   (unsigned long)foxfs_root_id(root),
				   FOXFS_ROOT_TRANS_TAG);
		spin_unlock(&fs_info->fs_roots_radix_lock);
		foxfs_set_root_last_trans(root, trans->transid);

		/* this is pretty tricky.  We don't want to
		 * take the relocation lock in foxfs_record_root_in_trans
		 * unless we're really doing the first setup for this root in
		 * this transaction.
		 *
		 * Normally we'd use root->last_trans as a flag to decide
		 * if we want to take the expensive mutex.
		 *
		 * But, we have to set root->last_trans before we
		 * init the relocation root, otherwise, we trip over warnings
		 * in ctree.c.  The solution used here is to flag ourselves
		 * with root IN_TRANS_SETUP.  When this is 1, we're still
		 * fixing up the reloc trees and everyone must wait.
		 *
		 * When this is zero, they can trust root->last_trans and fly
		 * through foxfs_record_root_in_trans without having to take the
		 * lock.  smp_wmb() makes sure that all the writes above are
		 * done before we pop in the zero below
		 *
		 * If @force is true, it means the call is from
		 * qgroup_account_snapshot(), which only requires radix tree
		 * tracking.
		 * We should not force reloc root creation here, as the root
		 * may have already been modified, and in that case
		 * root->commit_root has already been dropped.
		 *
		 * Using that commit root will cause the reloc root to refer
		 * to a deleted extent, causing extent tree corruption.
		 */
		if (!force)
			ret = foxfs_init_reloc_root(trans, root);
		smp_mb__before_atomic();
		clear_bit(FOXFS_ROOT_IN_TRANS_SETUP, &root->state);
	}
	return ret;
}


void foxfs_add_dropped_root(struct foxfs_trans_handle *trans,
			    struct foxfs_root *root)
{
	struct foxfs_fs_info *fs_info = root->fs_info;
	struct foxfs_transaction *cur_trans = trans->transaction;

	/* Add ourselves to the transaction dropped list */
	spin_lock(&cur_trans->dropped_roots_lock);
	list_add_tail(&root->root_list, &cur_trans->dropped_roots);
	spin_unlock(&cur_trans->dropped_roots_lock);

	/* Make sure we don't try to update the root at commit time */
	spin_lock(&fs_info->fs_roots_radix_lock);
	radix_tree_tag_clear(&fs_info->fs_roots_radix,
			     (unsigned long)foxfs_root_id(root),
			     FOXFS_ROOT_TRANS_TAG);
	spin_unlock(&fs_info->fs_roots_radix_lock);
}

int foxfs_record_root_in_trans(struct foxfs_trans_handle *trans,
			       struct foxfs_root *root)
{
	struct foxfs_fs_info *fs_info = root->fs_info;
	int ret;

	if (!test_bit(FOXFS_ROOT_SHAREABLE, &root->state))
		return 0;

	/*
	 * see record_root_in_trans for comments about IN_TRANS_SETUP usage
	 * and barriers
	 */
	if (foxfs_get_root_last_trans(root) == trans->transid) {
		smp_rmb();
		if (!test_bit(FOXFS_ROOT_IN_TRANS_SETUP, &root->state))
			return 0;
	}

	mutex_lock(&fs_info->reloc_mutex);
	ret = record_root_in_trans(trans, root, false);
	mutex_unlock(&fs_info->reloc_mutex);

	return ret;
}

static inline int is_transaction_blocked(struct foxfs_transaction *trans)
{
	return (trans->state >= TRANS_STATE_COMMIT_START &&
		trans->state < TRANS_STATE_UNBLOCKED &&
		!TRANS_ABORTED(trans));
}

/* wait for commit against the current transaction to become unblocked
 * when this is done, it is safe to start a new transaction, but the current
 * transaction might not be fully on disk.
 */
static void wait_current_trans(struct foxfs_fs_info *fs_info, unsigned int type)
{
	struct foxfs_transaction *cur_trans;

	spin_lock(&fs_info->trans_lock);
	cur_trans = fs_info->running_transaction;
	if (cur_trans && is_transaction_blocked(cur_trans) &&
	    (foxfs_blocked_trans_types[cur_trans->state] & type)) {
		refcount_inc(&cur_trans->use_count);
		spin_unlock(&fs_info->trans_lock);

		foxfs_might_wait_for_state(fs_info, FOXFS_LOCKDEP_TRANS_UNBLOCKED);
		wait_event(fs_info->transaction_wait,
			   cur_trans->state >= TRANS_STATE_UNBLOCKED ||
			   TRANS_ABORTED(cur_trans));
		foxfs_put_transaction(cur_trans);
	} else {
		spin_unlock(&fs_info->trans_lock);
	}
}

static bool may_wait_transaction(struct foxfs_fs_info *fs_info, int type)
{
	if (test_bit(FOXFS_FS_LOG_RECOVERING, &fs_info->flags))
		return false;

	if (type == TRANS_START)
		return true;

	return false;
}

static inline bool need_reserve_reloc_root(struct foxfs_root *root)
{
	struct foxfs_fs_info *fs_info = root->fs_info;

	if (!fs_info->reloc_ctl ||
	    !test_bit(FOXFS_ROOT_SHAREABLE, &root->state) ||
	    foxfs_root_id(root) == FOXFS_TREE_RELOC_OBJECTID ||
	    root->reloc_root)
		return false;

	return true;
}

static int foxfs_reserve_trans_metadata(struct foxfs_fs_info *fs_info,
					enum foxfs_reserve_flush_enum flush,
					u64 num_bytes,
					u64 *delayed_refs_bytes)
{
	struct foxfs_space_info *si = fs_info->trans_block_rsv.space_info;
	u64 bytes = num_bytes + *delayed_refs_bytes;
	int ret;

	/*
	 * We want to reserve all the bytes we may need all at once, so we only
	 * do 1 enospc flushing cycle per transaction start.
	 */
	ret = foxfs_reserve_metadata_bytes(si, bytes, flush);

	/*
	 * If we are an emergency flush, which can steal from the global block
	 * reserve, then attempt to not reserve space for the delayed refs, as
	 * we will consume space for them from the global block reserve.
	 */
	if (ret && flush == FOXFS_RESERVE_FLUSH_ALL_STEAL) {
		bytes -= *delayed_refs_bytes;
		*delayed_refs_bytes = 0;
		ret = foxfs_reserve_metadata_bytes(si, bytes, flush);
	}

	return ret;
}

static struct foxfs_trans_handle *
start_transaction(struct foxfs_root *root, unsigned int num_items,
		  unsigned int type, enum foxfs_reserve_flush_enum flush,
		  bool enforce_qgroups)
{
	struct foxfs_fs_info *fs_info = root->fs_info;
	struct foxfs_block_rsv *delayed_refs_rsv = &fs_info->delayed_refs_rsv;
	struct foxfs_block_rsv *trans_rsv = &fs_info->trans_block_rsv;
	struct foxfs_trans_handle *h;
	struct foxfs_transaction *cur_trans;
	u64 num_bytes = 0;
	u64 qgroup_reserved = 0;
	u64 delayed_refs_bytes = 0;
	bool reloc_reserved = false;
	bool do_chunk_alloc = false;
	int ret;

	/* The type must be a single TRANS_* bit set. */
	ASSERT(has_single_bit_set(type));

	if (unlikely(FOXFS_FS_ERROR(fs_info)))
		return ERR_PTR(-EROFS);

	if (current->journal_info) {
		WARN_ON(type & TRANS_EXTWRITERS_MASK);
		h = current->journal_info;
		refcount_inc(&h->use_count);
		WARN_ON(refcount_read(&h->use_count) > 2);
		h->orig_rsv = h->block_rsv;
		h->block_rsv = NULL;
		goto got_it;
	}

	/*
	 * Do the reservation before we join the transaction so we can do all
	 * the appropriate flushing if need be.
	 */
	if (num_items && root != fs_info->chunk_root) {
		qgroup_reserved = (num_items << fs_info->nodesize_bits);
		/*
		 * Use prealloc for now, as there might be a currently running
		 * transaction that could free this reserved space prematurely
		 * by committing.
		 */
		ret = foxfs_qgroup_reserve_meta_prealloc(root, qgroup_reserved,
							 enforce_qgroups, false);
		if (ret)
			return ERR_PTR(ret);

		num_bytes = foxfs_calc_insert_metadata_size(fs_info, num_items);
		/*
		 * If we plan to insert/update/delete "num_items" from a btree,
		 * we will also generate delayed refs for extent buffers in the
		 * respective btree paths, so reserve space for the delayed refs
		 * that will be generated by the caller as it modifies btrees.
		 * Try to reserve them to avoid excessive use of the global
		 * block reserve.
		 */
		delayed_refs_bytes = foxfs_calc_delayed_ref_bytes(fs_info, num_items);

		/*
		 * Do the reservation for the relocation root creation
		 */
		if (need_reserve_reloc_root(root)) {
			num_bytes += fs_info->nodesize;
			reloc_reserved = true;
		}

		ret = foxfs_reserve_trans_metadata(fs_info, flush, num_bytes,
						   &delayed_refs_bytes);
		if (ret)
			goto reserve_fail;

		foxfs_block_rsv_add_bytes(trans_rsv, num_bytes, true);

		if (trans_rsv->space_info->force_alloc)
			do_chunk_alloc = true;
	} else if (num_items == 0 && flush == FOXFS_RESERVE_FLUSH_ALL &&
		   !foxfs_block_rsv_full(delayed_refs_rsv)) {
		/*
		 * Some people call with foxfs_start_transaction(root, 0)
		 * because they can be throttled, but have some other mechanism
		 * for reserving space.  We still want these guys to refill the
		 * delayed block_rsv so just add 1 items worth of reservation
		 * here.
		 */
		ret = foxfs_delayed_refs_rsv_refill(fs_info, flush);
		if (ret == -EAGAIN) {
			ASSERT(foxfs_is_zoned(fs_info));
			ret = foxfs_commit_current_transaction(root);
			if (ret)
				goto reserve_fail;
			ret = foxfs_delayed_refs_rsv_refill(fs_info, flush);
		}

		if (ret)
			goto reserve_fail;
	}
again:
	h = kmem_cache_zalloc(foxfs_trans_handle_cachep, GFP_NOFS);
	if (!h) {
		ret = -ENOMEM;
		goto alloc_fail;
	}

	/*
	 * Only TRANS_START and TRANS_JOIN require sb intwrite lock.
	 *
	 * If we are ATTACH, it means we just want to catch the current
	 * transaction and commit it, so we needn't do sb_start_intwrite().
	 */
	if (type & TRANS_SB_INTWRITER_MASK)
		sb_start_intwrite(fs_info->sb);

	if (may_wait_transaction(fs_info, type))
		wait_current_trans(fs_info, type);

	do {
		ret = join_transaction(fs_info, type);
		if (ret == -EBUSY) {
			wait_current_trans(fs_info, type);
			if (unlikely(type == TRANS_ATTACH ||
				     type == TRANS_JOIN_NOSTART))
				ret = -ENOENT;
		}
	} while (ret == -EBUSY);

	if (ret < 0)
		goto join_fail;

	cur_trans = fs_info->running_transaction;

	h->transid = cur_trans->transid;
	h->transaction = cur_trans;
	refcount_set(&h->use_count, 1);
	h->fs_info = root->fs_info;

	h->type = type;
	INIT_LIST_HEAD(&h->new_bgs);
	foxfs_init_metadata_block_rsv(fs_info, &h->delayed_rsv, FOXFS_BLOCK_RSV_DELREFS);

	smp_mb();
	if (cur_trans->state >= TRANS_STATE_COMMIT_START &&
	    may_wait_transaction(fs_info, type)) {
		current->journal_info = h;
		foxfs_commit_transaction(h);
		goto again;
	}

	if (num_bytes) {
		trace_foxfs_space_reservation(fs_info, "transaction",
					      h->transid, num_bytes, 1);
		h->block_rsv = trans_rsv;
		h->bytes_reserved = num_bytes;
		if (delayed_refs_bytes > 0) {
			trace_foxfs_space_reservation(fs_info,
						      "local_delayed_refs_rsv",
						      h->transid,
						      delayed_refs_bytes, 1);
			h->delayed_refs_bytes_reserved = delayed_refs_bytes;
			foxfs_block_rsv_add_bytes(&h->delayed_rsv, delayed_refs_bytes, true);
			delayed_refs_bytes = 0;
		}
		h->reloc_reserved = reloc_reserved;
	}

got_it:
	if (!current->journal_info)
		current->journal_info = h;

	/*
	 * If the space_info is marked ALLOC_FORCE then we'll get upgraded to
	 * ALLOC_FORCE the first run through, and then we won't allocate for
	 * anybody else who races in later.  We don't care about the return
	 * value here.
	 */
	if (do_chunk_alloc && num_bytes) {
		struct foxfs_space_info *space_info = h->block_rsv->space_info;
		u64 flags = space_info->flags;

		foxfs_chunk_alloc(h, space_info, foxfs_get_alloc_profile(fs_info, flags),
				  CHUNK_ALLOC_NO_FORCE);
	}

	/*
	 * foxfs_record_root_in_trans() needs to alloc new extents, and may
	 * call foxfs_join_transaction() while we're also starting a
	 * transaction.
	 *
	 * Thus it need to be called after current->journal_info initialized,
	 * or we can deadlock.
	 */
	ret = foxfs_record_root_in_trans(h, root);
	if (ret) {
		/*
		 * The transaction handle is fully initialized and linked with
		 * other structures so it needs to be ended in case of errors,
		 * not just freed.
		 */
		foxfs_end_transaction(h);
		goto reserve_fail;
	}
	/*
	 * Now that we have found a transaction to be a part of, convert the
	 * qgroup reservation from prealloc to pertrans. A different transaction
	 * can't race in and free our pertrans out from under us.
	 */
	if (qgroup_reserved)
		foxfs_qgroup_convert_reserved_meta(root, qgroup_reserved);

	return h;

join_fail:
	if (type & TRANS_SB_INTWRITER_MASK)
		sb_end_intwrite(fs_info->sb);
	kmem_cache_free(foxfs_trans_handle_cachep, h);
alloc_fail:
	if (num_bytes)
		foxfs_block_rsv_release(fs_info, trans_rsv, num_bytes, NULL);
	if (delayed_refs_bytes)
		foxfs_space_info_free_bytes_may_use(trans_rsv->space_info, delayed_refs_bytes);
reserve_fail:
	foxfs_qgroup_free_meta_prealloc(root, qgroup_reserved);
	return ERR_PTR(ret);
}

struct foxfs_trans_handle *foxfs_start_transaction(struct foxfs_root *root,
						   unsigned int num_items)
{
	return start_transaction(root, num_items, TRANS_START,
				 FOXFS_RESERVE_FLUSH_ALL, true);
}

struct foxfs_trans_handle *foxfs_start_transaction_fallback_global_rsv(
					struct foxfs_root *root,
					unsigned int num_items)
{
	return start_transaction(root, num_items, TRANS_START,
				 FOXFS_RESERVE_FLUSH_ALL_STEAL, false);
}

struct foxfs_trans_handle *foxfs_join_transaction(struct foxfs_root *root)
{
	return start_transaction(root, 0, TRANS_JOIN, FOXFS_RESERVE_NO_FLUSH,
				 true);
}

/*
 * Similar to regular join but it never starts a transaction when none is
 * running or when there's a running one at a state >= TRANS_STATE_UNBLOCKED.
 * This is similar to foxfs_attach_transaction() but it allows the join to
 * happen if the transaction commit already started but it's not yet in the
 * "doing" phase (the state is < TRANS_STATE_COMMIT_DOING).
 */
struct foxfs_trans_handle *foxfs_join_transaction_nostart(struct foxfs_root *root)
{
	return start_transaction(root, 0, TRANS_JOIN_NOSTART,
				 FOXFS_RESERVE_NO_FLUSH, true);
}

/*
 * Catch the running transaction.
 *
 * It is used when we want to commit the current the transaction, but
 * don't want to start a new one.
 *
 * Note: If this function return -ENOENT, it just means there is no
 * running transaction. But it is possible that the inactive transaction
 * is still in the memory, not fully on disk. If you hope there is no
 * inactive transaction in the fs when -ENOENT is returned, you should
 * invoke
 *     foxfs_attach_transaction_barrier()
 */
struct foxfs_trans_handle *foxfs_attach_transaction(struct foxfs_root *root)
{
	return start_transaction(root, 0, TRANS_ATTACH,
				 FOXFS_RESERVE_NO_FLUSH, true);
}

/*
 * Catch the running transaction.
 *
 * It is similar to the above function, the difference is this one
 * will wait for all the inactive transactions until they fully
 * complete.
 */
struct foxfs_trans_handle *
foxfs_attach_transaction_barrier(struct foxfs_root *root)
{
	struct foxfs_trans_handle *trans;

	trans = start_transaction(root, 0, TRANS_ATTACH,
				  FOXFS_RESERVE_NO_FLUSH, true);
	if (trans == ERR_PTR(-ENOENT)) {
		int ret;

		ret = foxfs_wait_for_commit(root->fs_info, 0);
		if (ret)
			return ERR_PTR(ret);
	}

	return trans;
}

/* Wait for a transaction commit to reach at least the given state. */
static noinline void wait_for_commit(struct foxfs_transaction *commit,
				     const enum foxfs_trans_state min_state)
{
	struct foxfs_fs_info *fs_info = commit->fs_info;
	u64 transid = commit->transid;
	bool put = false;

	/*
	 * At the moment this function is called with min_state either being
	 * TRANS_STATE_COMPLETED or TRANS_STATE_SUPER_COMMITTED.
	 */
	if (min_state == TRANS_STATE_COMPLETED)
		foxfs_might_wait_for_state(fs_info, FOXFS_LOCKDEP_TRANS_COMPLETED);
	else
		foxfs_might_wait_for_state(fs_info, FOXFS_LOCKDEP_TRANS_SUPER_COMMITTED);

	while (1) {
		wait_event(commit->commit_wait, commit->state >= min_state);
		if (put)
			foxfs_put_transaction(commit);

		if (min_state < TRANS_STATE_COMPLETED)
			break;

		/*
		 * A transaction isn't really completed until all of the
		 * previous transactions are completed, but with fsync we can
		 * end up with SUPER_COMMITTED transactions before a COMPLETED
		 * transaction. Wait for those.
		 */

		spin_lock(&fs_info->trans_lock);
		commit = list_first_entry_or_null(&fs_info->trans_list,
						  struct foxfs_transaction,
						  list);
		if (!commit || commit->transid > transid) {
			spin_unlock(&fs_info->trans_lock);
			break;
		}
		refcount_inc(&commit->use_count);
		put = true;
		spin_unlock(&fs_info->trans_lock);
	}
}

int foxfs_wait_for_commit(struct foxfs_fs_info *fs_info, u64 transid)
{
	struct foxfs_transaction *cur_trans = NULL, *t;
	int ret = 0;

	if (transid) {
		if (transid <= foxfs_get_last_trans_committed(fs_info))
			return 0;

		/* find specified transaction */
		spin_lock(&fs_info->trans_lock);
		list_for_each_entry(t, &fs_info->trans_list, list) {
			if (t->transid == transid) {
				cur_trans = t;
				refcount_inc(&cur_trans->use_count);
				ret = 0;
				break;
			}
			if (t->transid > transid) {
				ret = 0;
				break;
			}
		}
		spin_unlock(&fs_info->trans_lock);

		/*
		 * The specified transaction doesn't exist, or we
		 * raced with foxfs_commit_transaction
		 */
		if (!cur_trans) {
			if (transid > foxfs_get_last_trans_committed(fs_info))
				ret = -EINVAL;
			return ret;
		}
	} else {
		/* find newest transaction that is committing | committed */
		spin_lock(&fs_info->trans_lock);
		list_for_each_entry_reverse(t, &fs_info->trans_list,
					    list) {
			if (t->state >= TRANS_STATE_COMMIT_START) {
				if (t->state == TRANS_STATE_COMPLETED)
					break;
				cur_trans = t;
				refcount_inc(&cur_trans->use_count);
				break;
			}
		}
		spin_unlock(&fs_info->trans_lock);
		/* Nothing committing or committed. */
		if (!cur_trans)
			return ret;
	}

	wait_for_commit(cur_trans, TRANS_STATE_COMPLETED);
	ret = cur_trans->aborted;
	foxfs_put_transaction(cur_trans);

	return ret;
}

void foxfs_throttle(struct foxfs_fs_info *fs_info)
{
	wait_current_trans(fs_info, TRANS_START);
}

bool foxfs_should_end_transaction(struct foxfs_trans_handle *trans)
{
	struct foxfs_transaction *cur_trans = trans->transaction;

	if (cur_trans->state >= TRANS_STATE_COMMIT_START ||
	    test_bit(FOXFS_DELAYED_REFS_FLUSHING, &cur_trans->delayed_refs.flags))
		return true;

	if (foxfs_check_space_for_delayed_refs(trans->fs_info))
		return true;

	return !!foxfs_block_rsv_check(&trans->fs_info->global_block_rsv, 50);
}

static void foxfs_trans_release_metadata(struct foxfs_trans_handle *trans)

{
	struct foxfs_fs_info *fs_info = trans->fs_info;

	if (!trans->block_rsv) {
		ASSERT(trans->bytes_reserved == 0,
		       "trans->bytes_reserved=%llu", trans->bytes_reserved);
		ASSERT(trans->delayed_refs_bytes_reserved == 0,
		       "trans->delayed_refs_bytes_reserved=%llu",
		       trans->delayed_refs_bytes_reserved);
		return;
	}

	if (!trans->bytes_reserved) {
		ASSERT(trans->delayed_refs_bytes_reserved == 0,
		       "trans->delayed_refs_bytes_reserved=%llu",
		       trans->delayed_refs_bytes_reserved);
		return;
	}

	ASSERT(trans->block_rsv == &fs_info->trans_block_rsv);
	trace_foxfs_space_reservation(fs_info, "transaction",
				      trans->transid, trans->bytes_reserved, 0);
	foxfs_block_rsv_release(fs_info, trans->block_rsv,
				trans->bytes_reserved, NULL);
	trans->bytes_reserved = 0;

	if (!trans->delayed_refs_bytes_reserved)
		return;

	trace_foxfs_space_reservation(fs_info, "local_delayed_refs_rsv",
				      trans->transid,
				      trans->delayed_refs_bytes_reserved, 0);
	foxfs_block_rsv_release(fs_info, &trans->delayed_rsv,
				trans->delayed_refs_bytes_reserved, NULL);
	trans->delayed_refs_bytes_reserved = 0;
}

static int __foxfs_end_transaction(struct foxfs_trans_handle *trans,
				   int throttle)
{
	struct foxfs_fs_info *info = trans->fs_info;
	struct foxfs_transaction *cur_trans = trans->transaction;
	int ret = 0;

	if (refcount_read(&trans->use_count) > 1) {
		refcount_dec(&trans->use_count);
		trans->block_rsv = trans->orig_rsv;
		return 0;
	}

	foxfs_trans_release_metadata(trans);
	trans->block_rsv = NULL;

	foxfs_create_pending_block_groups(trans);

	foxfs_trans_release_chunk_metadata(trans);

	if (trans->type & TRANS_SB_INTWRITER_MASK)
		sb_end_intwrite(info->sb);

	/*
	 * Uninhibit extent buffer writeback before decrementing num_writers,
	 * since the decrement wakes the committing thread which needs all
	 * buffers uninhibited to write them to disk.
	 */
	foxfs_uninhibit_all_eb_writeback(trans);

	WARN_ON(cur_trans != info->running_transaction);
	WARN_ON(atomic_read(&cur_trans->num_writers) < 1);
	atomic_dec(&cur_trans->num_writers);
	extwriter_counter_dec(cur_trans, trans->type);

	cond_wake_up(&cur_trans->writer_wait);

	foxfs_lockdep_release(info, foxfs_trans_num_extwriters);
	foxfs_lockdep_release(info, foxfs_trans_num_writers);

	foxfs_put_transaction(cur_trans);

	if (current->journal_info == trans)
		current->journal_info = NULL;

	if (throttle)
		foxfs_run_delayed_iputs(info);

	if (unlikely(TRANS_ABORTED(trans) || FOXFS_FS_ERROR(info))) {
		wake_up_process(info->transaction_kthread);
		if (TRANS_ABORTED(trans))
			ret = trans->aborted;
		else
			ret = -EROFS;
	}

	kmem_cache_free(foxfs_trans_handle_cachep, trans);
	return ret;
}

int foxfs_end_transaction(struct foxfs_trans_handle *trans)
{
	return __foxfs_end_transaction(trans, 0);
}

int foxfs_end_transaction_throttle(struct foxfs_trans_handle *trans)
{
	return __foxfs_end_transaction(trans, 1);
}

/*
 * when btree blocks are allocated, they have some corresponding bits set for
 * them in one of two extent_io trees.  This is used to make sure all of
 * those extents are sent to disk but does not wait on them
 */
int foxfs_write_marked_extents(struct foxfs_fs_info *fs_info,
			       struct extent_io_tree *dirty_pages, int mark)
{
	int ret = 0;
	struct address_space *mapping = fs_info->btree_inode->i_mapping;
	struct extent_state *cached_state = NULL;
	u64 start = 0;
	u64 end;

	while (foxfs_find_first_extent_bit(dirty_pages, start, &start, &end,
					   mark, &cached_state)) {
		bool wait_writeback = false;

		ret = foxfs_convert_extent_bit(dirty_pages, start, end,
					       EXTENT_NEED_WAIT,
					       mark, &cached_state);
		/*
		 * convert_extent_bit can return -ENOMEM, which is most of the
		 * time a temporary error. So when it happens, ignore the error
		 * and wait for writeback of this range to finish - because we
		 * failed to set the bit EXTENT_NEED_WAIT for the range, a call
		 * to __foxfs_wait_marked_extents() would not know that
		 * writeback for this range started and therefore wouldn't
		 * wait for it to finish - we don't want to commit a
		 * superblock that points to btree nodes/leafs for which
		 * writeback hasn't finished yet (and without errors).
		 * We cleanup any entries left in the io tree when committing
		 * the transaction (through extent_io_tree_release()).
		 */
		if (ret == -ENOMEM) {
			ret = 0;
			wait_writeback = true;
		}
		if (!ret)
			ret = filemap_fdatawrite_range(mapping, start, end);
		if (!ret && wait_writeback)
			foxfs_btree_wait_writeback_range(fs_info, start, end);
		foxfs_free_extent_state(cached_state);
		if (ret)
			break;
		cached_state = NULL;
		cond_resched();
		start = end + 1;
	}
	return ret;
}

/*
 * when btree blocks are allocated, they have some corresponding bits set for
 * them in one of two extent_io trees.  This is used to make sure all of
 * those extents are on disk for transaction or log commit.  We wait
 * on all the pages and clear them from the dirty pages state tree
 */
static int __foxfs_wait_marked_extents(struct foxfs_fs_info *fs_info,
				       struct extent_io_tree *dirty_pages)
{
	struct extent_state *cached_state = NULL;
	u64 start = 0;
	u64 end;
	int ret = 0;

	while (foxfs_find_first_extent_bit(dirty_pages, start, &start, &end,
					   EXTENT_NEED_WAIT, &cached_state)) {
		/*
		 * Ignore -ENOMEM errors returned by clear_extent_bit().
		 * When committing the transaction, we'll remove any entries
		 * left in the io tree. For a log commit, we don't remove them
		 * after committing the log because the tree can be accessed
		 * concurrently - we do it only at transaction commit time when
		 * it's safe to do it (through extent_io_tree_release()).
		 */
		ret = foxfs_clear_extent_bit(dirty_pages, start, end,
					     EXTENT_NEED_WAIT, &cached_state);
		if (ret == -ENOMEM)
			ret = 0;
		if (!ret)
			foxfs_btree_wait_writeback_range(fs_info, start, end);
		foxfs_free_extent_state(cached_state);
		if (ret)
			break;
		cached_state = NULL;
		cond_resched();
		start = end + 1;
	}
	return ret;
}

static int foxfs_wait_extents(struct foxfs_fs_info *fs_info,
		       struct extent_io_tree *dirty_pages)
{
	bool errors = false;
	int ret;

	ret = __foxfs_wait_marked_extents(fs_info, dirty_pages);
	if (test_and_clear_bit(FOXFS_FS_BTREE_ERR, &fs_info->flags))
		errors = true;

	if (errors && !ret)
		ret = -EIO;
	return ret;
}

int foxfs_wait_tree_log_extents(struct foxfs_root *log_root, int mark)
{
	struct foxfs_fs_info *fs_info = log_root->fs_info;
	struct extent_io_tree *dirty_pages = &log_root->dirty_log_pages;
	bool errors = false;
	int ret;

	ASSERT(foxfs_root_id(log_root) == FOXFS_TREE_LOG_OBJECTID,
	       "root_id(log_root)=%llu", foxfs_root_id(log_root));

	ret = __foxfs_wait_marked_extents(fs_info, dirty_pages);
	if ((mark & EXTENT_DIRTY_LOG1) &&
	    test_and_clear_bit(FOXFS_FS_LOG1_ERR, &fs_info->flags))
		errors = true;

	if ((mark & EXTENT_DIRTY_LOG2) &&
	    test_and_clear_bit(FOXFS_FS_LOG2_ERR, &fs_info->flags))
		errors = true;

	if (errors && !ret)
		ret = -EIO;
	return ret;
}

/*
 * When btree blocks are allocated the corresponding extents are marked dirty.
 * This function ensures such extents are persisted on disk for transaction or
 * log commit.
 *
 * @trans: transaction whose dirty pages we'd like to write
 */
static int foxfs_write_and_wait_transaction(struct foxfs_trans_handle *trans)
{
	int ret;
	int ret2;
	struct extent_io_tree *dirty_pages = &trans->transaction->dirty_pages;
	struct foxfs_fs_info *fs_info = trans->fs_info;
	struct blk_plug plug;

	blk_start_plug(&plug);
	ret = foxfs_write_marked_extents(fs_info, dirty_pages, EXTENT_DIRTY);
	blk_finish_plug(&plug);
	ret2 = foxfs_wait_extents(fs_info, dirty_pages);

	if (ret)
		return ret;
	if (ret2)
		return ret2;

	foxfs_extent_io_tree_release(&trans->transaction->dirty_pages);
	return 0;
}

/*
 * this is used to update the root pointer in the tree of tree roots.
 *
 * But, in the case of the extent allocation tree, updating the root
 * pointer may allocate blocks which may change the root of the extent
 * allocation tree.
 *
 * So, this loops and repeats and makes sure the cowonly root didn't
 * change while the root pointer was being updated in the metadata.
 */
static int update_cowonly_root(struct foxfs_trans_handle *trans,
			       struct foxfs_root *root)
{
	int ret;
	u64 old_root_bytenr;
	u64 old_root_used;
	struct foxfs_fs_info *fs_info = root->fs_info;
	struct foxfs_root *tree_root = fs_info->tree_root;

	old_root_used = foxfs_root_used(&root->root_item);

	while (1) {
		old_root_bytenr = foxfs_root_bytenr(&root->root_item);
		if (old_root_bytenr == root->node->start &&
		    old_root_used == foxfs_root_used(&root->root_item))
			break;

		foxfs_set_root_node(&root->root_item, root->node);
		ret = foxfs_update_root(trans, tree_root,
					&root->root_key,
					&root->root_item);
		if (ret)
			return ret;

		old_root_used = foxfs_root_used(&root->root_item);
	}

	return 0;
}

/*
 * update all the cowonly tree roots on disk
 *
 * The error handling in this function may not be obvious. Any of the
 * failures will cause the file system to go offline. We still need
 * to clean up the delayed refs.
 */
static noinline int commit_cowonly_roots(struct foxfs_trans_handle *trans)
{
	struct foxfs_fs_info *fs_info = trans->fs_info;
	struct list_head *dirty_bgs = &trans->transaction->dirty_bgs;
	struct extent_buffer *eb;
	int ret;

	/*
	 * At this point no one can be using this transaction to modify any tree
	 * and no one can start another transaction to modify any tree either.
	 */
	ASSERT(trans->transaction->state == TRANS_STATE_COMMIT_DOING,
	       "trans->transaction->state=%d", trans->transaction->state);

	eb = foxfs_lock_root_node(fs_info->tree_root);
	ret = foxfs_cow_block(trans, fs_info->tree_root, eb, NULL,
			      0, &eb, FOXFS_NESTING_COW);
	foxfs_tree_unlock(eb);
	free_extent_buffer(eb);

	if (ret)
		return ret;

	ret = foxfs_run_dev_stats(trans);
	if (ret)
		return ret;
	ret = foxfs_run_dev_replace(trans);
	if (ret)
		return ret;
	ret = foxfs_run_qgroups(trans);
	if (ret)
		return ret;

again:
	while (!list_empty(&fs_info->dirty_cowonly_roots)) {
		struct foxfs_root *root;

		root = list_first_entry(&fs_info->dirty_cowonly_roots,
					struct foxfs_root, dirty_list);
		clear_bit(FOXFS_ROOT_DIRTY, &root->state);
		list_move_tail(&root->dirty_list,
			       &trans->transaction->switch_commits);

		ret = update_cowonly_root(trans, root);
		if (ret)
			return ret;
	}

	/* Now flush any delayed refs generated by updating all of the roots */
	ret = foxfs_run_delayed_refs(trans, U64_MAX);
	if (ret)
		return ret;

	while (!list_empty(dirty_bgs)) {
		ret = foxfs_write_dirty_block_groups(trans);
		if (ret)
			return ret;

		/*
		 * We're writing the dirty block groups, which could generate
		 * delayed refs, which could generate more dirty block groups,
		 * so we want to keep this flushing in this loop to make sure
		 * everything gets run.
		 */
		ret = foxfs_run_delayed_refs(trans, U64_MAX);
		if (ret)
			return ret;
	}

	if (!list_empty(&fs_info->dirty_cowonly_roots))
		goto again;

	/* Update dev-replace pointer once everything is committed */
	fs_info->dev_replace.committed_cursor_left =
		fs_info->dev_replace.cursor_left_last_write_of_item;

	return 0;
}

/*
 * If we had a pending drop we need to see if there are any others left in our
 * dead roots list, and if not clear our bit and wake any waiters.
 */
void foxfs_maybe_wake_unfinished_drop(struct foxfs_fs_info *fs_info)
{
	/*
	 * We put the drop in progress roots at the front of the list, so if the
	 * first entry doesn't have UNFINISHED_DROP set we can wake everybody
	 * up.
	 */
	spin_lock(&fs_info->trans_lock);
	if (!list_empty(&fs_info->dead_roots)) {
		struct foxfs_root *root = list_first_entry(&fs_info->dead_roots,
							   struct foxfs_root,
							   root_list);
		if (test_bit(FOXFS_ROOT_UNFINISHED_DROP, &root->state)) {
			spin_unlock(&fs_info->trans_lock);
			return;
		}
	}
	spin_unlock(&fs_info->trans_lock);

	foxfs_wake_unfinished_drop(fs_info);
}

/*
 * dead roots are old snapshots that need to be deleted.  This allocates
 * a dirty root struct and adds it into the list of dead roots that need to
 * be deleted
 */
void foxfs_add_dead_root(struct foxfs_root *root)
{
	struct foxfs_fs_info *fs_info = root->fs_info;

	spin_lock(&fs_info->trans_lock);
	if (list_empty(&root->root_list)) {
		foxfs_grab_root(root);

		/* We want to process the partially complete drops first. */
		if (test_bit(FOXFS_ROOT_UNFINISHED_DROP, &root->state))
			list_add(&root->root_list, &fs_info->dead_roots);
		else
			list_add_tail(&root->root_list, &fs_info->dead_roots);
	}
	spin_unlock(&fs_info->trans_lock);
}

/*
 * Update each subvolume root and its relocation root, if it exists, in the tree
 * of tree roots. Also free log roots if they exist.
 */
static noinline int commit_fs_roots(struct foxfs_trans_handle *trans)
{
	struct foxfs_fs_info *fs_info = trans->fs_info;
	struct foxfs_root *gang[8];
	int i;
	int ret;

	/*
	 * At this point no one can be using this transaction to modify any tree
	 * and no one can start another transaction to modify any tree either.
	 */
	ASSERT(trans->transaction->state == TRANS_STATE_COMMIT_DOING,
	       "trans->transaction->state=%d", trans->transaction->state);

	spin_lock(&fs_info->fs_roots_radix_lock);
	while (1) {
		ret = radix_tree_gang_lookup_tag(&fs_info->fs_roots_radix,
						 (void **)gang, 0,
						 ARRAY_SIZE(gang),
						 FOXFS_ROOT_TRANS_TAG);
		if (ret == 0)
			break;
		for (i = 0; i < ret; i++) {
			struct foxfs_root *root = gang[i];
			int ret2;

			/*
			 * At this point we can neither have tasks logging inodes
			 * from a root nor trying to commit a log tree.
			 */
			ASSERT(atomic_read(&root->log_writers) == 0,
			       "atomic_read(&root->log_writers)=%d",
			       atomic_read(&root->log_writers));
			ASSERT(!root->log_commit[0]);
			ASSERT(!root->log_commit[1]);

			radix_tree_tag_clear(&fs_info->fs_roots_radix,
					(unsigned long)foxfs_root_id(root),
					FOXFS_ROOT_TRANS_TAG);
			foxfs_qgroup_free_meta_all_pertrans(root);
			spin_unlock(&fs_info->fs_roots_radix_lock);

			foxfs_free_log(trans, root);
			ret2 = foxfs_update_reloc_root(trans, root);
			if (unlikely(ret2))
				return ret2;

			/* see comments in should_cow_block() */
			clear_bit(FOXFS_ROOT_FORCE_COW, &root->state);
			smp_mb__after_atomic();

			if (root->commit_root != root->node) {
				list_add_tail(&root->dirty_list,
					&trans->transaction->switch_commits);
				foxfs_set_root_node(&root->root_item,
						    root->node);
			}

			ret2 = foxfs_update_root(trans, fs_info->tree_root,
						&root->root_key,
						&root->root_item);
			if (unlikely(ret2))
				return ret2;
			spin_lock(&fs_info->fs_roots_radix_lock);
		}
	}
	spin_unlock(&fs_info->fs_roots_radix_lock);
	return 0;
}

/*
 * Do all special snapshot related qgroup dirty hack.
 *
 * Will do all needed qgroup inherit and dirty hack like switch commit
 * roots inside one transaction and write all btree into disk, to make
 * qgroup works.
 */
static int qgroup_account_snapshot(struct foxfs_trans_handle *trans,
				   struct foxfs_root *src,
				   struct foxfs_root *parent,
				   struct foxfs_qgroup_inherit *inherit,
				   u64 dst_objectid)
{
	struct foxfs_fs_info *fs_info = src->fs_info;
	int ret;

	/*
	 * Save some performance in the case that qgroups are not enabled. If
	 * this check races with the ioctl, rescan will kick in anyway.
	 */
	if (!foxfs_qgroup_full_accounting(fs_info))
		return 0;

	/*
	 * Ensure dirty @src will be committed.  Or, after coming
	 * commit_fs_roots() and switch_commit_roots(), any dirty but not
	 * recorded root will never be updated again, causing an outdated root
	 * item.
	 */
	ret = record_root_in_trans(trans, src, true);
	if (ret)
		return ret;

	/*
	 * foxfs_qgroup_inherit relies on a consistent view of the usage for the
	 * src root, so we must run the delayed refs here.
	 *
	 * However this isn't particularly fool proof, because there's no
	 * synchronization keeping us from changing the tree after this point
	 * before we do the qgroup_inherit, or even from making changes while
	 * we're doing the qgroup_inherit.  But that's a problem for the future,
	 * for now flush the delayed refs to narrow the race window where the
	 * qgroup counters could end up wrong.
	 */
	ret = foxfs_run_delayed_refs(trans, U64_MAX);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		return ret;
	}

	ret = commit_fs_roots(trans);
	if (ret)
		return ret;
	ret = foxfs_qgroup_account_extents(trans);
	if (ret < 0)
		return ret;

	/* Now qgroup are all updated, we can inherit it to new qgroups */
	ret = foxfs_qgroup_inherit(trans, foxfs_root_id(src), dst_objectid,
				   foxfs_root_id(parent), inherit);
	if (ret < 0)
		return ret;

	/*
	 * Now we do a simplified commit transaction, which will:
	 * 1) commit all subvolume and extent tree
	 *    To ensure all subvolume and extent tree have a valid
	 *    commit_root to accounting later insert_dir_item()
	 * 2) write all btree blocks onto disk
	 *    This is to make sure later btree modification will be cowed
	 *    Or commit_root can be populated and cause wrong qgroup numbers
	 * In this simplified commit, we don't really care about other trees
	 * like chunk and root tree, as they won't affect qgroup.
	 * And we don't write super to avoid half committed status.
	 */
	ret = commit_cowonly_roots(trans);
	if (ret)
		return ret;
	switch_commit_roots(trans);
	ret = foxfs_write_and_wait_transaction(trans);
	if (unlikely(ret)) {
		foxfs_err(fs_info,
"error while writing out transaction during qgroup snapshot accounting: %pe", ERR_PTR(ret));
		return ret;
	}

	/*
	 * Force parent root to be updated, as we recorded it before so its
	 * last_trans == cur_transid.
	 * Or it won't be committed again onto disk after later
	 * insert_dir_item()
	 */
	return record_root_in_trans(trans, parent, true);
}

/*
 * new snapshots need to be created at a very specific time in the
 * transaction commit.  This does the actual creation.
 *
 * Note:
 * If the error which may affect the commitment of the current transaction
 * happens, we should return the error number. If the error which just affect
 * the creation of the pending snapshots, just return 0.
 */
static noinline int create_pending_snapshot(struct foxfs_trans_handle *trans,
				   struct foxfs_pending_snapshot *pending)
{

	struct foxfs_fs_info *fs_info = trans->fs_info;
	struct foxfs_key key;
	struct foxfs_root_item *new_root_item;
	struct foxfs_root *tree_root = fs_info->tree_root;
	struct foxfs_root *root = pending->root;
	struct foxfs_root *parent_root;
	struct foxfs_block_rsv *rsv;
	struct foxfs_inode *parent_inode = pending->dir;
	FOXFS_PATH_AUTO_FREE(path);
	struct foxfs_dir_item *dir_item;
	struct extent_buffer *tmp;
	struct extent_buffer *root_eb;
	struct timespec64 cur_time;
	int ret = 0;
	u64 to_reserve = 0;
	u64 index = 0;
	u64 objectid;
	u64 root_flags;
	unsigned int nofs_flags;
	struct fscrypt_name fname;

	ASSERT(pending->path);
	path = pending->path;

	ASSERT(pending->root_item);
	new_root_item = pending->root_item;

	/*
	 * We're inside a transaction and must make sure that any potential
	 * allocations with GFP_KERNEL in fscrypt won't recurse back to
	 * filesystem.
	 */
	nofs_flags = memalloc_nofs_save();
	pending->error = fscrypt_setup_filename(&parent_inode->vfs_inode,
						&pending->dentry->d_name, 0,
						&fname);
	memalloc_nofs_restore(nofs_flags);
	if (unlikely(pending->error))
		goto free_pending;

	pending->error = foxfs_get_free_objectid(tree_root, &objectid);
	if (unlikely(pending->error))
		goto free_fname;

	/*
	 * Make qgroup to skip current new snapshot's qgroupid, as it is
	 * accounted by later foxfs_qgroup_inherit().
	 */
	foxfs_set_skip_qgroup(trans, objectid);

	foxfs_reloc_pre_snapshot(pending, &to_reserve);

	if (to_reserve > 0) {
		pending->error = foxfs_block_rsv_add(&pending->block_rsv,
						     to_reserve,
						     FOXFS_RESERVE_NO_FLUSH);
		if (unlikely(pending->error))
			goto clear_skip_qgroup;
	}

	rsv = trans->block_rsv;
	trans->block_rsv = &pending->block_rsv;
	trans->bytes_reserved = trans->block_rsv->reserved;
	trace_foxfs_space_reservation(fs_info, "transaction",
				      trans->transid,
				      trans->bytes_reserved, 1);
	parent_root = parent_inode->root;
	ret = record_root_in_trans(trans, parent_root, false);
	if (unlikely(ret))
		goto fail;
	cur_time = current_time(&parent_inode->vfs_inode);

	/*
	 * insert the directory item
	 */
	ret = foxfs_set_inode_index(parent_inode, &index);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}

	/* check if there is a file/dir which has the same name. */
	dir_item = foxfs_lookup_dir_item(NULL, parent_root, path,
					 foxfs_ino(parent_inode),
					 &fname.disk_name, 0);
	if (!IS_ERR_OR_NULL(dir_item)) {
		pending->error = -EEXIST;
		goto dir_item_existed;
	} else if (IS_ERR(dir_item)) {
		ret = PTR_ERR(dir_item);
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}
	foxfs_release_path(path);

	ret = foxfs_create_qgroup(trans, objectid);
	if (ret && ret != -EEXIST) {
		if (unlikely(ret != -ENOTCONN || foxfs_qgroup_enabled(fs_info))) {
			foxfs_abort_transaction(trans, ret);
			goto fail;
		}
	}

	/*
	 * pull in the delayed directory update
	 * and the delayed inode item
	 * otherwise we corrupt the FS during
	 * snapshot
	 */
	ret = foxfs_run_delayed_items(trans);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}

	ret = record_root_in_trans(trans, root, false);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}
	foxfs_set_root_last_snapshot(&root->root_item, trans->transid);
	memcpy(new_root_item, &root->root_item, sizeof(*new_root_item));
	foxfs_check_and_init_root_item(new_root_item);

	root_flags = foxfs_root_flags(new_root_item);
	if (pending->readonly)
		root_flags |= FOXFS_ROOT_SUBVOL_RDONLY;
	else
		root_flags &= ~FOXFS_ROOT_SUBVOL_RDONLY;
	foxfs_set_root_flags(new_root_item, root_flags);

	foxfs_set_root_generation_v2(new_root_item,
			trans->transid);
	generate_random_guid(new_root_item->uuid);
	memcpy(new_root_item->parent_uuid, root->root_item.uuid,
			FOXFS_UUID_SIZE);
	if (!(root_flags & FOXFS_ROOT_SUBVOL_RDONLY)) {
		memset(new_root_item->received_uuid, 0,
		       sizeof(new_root_item->received_uuid));
		memset(&new_root_item->stime, 0, sizeof(new_root_item->stime));
		memset(&new_root_item->rtime, 0, sizeof(new_root_item->rtime));
		foxfs_set_root_stransid(new_root_item, 0);
		foxfs_set_root_rtransid(new_root_item, 0);
	}
	foxfs_set_stack_timespec_sec(&new_root_item->otime, cur_time.tv_sec);
	foxfs_set_stack_timespec_nsec(&new_root_item->otime, cur_time.tv_nsec);
	foxfs_set_root_otransid(new_root_item, trans->transid);

	root_eb = foxfs_lock_root_node(root);
	ret = foxfs_copy_root(trans, root, root_eb, &tmp, objectid);
	foxfs_tree_unlock(root_eb);
	free_extent_buffer(root_eb);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}
	/* see comments in should_cow_block() */
	set_bit(FOXFS_ROOT_FORCE_COW, &root->state);
	smp_mb__after_atomic();

	foxfs_set_root_node(new_root_item, tmp);
	/* record when the snapshot was created in key.offset */
	key.objectid = objectid;
	key.type = FOXFS_ROOT_ITEM_KEY;
	key.offset = trans->transid;
	ret = foxfs_insert_root(trans, tree_root, &key, new_root_item);
	foxfs_tree_unlock(tmp);
	free_extent_buffer(tmp);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}

	/*
	 * insert root back/forward references
	 */
	ret = foxfs_add_root_ref(trans, objectid,
				 foxfs_root_id(parent_root),
				 foxfs_ino(parent_inode), index,
				 &fname.disk_name);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}

	key.offset = (u64)-1;
	pending->snap = foxfs_get_new_fs_root(fs_info, objectid, &pending->anon_dev);
	if (IS_ERR(pending->snap)) {
		ret = PTR_ERR(pending->snap);
		pending->snap = NULL;
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}

	ret = foxfs_reloc_post_snapshot(trans, pending);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}

	/*
	 * Do special qgroup accounting for snapshot, as we do some qgroup
	 * snapshot hack to do fast snapshot.
	 * To co-operate with that hack, we do hack again.
	 * Or snapshot will be greatly slowed down by a subtree qgroup rescan
	 */
	if (foxfs_qgroup_mode(fs_info) == FOXFS_QGROUP_MODE_FULL) {
		ret = qgroup_account_snapshot(trans, root, parent_root,
					      pending->inherit, objectid);
		if (unlikely(ret < 0)) {
			foxfs_abort_transaction(trans, ret);
			goto fail;
		}
	} else if (foxfs_qgroup_mode(fs_info) == FOXFS_QGROUP_MODE_SIMPLE) {
		ret = foxfs_qgroup_inherit(trans, foxfs_root_id(root), objectid,
					   foxfs_root_id(parent_root), pending->inherit);
		if (unlikely(ret < 0)) {
			foxfs_abort_transaction(trans, ret);
			goto fail;
		}
	}

	ret = foxfs_insert_dir_item(trans, &fname.disk_name,
				    parent_inode, &key, FOXFS_FT_DIR, index, NULL);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}

	foxfs_i_size_write(parent_inode, parent_inode->vfs_inode.i_size +
						  fname.disk_name.len * 2);
	inode_set_mtime_to_ts(&parent_inode->vfs_inode,
			      inode_set_ctime_current(&parent_inode->vfs_inode));
	ret = foxfs_update_inode_fallback(trans, parent_inode);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}
	ret = foxfs_uuid_tree_add(trans, new_root_item->uuid,
				  FOXFS_UUID_KEY_SUBVOL,
				  objectid);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		goto fail;
	}
	if (!foxfs_is_empty_uuid(new_root_item->received_uuid)) {
		ret = foxfs_uuid_tree_add(trans, new_root_item->received_uuid,
					  FOXFS_UUID_KEY_RECEIVED_SUBVOL,
					  objectid);
		/*
		 * We are creating of lot of snapshots of the same root that was
		 * received (has a received UUID) and reached a leaf's limit for
		 * an item. We can safely ignore this and avoid a transaction
		 * abort. A deletion of this snapshot will still work since we
		 * ignore if an item with a FOXFS_UUID_KEY_RECEIVED_SUBVOL key
		 * is missing (see foxfs_delete_subvolume()). Send/receive will
		 * work too since it peeks the first root id from the existing
		 * item (it could peek any), and in case it's missing it
		 * falls back to search by FOXFS_UUID_KEY_SUBVOL keys.
		 * Creation of a snapshot does not require CAP_SYS_ADMIN, so
		 * we don't want users triggering transaction aborts, either
		 * intentionally or not.
		 */
		if (ret == -EOVERFLOW)
			ret = 0;
		if (unlikely(ret)) {
			foxfs_abort_transaction(trans, ret);
			goto fail;
		}
	}

fail:
	pending->error = ret;
dir_item_existed:
	trans->block_rsv = rsv;
	trans->bytes_reserved = 0;
clear_skip_qgroup:
	foxfs_clear_skip_qgroup(trans);
free_fname:
	fscrypt_free_filename(&fname);
free_pending:
	kfree(new_root_item);
	pending->root_item = NULL;
	pending->path = NULL;

	return ret;
}

/*
 * create all the snapshots we've scheduled for creation
 */
static noinline int create_pending_snapshots(struct foxfs_trans_handle *trans)
{
	struct foxfs_pending_snapshot *pending, *next;
	struct list_head *head = &trans->transaction->pending_snapshots;
	int ret = 0;

	list_for_each_entry_safe(pending, next, head, list) {
		list_del(&pending->list);
		ret = create_pending_snapshot(trans, pending);
		if (unlikely(ret))
			break;
	}
	return ret;
}

static void update_super_roots(struct foxfs_fs_info *fs_info)
{
	struct foxfs_root_item *root_item;
	struct foxfs_super_block *super;

	super = fs_info->super_copy;

	root_item = &fs_info->chunk_root->root_item;
	super->chunk_root = root_item->bytenr;
	super->chunk_root_generation = root_item->generation;
	super->chunk_root_level = root_item->level;

	root_item = &fs_info->tree_root->root_item;
	super->root = root_item->bytenr;
	super->generation = root_item->generation;
	super->root_level = root_item->level;
	if (test_bit(FOXFS_FS_CLEANUP_SPACE_CACHE_V1, &fs_info->flags))
		super->cache_generation = 0;
	if (test_bit(FOXFS_FS_UPDATE_UUID_TREE_GEN, &fs_info->flags))
		super->uuid_tree_generation = root_item->generation;

	if (foxfs_fs_incompat(fs_info, REMAP_TREE)) {
		root_item = &fs_info->remap_root->root_item;
		super->remap_root = root_item->bytenr;
		super->remap_root_generation = root_item->generation;
		super->remap_root_level = root_item->level;
	}
}

int foxfs_transaction_blocked(struct foxfs_fs_info *info)
{
	struct foxfs_transaction *trans;
	int ret = 0;

	spin_lock(&info->trans_lock);
	trans = info->running_transaction;
	if (trans)
		ret = is_transaction_blocked(trans);
	spin_unlock(&info->trans_lock);
	return ret;
}

void foxfs_commit_transaction_async(struct foxfs_trans_handle *trans)
{
	struct foxfs_fs_info *fs_info = trans->fs_info;
	struct foxfs_transaction *cur_trans;

	/* Kick the transaction kthread. */
	set_bit(FOXFS_FS_COMMIT_TRANS, &fs_info->flags);
	wake_up_process(fs_info->transaction_kthread);

	/* take transaction reference */
	cur_trans = trans->transaction;
	refcount_inc(&cur_trans->use_count);

	foxfs_end_transaction(trans);

	/*
	 * Wait for the current transaction commit to start and block
	 * subsequent transaction joins
	 */
	foxfs_might_wait_for_state(fs_info, FOXFS_LOCKDEP_TRANS_COMMIT_PREP);
	wait_event(fs_info->transaction_blocked_wait,
		   cur_trans->state >= TRANS_STATE_COMMIT_START ||
		   TRANS_ABORTED(cur_trans));
	foxfs_put_transaction(cur_trans);
}

/*
 * If there is a running transaction commit it or if it's already committing,
 * wait for its commit to complete. Does not start and commit a new transaction
 * if there isn't any running.
 */
int foxfs_commit_current_transaction(struct foxfs_root *root)
{
	struct foxfs_trans_handle *trans;

	trans = foxfs_attach_transaction_barrier(root);
	if (IS_ERR(trans)) {
		int ret = PTR_ERR(trans);

		return (ret == -ENOENT) ? 0 : ret;
	}

	return foxfs_commit_transaction(trans);
}

static void cleanup_transaction(struct foxfs_trans_handle *trans, int err)
{
	struct foxfs_fs_info *fs_info = trans->fs_info;
	struct foxfs_transaction *cur_trans = trans->transaction;

	WARN_ON(refcount_read(&trans->use_count) > 1);

	foxfs_abort_transaction(trans, err);

	spin_lock(&fs_info->trans_lock);

	/*
	 * If the transaction is removed from the list, it means this
	 * transaction has been committed successfully, so it is impossible
	 * to call the cleanup function.
	 */
	BUG_ON(list_empty(&cur_trans->list));

	if (cur_trans == fs_info->running_transaction) {
		cur_trans->state = TRANS_STATE_COMMIT_DOING;
		spin_unlock(&fs_info->trans_lock);

		/*
		 * The thread has already released the lockdep map as reader
		 * already in foxfs_commit_transaction().
		 */
		foxfs_might_wait_for_event(fs_info, foxfs_trans_num_writers);
		wait_event(cur_trans->writer_wait,
			   atomic_read(&cur_trans->num_writers) == 1);

		spin_lock(&fs_info->trans_lock);
	}

	/*
	 * Now that we know no one else is still using the transaction we can
	 * remove the transaction from the list of transactions. This avoids
	 * the transaction kthread from cleaning up the transaction while some
	 * other task is still using it, which could result in a use-after-free
	 * on things like log trees, as it forces the transaction kthread to
	 * wait for this transaction to be cleaned up by us.
	 */
	list_del_init(&cur_trans->list);

	spin_unlock(&fs_info->trans_lock);

	foxfs_cleanup_one_transaction(cur_trans);

	if (trans->type & TRANS_SB_INTWRITER_MASK)
		sb_end_intwrite(fs_info->sb);
	foxfs_put_transaction(cur_trans);
	foxfs_put_transaction(cur_trans);

	trace_foxfs_transaction_commit(trans);

	if (current->journal_info == trans)
		current->journal_info = NULL;

	/*
	 * If relocation is running, we can't cancel scrub because that will
	 * result in a deadlock. Before relocating a block group, relocation
	 * pauses scrub, then starts and commits a transaction before unpausing
	 * scrub. If the transaction commit is being done by the relocation
	 * task or triggered by another task and the relocation task is waiting
	 * for the commit, and we end up here due to an error in the commit
	 * path, then calling foxfs_scrub_cancel() will deadlock, as we are
	 * asking for scrub to stop while having it asked to be paused higher
	 * above in relocation code.
	 */
	if (!test_bit(FOXFS_FS_RELOC_RUNNING, &fs_info->flags))
		foxfs_scrub_cancel(fs_info);

	foxfs_uninhibit_all_eb_writeback(trans);
	kmem_cache_free(foxfs_trans_handle_cachep, trans);
}

/*
 * Release reserved delayed ref space of all pending block groups of the
 * transaction and remove them from the list
 */
static void foxfs_cleanup_pending_block_groups(struct foxfs_trans_handle *trans)
{
       struct foxfs_fs_info *fs_info = trans->fs_info;
       struct foxfs_block_group *block_group, *tmp;

       list_for_each_entry_safe(block_group, tmp, &trans->new_bgs, bg_list) {
               foxfs_dec_delayed_refs_rsv_bg_inserts(fs_info);
		/*
		* Not strictly necessary to lock, as no other task will be using a
		* block_group on the new_bgs list during a transaction abort.
		*/
	       spin_lock(&fs_info->unused_bgs_lock);
               list_del_init(&block_group->bg_list);
	       foxfs_put_block_group(block_group);
	       spin_unlock(&fs_info->unused_bgs_lock);
       }
}

static inline int foxfs_start_delalloc_flush(struct foxfs_fs_info *fs_info)
{
	/*
	 * We use try_to_writeback_inodes_sb() here because if we used
	 * foxfs_start_delalloc_roots we would deadlock with fs freeze.
	 * Currently are holding the fs freeze lock, if we do an async flush
	 * we'll do foxfs_join_transaction() and deadlock because we need to
	 * wait for the fs freeze lock.  Using the direct flushing we benefit
	 * from already being in a transaction and our join_transaction doesn't
	 * have to re-take the fs freeze lock.
	 *
	 * Note that try_to_writeback_inodes_sb() will only trigger writeback
	 * if it can read lock sb->s_umount. It will always be able to lock it,
	 * except when the filesystem is being unmounted or being frozen, but in
	 * those cases sync_filesystem() is called, which results in calling
	 * writeback_inodes_sb() while holding a write lock on sb->s_umount.
	 * Note that we don't call writeback_inodes_sb() directly, because it
	 * will emit a warning if sb->s_umount is not locked.
	 */
	if (foxfs_test_opt(fs_info, FLUSHONCOMMIT))
		try_to_writeback_inodes_sb(fs_info->sb, WB_REASON_SYNC);
	return 0;
}

static inline void foxfs_wait_delalloc_flush(struct foxfs_fs_info *fs_info)
{
	if (foxfs_test_opt(fs_info, FLUSHONCOMMIT))
		foxfs_wait_ordered_roots(fs_info, U64_MAX, NULL);
}

/*
 * Add a pending snapshot associated with the given transaction handle to the
 * respective handle. This must be called after the transaction commit started
 * and while holding fs_info->trans_lock.
 * This serves to guarantee a caller of foxfs_commit_transaction() that it can
 * safely free the pending snapshot pointer in case foxfs_commit_transaction()
 * returns an error.
 */
static void add_pending_snapshot(struct foxfs_trans_handle *trans)
{
	struct foxfs_transaction *cur_trans = trans->transaction;

	if (!trans->pending_snapshot)
		return;

	lockdep_assert_held(&trans->fs_info->trans_lock);
	ASSERT(cur_trans->state >= TRANS_STATE_COMMIT_PREP,
	       "cur_trans->state=%d", cur_trans->state);

	list_add(&trans->pending_snapshot->list, &cur_trans->pending_snapshots);
}

static void update_commit_stats(struct foxfs_fs_info *fs_info)
{
	ktime_t now = ktime_get_ns();
	ktime_t interval = now - fs_info->commit_stats.critical_section_start_time;

	ASSERT(fs_info->commit_stats.critical_section_start_time);

	fs_info->commit_stats.commit_count++;
	fs_info->commit_stats.last_commit_dur = interval;
	fs_info->commit_stats.max_commit_dur =
			max_t(u64, fs_info->commit_stats.max_commit_dur, interval);
	fs_info->commit_stats.total_commit_dur += interval;
	fs_info->commit_stats.critical_section_start_time = 0;
}

int foxfs_commit_transaction(struct foxfs_trans_handle *trans)
{
	struct foxfs_fs_info *fs_info = trans->fs_info;
	struct foxfs_transaction *cur_trans = trans->transaction;
	struct foxfs_transaction *prev_trans = NULL;
	int ret;

	ASSERT(refcount_read(&trans->use_count) == 1,
	       "refcount_read(&trans->use_count)=%d", refcount_read(&trans->use_count));
	foxfs_trans_state_lockdep_acquire(fs_info, FOXFS_LOCKDEP_TRANS_COMMIT_PREP);

	clear_bit(FOXFS_FS_NEED_TRANS_COMMIT, &fs_info->flags);

	/* Stop the commit early if ->aborted is set */
	if (TRANS_ABORTED(cur_trans)) {
		ret = cur_trans->aborted;
		goto lockdep_trans_commit_start_release;
	}

	foxfs_trans_release_metadata(trans);
	trans->block_rsv = NULL;

	/*
	 * We only want one transaction commit doing the flushing so we do not
	 * waste a bunch of time on lock contention on the extent root node.
	 */
	if (!test_and_set_bit(FOXFS_DELAYED_REFS_FLUSHING,
			      &cur_trans->delayed_refs.flags)) {
		/*
		 * Make a pass through all the delayed refs we have so far.
		 * Any running threads may add more while we are here.
		 */
		ret = foxfs_run_delayed_refs(trans, 0);
		if (ret)
			goto lockdep_trans_commit_start_release;
	}

	foxfs_create_pending_block_groups(trans);

	if (!test_bit(FOXFS_TRANS_DIRTY_BG_RUN, &cur_trans->flags)) {
		bool run_it = false;

		/*
		 * This mutex is also taken before trying to set block groups
		 * readonly.  foxfs_inc_block_group_ro() will wait for the
		 * transaction to commit if it finds FOXFS_TRANS_DIRTY_BG_RUN
		 * set.
		 *
		 * The FOXFS_TRANS_DIRTY_BG_RUN flag is also used to make sure
		 * only one process starts all the block group item updates.  It
		 * wouldn't hurt to have more than one go through, but there's
		 * no real advantage to it either.
		 */
		mutex_lock(&fs_info->ro_block_group_mutex);
		if (!test_and_set_bit(FOXFS_TRANS_DIRTY_BG_RUN,
				      &cur_trans->flags))
			run_it = true;
		mutex_unlock(&fs_info->ro_block_group_mutex);

		if (run_it) {
			ret = foxfs_start_dirty_block_groups(trans);
			if (unlikely(ret))
				goto lockdep_trans_commit_start_release;
		}
	}

	spin_lock(&fs_info->trans_lock);
	if (cur_trans->state >= TRANS_STATE_COMMIT_PREP) {
		enum foxfs_trans_state want_state = TRANS_STATE_COMPLETED;

		add_pending_snapshot(trans);

		spin_unlock(&fs_info->trans_lock);
		refcount_inc(&cur_trans->use_count);

		if (trans->in_fsync)
			want_state = TRANS_STATE_SUPER_COMMITTED;

		foxfs_trans_state_lockdep_release(fs_info,
						  FOXFS_LOCKDEP_TRANS_COMMIT_PREP);
		ret = foxfs_end_transaction(trans);
		wait_for_commit(cur_trans, want_state);

		if (TRANS_ABORTED(cur_trans))
			ret = cur_trans->aborted;

		foxfs_put_transaction(cur_trans);

		return ret;
	}

	cur_trans->state = TRANS_STATE_COMMIT_PREP;
	trace_foxfs_transaction_commit(trans);
	wake_up(&fs_info->transaction_blocked_wait);
	foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_COMMIT_PREP);

	if (!list_is_first(&cur_trans->list, &fs_info->trans_list)) {
		enum foxfs_trans_state want_state = TRANS_STATE_COMPLETED;

		if (trans->in_fsync)
			want_state = TRANS_STATE_SUPER_COMMITTED;

		prev_trans = list_prev_entry(cur_trans, list);
		if (prev_trans->state < want_state) {
			refcount_inc(&prev_trans->use_count);
			spin_unlock(&fs_info->trans_lock);

			wait_for_commit(prev_trans, want_state);

			ret = READ_ONCE(prev_trans->aborted);

			foxfs_put_transaction(prev_trans);
			if (unlikely(ret))
				goto lockdep_release;
			spin_lock(&fs_info->trans_lock);
		}
	} else {
		/*
		 * The previous transaction was aborted and was already removed
		 * from the list of transactions at fs_info->trans_list. So we
		 * abort to prevent writing a new superblock that reflects a
		 * corrupt state (pointing to trees with unwritten nodes/leafs).
		 */
		if (unlikely(FOXFS_FS_ERROR(fs_info))) {
			spin_unlock(&fs_info->trans_lock);
			ret = -EROFS;
			goto lockdep_release;
		}
	}

	cur_trans->state = TRANS_STATE_COMMIT_START;
	trace_foxfs_transaction_commit(trans);
	wake_up(&fs_info->transaction_blocked_wait);
	spin_unlock(&fs_info->trans_lock);

	/*
	 * Get the time spent on the work done by the commit thread and not
	 * the time spent waiting on a previous commit
	 */
	fs_info->commit_stats.critical_section_start_time = ktime_get_ns();
	extwriter_counter_dec(cur_trans, trans->type);

	ret = foxfs_start_delalloc_flush(fs_info);
	if (unlikely(ret))
		goto lockdep_release;

	ret = foxfs_run_delayed_items(trans);
	if (unlikely(ret))
		goto lockdep_release;

	/*
	 * The thread has started/joined the transaction thus it holds the
	 * lockdep map as a reader. It has to release it before acquiring the
	 * lockdep map as a writer.
	 */
	foxfs_lockdep_release(fs_info, foxfs_trans_num_extwriters);
	foxfs_might_wait_for_event(fs_info, foxfs_trans_num_extwriters);
	wait_event(cur_trans->writer_wait,
		   extwriter_counter_read(cur_trans) == 0);

	/* some pending stuffs might be added after the previous flush. */
	ret = foxfs_run_delayed_items(trans);
	if (unlikely(ret)) {
		foxfs_lockdep_release(fs_info, foxfs_trans_num_writers);
		goto cleanup_transaction;
	}

	foxfs_wait_delalloc_flush(fs_info);

	/*
	 * Wait for all ordered extents started by a fast fsync that joined this
	 * transaction. Otherwise if this transaction commits before the ordered
	 * extents complete we lose logged data after a power failure.
	 */
	foxfs_might_wait_for_event(fs_info, foxfs_trans_pending_ordered);
	wait_event(cur_trans->pending_wait,
		   atomic_read(&cur_trans->pending_ordered) == 0);

	foxfs_scrub_pause(fs_info);
	/*
	 * Ok now we need to make sure to block out any other joins while we
	 * commit the transaction.  We could have started a join before setting
	 * COMMIT_DOING so make sure to wait for num_writers to == 1 again.
	 */
	spin_lock(&fs_info->trans_lock);
	add_pending_snapshot(trans);
	cur_trans->state = TRANS_STATE_COMMIT_DOING;
	trace_foxfs_transaction_commit(trans);
	spin_unlock(&fs_info->trans_lock);

	/*
	 * The thread has started/joined the transaction thus it holds the
	 * lockdep map as a reader. It has to release it before acquiring the
	 * lockdep map as a writer.
	 */
	foxfs_lockdep_release(fs_info, foxfs_trans_num_writers);
	foxfs_might_wait_for_event(fs_info, foxfs_trans_num_writers);
	wait_event(cur_trans->writer_wait,
		   atomic_read(&cur_trans->num_writers) == 1);

	/*
	 * Make lockdep happy by acquiring the state locks after
	 * foxfs_trans_num_writers is released. If we acquired the state locks
	 * before releasing the foxfs_trans_num_writers lock then lockdep would
	 * complain because we did not follow the reverse order unlocking rule.
	 */
	foxfs_trans_state_lockdep_acquire(fs_info, FOXFS_LOCKDEP_TRANS_COMPLETED);
	foxfs_trans_state_lockdep_acquire(fs_info, FOXFS_LOCKDEP_TRANS_SUPER_COMMITTED);
	foxfs_trans_state_lockdep_acquire(fs_info, FOXFS_LOCKDEP_TRANS_UNBLOCKED);

	/*
	 * We've started the commit, clear the flag in case we were triggered to
	 * do an async commit but somebody else started before the transaction
	 * kthread could do the work.
	 */
	clear_bit(FOXFS_FS_COMMIT_TRANS, &fs_info->flags);

	if (TRANS_ABORTED(cur_trans)) {
		ret = cur_trans->aborted;
		foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_UNBLOCKED);
		goto scrub_continue;
	}
	/*
	 * the reloc mutex makes sure that we stop
	 * the balancing code from coming in and moving
	 * extents around in the middle of the commit
	 */
	mutex_lock(&fs_info->reloc_mutex);

	/*
	 * We needn't worry about the delayed items because we will
	 * deal with them in create_pending_snapshot(), which is the
	 * core function of the snapshot creation.
	 */
	ret = create_pending_snapshots(trans);
	if (unlikely(ret))
		goto unlock_reloc;

	/*
	 * We insert the dir indexes of the snapshots and update the inode
	 * of the snapshots' parents after the snapshot creation, so there
	 * are some delayed items which are not dealt with. Now deal with
	 * them.
	 *
	 * We needn't worry that this operation will corrupt the snapshots,
	 * because all the tree which are snapshotted will be forced to COW
	 * the nodes and leaves.
	 */
	ret = foxfs_run_delayed_items(trans);
	if (unlikely(ret))
		goto unlock_reloc;

	ret = foxfs_run_delayed_refs(trans, U64_MAX);
	if (unlikely(ret))
		goto unlock_reloc;

	/*
	 * make sure none of the code above managed to slip in a
	 * delayed item
	 */
	foxfs_assert_delayed_root_empty(fs_info);

	WARN_ON(cur_trans != trans->transaction);

	ret = commit_fs_roots(trans);
	if (unlikely(ret))
		goto unlock_reloc;

	/* commit_fs_roots gets rid of all the tree log roots, it is now
	 * safe to free the root of tree log roots
	 */
	foxfs_free_log_root_tree(trans, fs_info);

	/*
	 * Since fs roots are all committed, we can get a quite accurate
	 * new_roots. So let's do quota accounting.
	 */
	ret = foxfs_qgroup_account_extents(trans);
	if (unlikely(ret < 0))
		goto unlock_reloc;

	ret = commit_cowonly_roots(trans);
	if (unlikely(ret))
		goto unlock_reloc;

	/* Other tasks may also have updated ->aborted, check it. */
	if (TRANS_ABORTED(cur_trans)) {
		ret = cur_trans->aborted;
		goto unlock_reloc;
	}

	cur_trans = fs_info->running_transaction;

	foxfs_set_root_node(&fs_info->tree_root->root_item,
			    fs_info->tree_root->node);
	list_add_tail(&fs_info->tree_root->dirty_list,
		      &cur_trans->switch_commits);

	foxfs_set_root_node(&fs_info->chunk_root->root_item,
			    fs_info->chunk_root->node);
	list_add_tail(&fs_info->chunk_root->dirty_list,
		      &cur_trans->switch_commits);

	switch_commit_roots(trans);

	ASSERT(list_empty(&cur_trans->dirty_bgs));
	update_super_roots(fs_info);

	foxfs_set_super_log_root(fs_info->super_copy, 0);
	foxfs_set_super_log_root_level(fs_info->super_copy, 0);
	memcpy(fs_info->super_for_commit, fs_info->super_copy,
	       sizeof(*fs_info->super_copy));

	foxfs_commit_device_sizes(cur_trans);

	clear_bit(FOXFS_FS_LOG1_ERR, &fs_info->flags);
	clear_bit(FOXFS_FS_LOG2_ERR, &fs_info->flags);

	foxfs_trans_release_chunk_metadata(trans);

	/*
	 * Before changing the transaction state to TRANS_STATE_UNBLOCKED and
	 * setting fs_info->running_transaction to NULL, lock tree_log_mutex to
	 * make sure that before we commit our superblock, no other task can
	 * start a new transaction and commit a log tree before we commit our
	 * superblock. Anyone trying to commit a log tree locks this mutex before
	 * writing its superblock.
	 */
	mutex_lock(&fs_info->tree_log_mutex);

	spin_lock(&fs_info->trans_lock);
	cur_trans->state = TRANS_STATE_UNBLOCKED;
	trace_foxfs_transaction_commit(trans);
	fs_info->running_transaction = NULL;
	spin_unlock(&fs_info->trans_lock);
	mutex_unlock(&fs_info->reloc_mutex);

	wake_up(&fs_info->transaction_wait);
	foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_UNBLOCKED);

	/* If we have features changed, wake up the cleaner to update sysfs. */
	if (test_bit(FOXFS_FS_FEATURE_CHANGED, &fs_info->flags) &&
	    fs_info->cleaner_kthread)
		wake_up_process(fs_info->cleaner_kthread);

	/*
	 * Uninhibit writeback on all extent buffers inhibited during this
	 * transaction before writing them to disk. Inhibiting prevented
	 * writeback while the transaction was building, but now we need
	 * them written.
	 */
	foxfs_uninhibit_all_eb_writeback(trans);

	ret = foxfs_write_and_wait_transaction(trans);
	if (unlikely(ret)) {
		foxfs_err(fs_info, "error while writing out transaction: %pe", ERR_PTR(ret));
		/*
		 * Abort before releasing tree_log_mutex, so a log sync waiting
		 * on it sees the fs error and skips writing super_for_commit
		 * for this failed transaction. See foxfs_sync_log().
		 */
		foxfs_abort_transaction(trans, ret);
		mutex_unlock(&fs_info->tree_log_mutex);
		goto scrub_continue;
	}

	ret = write_all_supers(trans);
	/*
	 * the super is written, we can safely allow the tree-loggers
	 * to go about their business
	 */
	mutex_unlock(&fs_info->tree_log_mutex);
	if (unlikely(ret))
		goto scrub_continue;

	update_commit_stats(fs_info);
	/*
	 * We needn't acquire the lock here because there is no other task
	 * which can change it.
	 */
	cur_trans->state = TRANS_STATE_SUPER_COMMITTED;
	trace_foxfs_transaction_commit(trans);
	wake_up(&cur_trans->commit_wait);
	foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_SUPER_COMMITTED);

	ret = foxfs_finish_extent_commit(trans);
	if (unlikely(ret))
		goto scrub_continue;

	if (test_bit(FOXFS_TRANS_HAVE_FREE_BGS, &cur_trans->flags))
		foxfs_clear_space_info_full(fs_info);

	foxfs_set_last_trans_committed(fs_info, cur_trans->transid);

	spin_lock(&fs_info->trans_lock);
	list_del_init(&cur_trans->list);
	spin_unlock(&fs_info->trans_lock);
	/*
	 * We needn't acquire the lock here because there is no other task
	 * which can change it.
	 */
	cur_trans->state = TRANS_STATE_COMPLETED;
	trace_foxfs_transaction_commit(trans);
	wake_up(&cur_trans->commit_wait);
	foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_COMPLETED);

	foxfs_put_transaction(cur_trans);
	foxfs_put_transaction(cur_trans);

	if (trans->type & TRANS_SB_INTWRITER_MASK)
		sb_end_intwrite(fs_info->sb);

	foxfs_scrub_continue(fs_info);

	if (current->journal_info == trans)
		current->journal_info = NULL;

	kmem_cache_free(foxfs_trans_handle_cachep, trans);

	return ret;

unlock_reloc:
	mutex_unlock(&fs_info->reloc_mutex);
	foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_UNBLOCKED);
scrub_continue:
	foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_SUPER_COMMITTED);
	foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_COMPLETED);
	foxfs_scrub_continue(fs_info);
cleanup_transaction:
	foxfs_trans_release_metadata(trans);
	foxfs_cleanup_pending_block_groups(trans);
	foxfs_trans_release_chunk_metadata(trans);
	trans->block_rsv = NULL;
	foxfs_warn(fs_info, "Skipping commit of aborted transaction.");
	cleanup_transaction(trans, ret);

	return ret;

lockdep_release:
	foxfs_lockdep_release(fs_info, foxfs_trans_num_extwriters);
	foxfs_lockdep_release(fs_info, foxfs_trans_num_writers);
	goto cleanup_transaction;

lockdep_trans_commit_start_release:
	foxfs_trans_state_lockdep_release(fs_info, FOXFS_LOCKDEP_TRANS_COMMIT_PREP);
	foxfs_end_transaction(trans);
	return ret;
}

/*
 * return < 0 if error
 * 0 if there are no more dead_roots at the time of call
 * 1 there are more to be processed, call me again
 *
 * The return value indicates there are certainly more snapshots to delete, but
 * if there comes a new one during processing, it may return 0. We don't mind,
 * because foxfs_commit_super will poke cleaner thread and it will process it a
 * few seconds later.
 */
int foxfs_clean_one_deleted_snapshot(struct foxfs_fs_info *fs_info)
{
	struct foxfs_root *root;
	int ret;

	spin_lock(&fs_info->trans_lock);
	if (list_empty(&fs_info->dead_roots)) {
		spin_unlock(&fs_info->trans_lock);
		return 0;
	}
	root = list_first_entry(&fs_info->dead_roots,
			struct foxfs_root, root_list);
	list_del_init(&root->root_list);
	spin_unlock(&fs_info->trans_lock);

	foxfs_debug(fs_info, "cleaner removing %llu", foxfs_root_id(root));

	foxfs_kill_all_delayed_nodes(root);

	if (foxfs_header_backref_rev(root->node) <
			FOXFS_MIXED_BACKREF_REV)
		ret = foxfs_drop_snapshot(root, false, false);
	else
		ret = foxfs_drop_snapshot(root, true, false);

	foxfs_put_root(root);
	return (ret < 0) ? 0 : 1;
}

/*
 * We only mark the transaction aborted and then set the file system read-only.
 * This will prevent new transactions from starting or trying to join this
 * one.
 *
 * This means that error recovery at the call site is limited to freeing
 * any local memory allocations and passing the error code up without
 * further cleanup. The transaction should complete as it normally would
 * in the call path but will return -EIO.
 *
 * We'll complete the cleanup in foxfs_end_transaction and
 * foxfs_commit_transaction.
 *
 * Note: the parameter @error encodes whether the transactin abort was first hit
 *       (setting the FS_ERROR state bit in foxfs_abort_transaction())
 *       - positive number - first hit
 *       - negative number - abort after it was already done
 */
void __cold __foxfs_abort_transaction(struct foxfs_trans_handle *trans,
				      const char *function,
				      unsigned int line, int error)
{
	struct foxfs_fs_info *fs_info = trans->fs_info;
	bool first_hit = false;

	if (error > 0) {
		error = -error;
		first_hit = true;
	}

	WRITE_ONCE(trans->aborted, error);
	WRITE_ONCE(trans->transaction->aborted, error);
	trace_foxfs_transaction_abort(trans);
	if (first_hit) {
		foxfs_err(fs_info, "Transaction %llu aborted (%pe)",
			  trans->transid, ERR_PTR(error));
		if (error == -ENOSPC)
			foxfs_dump_space_info_for_trans_abort(fs_info);
	}
	/* Wake up anybody who may be waiting on this transaction */
	wake_up(&fs_info->transaction_wait);
	wake_up(&fs_info->transaction_blocked_wait);
	__foxfs_handle_fs_error(fs_info, function, line, error, NULL);
}

int __init foxfs_transaction_init(void)
{
	foxfs_trans_handle_cachep = KMEM_CACHE(foxfs_trans_handle, SLAB_TEMPORARY);
	if (!foxfs_trans_handle_cachep)
		return -ENOMEM;
	return 0;
}

void __cold foxfs_transaction_exit(void)
{
	kmem_cache_destroy(foxfs_trans_handle_cachep);
}
