/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#ifndef FOXFS_TRANSACTION_H
#define FOXFS_TRANSACTION_H

#include <linux/atomic.h>
#include <linux/build_bug.h>
#include <linux/refcount.h>
#include <linux/list.h>
#include <linux/time64.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include "foxfs_inode.h"
#include "delayed-ref.h"

struct dentry;
struct inode;
struct foxfs_pending_snapshot;
struct foxfs_fs_info;
struct foxfs_root_item;
struct foxfs_root;
struct foxfs_path;
struct extent_buffer;

/*
 * Signal that a direct IO write is in progress, to avoid deadlock for sync
 * direct IO writes when fsync is called during the direct IO write path.
 */
#define FOXFS_TRANS_DIO_WRITE_STUB	((void *) 1)

/* Radix-tree tag for roots that are part of the transaction. */
#define FOXFS_ROOT_TRANS_TAG			0

enum foxfs_trans_state {
	TRANS_STATE_RUNNING,
	TRANS_STATE_COMMIT_PREP,
	TRANS_STATE_COMMIT_START,
	TRANS_STATE_COMMIT_DOING,
	TRANS_STATE_UNBLOCKED,
	TRANS_STATE_SUPER_COMMITTED,
	TRANS_STATE_COMPLETED,
	TRANS_STATE_MAX,
};

#define FOXFS_TRANS_HAVE_FREE_BGS	0
#define FOXFS_TRANS_DIRTY_BG_RUN	1

struct foxfs_transaction {
	u64 transid;
	/*
	 * total external writers(USERSPACE/START/ATTACH) in this
	 * transaction, it must be zero before the transaction is
	 * being committed
	 */
	atomic_t num_extwriters;
	/*
	 * total writers in this transaction, it must be zero before the
	 * transaction can end
	 */
	atomic_t num_writers;
	refcount_t use_count;

	unsigned long flags;

	/* Be protected by fs_info->trans_lock when we want to change it. */
	enum foxfs_trans_state state;
	int aborted;
	struct list_head list;
	struct extent_io_tree dirty_pages;
	time64_t start_time;
	wait_queue_head_t writer_wait;
	wait_queue_head_t commit_wait;
	struct list_head pending_snapshots;
	struct list_head dev_update_list;
	struct list_head switch_commits;
	struct list_head dirty_bgs;
	struct list_head dropped_roots;
	struct extent_io_tree pinned_extents;

	/*
	 * We need to make sure block group deletion doesn't race with the
	 * dirty block group item updates done outside the commit critical
	 * section. This mutex keeps them from stomping on each other.
	 */
	struct mutex dirty_bgs_update_mutex;
	spinlock_t dirty_bgs_lock;
	/* Protected by spin lock fs_info->unused_bgs_lock. */
	struct list_head deleted_bgs;
	spinlock_t dropped_roots_lock;
	struct foxfs_delayed_ref_root delayed_refs;
	struct foxfs_fs_info *fs_info;

	/*
	 * Number of ordered extents the transaction must wait for before
	 * committing. These are ordered extents started by a fast fsync.
	 */
	atomic_t pending_ordered;
	wait_queue_head_t pending_wait;
};

/*
 * Number of extent buffers a transaction handle tracks for writeback
 * inhibition. The CLOCK reference bits pack into a u32 so this must not exceed
 * 32, and keeping it a power of two lets the compiler reduce the CLOCK hand
 * modulo to a mask.
 */
#define FOXFS_INHIBITED_EBS_SLOTS				8

static_assert(FOXFS_INHIBITED_EBS_SLOTS <= 32);
static_assert(FOXFS_INHIBITED_EBS_SLOTS != 0 &&
	      (FOXFS_INHIBITED_EBS_SLOTS & (FOXFS_INHIBITED_EBS_SLOTS - 1)) == 0);

struct foxfs_trans_handle {
	u64 transid;
	u64 bytes_reserved;
	u64 delayed_refs_bytes_reserved;
	u64 chunk_bytes_reserved;
	unsigned long delayed_ref_updates;
	unsigned long delayed_ref_csum_deletions;
	struct foxfs_transaction *transaction;
	struct foxfs_block_rsv *block_rsv;
	struct foxfs_block_rsv *orig_rsv;
	/* Set by a task that wants to create a snapshot. */
	struct foxfs_pending_snapshot *pending_snapshot;
	refcount_t use_count;
	unsigned int type;
	/*
	 * Error code of transaction abort, set outside of locks and must use
	 * the READ_ONCE/WRITE_ONCE access
	 */
	short aborted;
	bool adding_csums;
	bool allocating_chunk;
	bool removing_chunk;
	bool reloc_reserved;
	bool in_fsync;
	struct foxfs_fs_info *fs_info;
	struct list_head new_bgs;
	struct foxfs_block_rsv delayed_rsv;

	/* Extent buffers this handle has inhibited writeback on. */
	struct extent_buffer *inhibited_ebs[FOXFS_INHIBITED_EBS_SLOTS];
	/* CLOCK reference bit per slot. */
	u32 inhibited_ebs_referenced;
	u32 nr_inhibited_ebs;
	/* CLOCK hand. */
	u32 inhibited_ebs_hand;
};

/*
 * The abort status can be changed between calls and is not protected by locks.
 * This accepts foxfs_transaction and foxfs_trans_handle as types. Once it's
 * set to a non-zero value it does not change, so the macro should be in checks
 * but is not necessary for further reads of the value.
 */
#define TRANS_ABORTED(trans)		(unlikely(READ_ONCE((trans)->aborted)))

struct foxfs_pending_snapshot {
	struct dentry *dentry;
	struct foxfs_inode *dir;
	struct foxfs_root *root;
	struct foxfs_root_item *root_item;
	struct foxfs_root *snap;
	struct foxfs_qgroup_inherit *inherit;
	struct foxfs_path *path;
	/* block reservation for the operation */
	struct foxfs_block_rsv block_rsv;
	/* extra metadata reservation for relocation */
	int error;
	/* Preallocated anonymous block device number */
	dev_t anon_dev;
	bool readonly;
	struct list_head list;
};

static inline void foxfs_set_inode_last_trans(struct foxfs_trans_handle *trans,
					      struct foxfs_inode *inode)
{
	spin_lock(&inode->lock);
	inode->last_trans = trans->transaction->transid;
	inode->last_sub_trans = foxfs_get_root_log_transid(inode->root);
	inode->last_log_commit = inode->last_sub_trans - 1;
	spin_unlock(&inode->lock);
}

/*
 * Make qgroup codes to skip given qgroupid, means the old/new_roots for
 * qgroup won't contain the qgroupid in it.
 */
static inline void foxfs_set_skip_qgroup(struct foxfs_trans_handle *trans,
					 u64 qgroupid)
{
	struct foxfs_delayed_ref_root *delayed_refs;

	delayed_refs = &trans->transaction->delayed_refs;
	WARN_ON(delayed_refs->qgroup_to_skip);
	delayed_refs->qgroup_to_skip = qgroupid;
}

static inline void foxfs_clear_skip_qgroup(struct foxfs_trans_handle *trans)
{
	struct foxfs_delayed_ref_root *delayed_refs;

	delayed_refs = &trans->transaction->delayed_refs;
	WARN_ON(!delayed_refs->qgroup_to_skip);
	delayed_refs->qgroup_to_skip = 0;
}

/*
 * We want the transaction abort to print stack trace only for errors where the
 * cause could be a bug, eg. due to ENOSPC, and not for common errors that are
 * caused by external factors.
 */
static inline bool foxfs_abort_should_print_stack(int error)
{
	switch (error) {
	case -EIO:
	case -EROFS:
	case -ENOMEM:
		return false;
	}
	return true;
}

/*
 * Compile-time and run-time verification of error passed to transaction abort.
 * Direct constants will be caught at compile time, errors read from variables
 * can be caught only at run-time and will warn under debugging config.
 *
 * How verification works:
 * - accepted builtin constants are all -EIO and such
 * - for compile-time check, invalid condition produces a negative-sized array
 *   type, valid zero-sized
 * - when a variable is passed as error the first check is a no-op
 * - with enabled debugging, the second array type size is constructed from the
 *   real variable value, valid condition produces array of size 1
 * - sizeof(type) does not generate any code
 */
#define VERIFY_NEGATIVE_ERROR(error)						\
do {										\
	(void)sizeof(char[-!(__builtin_constant_p(error) ? (error) < 0 : 1)]);	\
	if (IS_ENABLED(CONFIG_FOXFS_DEBUG)) {					\
		if (sizeof(char[(error) < 0]) != 1)				\
			DEBUG_WARN("error >= 0 passed to foxfs_abort_transaction()"); \
	}									\
} while(0)

/*
 * Call foxfs_abort_transaction() as early as possible when an error condition
 * is detected, that way the exact stack trace is reported for some errors.
 *
 * Error number must be negative as it encodes whether it's the first abort.
 */
#define foxfs_abort_transaction(trans, error)		\
do {								\
	int __error = (error);					\
								\
	VERIFY_NEGATIVE_ERROR(error);				\
	/* Report first abort since mount */			\
	if (!test_and_set_bit(FOXFS_FS_STATE_TRANS_ABORTED,	\
			&((trans)->fs_info->fs_state))) {	\
		WARN_ON(foxfs_abort_should_print_stack(__error)); \
		__error = -__error;				\
	}							\
	__foxfs_abort_transaction((trans), __func__,		\
				  __LINE__, __error);		\
} while (0)

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
bool foxfs_is_dummy_transaction(const struct foxfs_trans_handle *trans);
void foxfs_init_dummy_trans(struct foxfs_trans_handle *trans,
			    struct foxfs_fs_info *fs_info);
#else
static inline bool foxfs_is_dummy_transaction(const struct foxfs_trans_handle *trans)
{
	return false;
}
#endif

int foxfs_end_transaction(struct foxfs_trans_handle *trans);
struct foxfs_trans_handle *foxfs_start_transaction(struct foxfs_root *root,
						   unsigned int num_items);
struct foxfs_trans_handle *foxfs_start_transaction_fallback_global_rsv(
					struct foxfs_root *root,
					unsigned int num_items);
struct foxfs_trans_handle *foxfs_join_transaction(struct foxfs_root *root);
struct foxfs_trans_handle *foxfs_join_transaction_nostart(struct foxfs_root *root);
struct foxfs_trans_handle *foxfs_attach_transaction(struct foxfs_root *root);
struct foxfs_trans_handle *foxfs_attach_transaction_barrier(
					struct foxfs_root *root);
int foxfs_wait_for_commit(struct foxfs_fs_info *fs_info, u64 transid);

void foxfs_add_dead_root(struct foxfs_root *root);
void foxfs_maybe_wake_unfinished_drop(struct foxfs_fs_info *fs_info);
int foxfs_clean_one_deleted_snapshot(struct foxfs_fs_info *fs_info);
int foxfs_commit_transaction(struct foxfs_trans_handle *trans);
void foxfs_commit_transaction_async(struct foxfs_trans_handle *trans);
int foxfs_commit_current_transaction(struct foxfs_root *root);
int foxfs_end_transaction_throttle(struct foxfs_trans_handle *trans);
bool foxfs_should_end_transaction(struct foxfs_trans_handle *trans);
void foxfs_throttle(struct foxfs_fs_info *fs_info);
int foxfs_record_root_in_trans(struct foxfs_trans_handle *trans,
				struct foxfs_root *root);
int foxfs_write_marked_extents(struct foxfs_fs_info *fs_info,
				struct extent_io_tree *dirty_pages, int mark);
int foxfs_wait_tree_log_extents(struct foxfs_root *root, int mark);
int foxfs_transaction_blocked(struct foxfs_fs_info *info);
void foxfs_put_transaction(struct foxfs_transaction *transaction);
void foxfs_add_dropped_root(struct foxfs_trans_handle *trans,
			    struct foxfs_root *root);
void foxfs_trans_release_chunk_metadata(struct foxfs_trans_handle *trans);
void __cold __foxfs_abort_transaction(struct foxfs_trans_handle *trans,
				      const char *function,
				      unsigned int line, int error);

int __init foxfs_transaction_init(void);
void __cold foxfs_transaction_exit(void);

#endif
