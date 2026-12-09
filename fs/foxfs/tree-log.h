/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2008 Oracle.  All rights reserved.
 */

#ifndef FOXFS_TREE_LOG_H
#define FOXFS_TREE_LOG_H

#include <linux/list.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include "transaction.h"

enum foxfs_log_mode {
	/* Log everything about an inode. */
	LOG_INODE_ALL,
	/* Log just enough to recreate the inode during log replay. */
	LOG_INODE_EXISTS,
};

struct inode;
struct dentry;
struct foxfs_ordered_extent;
struct foxfs_root;
struct foxfs_trans_handle;

/* return value for foxfs_log_dentry_safe that means we don't need to log it at all */
#define FOXFS_NO_LOG_SYNC 256

/*
 * We can't use the tree log for whatever reason, force a transaction commit.
 * We use a negative value because there are functions through the logging code
 * that need to return an error (< 0 value), false (0) or true (1). Any negative
 * value will do, as it will cause the log to be marked for a full sync.
 */
#define FOXFS_LOG_FORCE_COMMIT				(-(MAX_ERRNO + 1))

struct foxfs_log_ctx {
	int log_ret;
	int log_transid;
	bool log_new_dentries;
	bool logging_new_name;
	bool logging_new_delayed_dentries;
	/* Indicate if the inode being logged was logged before. */
	bool logged_before;
	struct foxfs_inode *inode;
	struct list_head list;
	/* Only used for fast fsyncs. */
	struct list_head ordered_extents;
	struct list_head conflict_inodes;
	int num_conflict_inodes;
	bool logging_conflict_inodes;
	/*
	 * Used for fsyncs that need to copy items from the subvolume tree to
	 * the log tree (full sync flag set or copy everything flag set) to
	 * avoid allocating a temporary extent buffer while holding a lock on
	 * an extent buffer of the subvolume tree and under the log transaction.
	 * Also helps to avoid allocating and freeing a temporary extent buffer
	 * in case we need to process multiple leaves from the subvolume tree.
	 */
	struct extent_buffer *scratch_eb;
};

void foxfs_init_log_ctx(struct foxfs_log_ctx *ctx, struct foxfs_inode *inode);
void foxfs_init_log_ctx_scratch_eb(struct foxfs_log_ctx *ctx);
void foxfs_release_log_ctx_extents(struct foxfs_log_ctx *ctx);

static inline void foxfs_set_log_full_commit(struct foxfs_trans_handle *trans)
{
	WRITE_ONCE(trans->fs_info->last_trans_log_full_commit, trans->transid);
}

static inline int foxfs_need_log_full_commit(struct foxfs_trans_handle *trans)
{
	return READ_ONCE(trans->fs_info->last_trans_log_full_commit) ==
		trans->transid;
}

int foxfs_sync_log(struct foxfs_trans_handle *trans,
		   struct foxfs_root *root, struct foxfs_log_ctx *ctx);
void foxfs_free_log(struct foxfs_trans_handle *trans, struct foxfs_root *root);
void foxfs_free_log_root_tree(struct foxfs_trans_handle *trans, struct foxfs_fs_info *fs_info);
int foxfs_recover_log_trees(struct foxfs_root *tree_root);
int foxfs_log_dentry_safe(struct foxfs_trans_handle *trans,
			  struct dentry *dentry,
			  struct foxfs_log_ctx *ctx);
void foxfs_del_dir_entries_in_log(struct foxfs_trans_handle *trans,
				  const struct fscrypt_str *name,
				  struct foxfs_inode *dir, u64 index);
void foxfs_del_inode_ref_in_log(struct foxfs_trans_handle *trans,
				const struct fscrypt_str *name,
				struct foxfs_inode *inode,
				struct foxfs_inode *dir);
void foxfs_end_log_trans(struct foxfs_root *root);
void foxfs_pin_log_trans(struct foxfs_root *root);
void foxfs_record_unlink_dir(struct foxfs_trans_handle *trans,
			     struct foxfs_inode *dir, struct foxfs_inode *inode,
			     bool for_rename);
void foxfs_record_snapshot_destroy(struct foxfs_trans_handle *trans,
				   struct foxfs_inode *dir);
void foxfs_record_new_subvolume(const struct foxfs_trans_handle *trans,
				struct foxfs_inode *dir);
void foxfs_log_new_name(struct foxfs_trans_handle *trans,
			struct dentry *old_dentry, struct foxfs_inode *old_dir,
			u64 old_dir_index, struct dentry *parent);

#endif
