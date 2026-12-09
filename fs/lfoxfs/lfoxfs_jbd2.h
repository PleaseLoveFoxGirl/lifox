// SPDX-License-Identifier: GPL-2.0+
/*
 * lfoxfs_jbd2.h
 *
 * Written by Stephen C. Tweedie <sct@redhat.com>, 1999
 *
 * Copyright 1998--1999 Red Hat corp --- All Rights Reserved
 *
 * Lfoxfs-specific journaling extensions.
 */

#ifndef _LFOXFS_JBD2_H
#define _LFOXFS_JBD2_H

#include <linux/fs.h>
#include <linux/jbd2.h>
#include "lfoxfs.h"

#define LFOXFS_JOURNAL(inode)	(LFOXFS_SB((inode)->i_sb)->s_journal)

/* Define the number of blocks we need to account to a transaction to
 * modify one block of data.
 *
 * We may have to touch one inode, one bitmap buffer, up to three
 * indirection blocks, the group and superblock summaries, and the data
 * block to complete the transaction.
 *
 * For extents-enabled fs we may have to allocate and modify up to
 * 5 levels of tree, data block (for each of these we need bitmap + group
 * summaries), root which is stored in the inode, sb
 */

#define LFOXFS_SINGLEDATA_TRANS_BLOCKS(sb)				\
	(lfoxfs_has_feature_extents(sb) ? 20U : 8U)

/* Extended attribute operations touch at most two data buffers,
 * two bitmap buffers, and two group summaries, in addition to the inode
 * and the superblock, which are already accounted for. */

#define LFOXFS_XATTR_TRANS_BLOCKS		6U

/* Define the minimum size for a transaction which modifies data.  This
 * needs to take into account the fact that we may end up modifying two
 * quota files too (one for the group, one for the user quota).  The
 * superblock only gets updated once, of course, so don't bother
 * counting that again for the quota updates. */

#define LFOXFS_DATA_TRANS_BLOCKS(sb)	(LFOXFS_SINGLEDATA_TRANS_BLOCKS(sb) + \
					 LFOXFS_XATTR_TRANS_BLOCKS - 2 + \
					 LFOXFS_MAXQUOTAS_TRANS_BLOCKS(sb))

/*
 * Define the number of metadata blocks we need to account to modify data.
 *
 * This include super block, inode block, quota blocks and xattr blocks
 */
#define LFOXFS_META_TRANS_BLOCKS(sb)	(LFOXFS_XATTR_TRANS_BLOCKS + \
					LFOXFS_MAXQUOTAS_TRANS_BLOCKS(sb))

/* Define an arbitrary limit for the amount of data we will anticipate
 * writing to any given transaction.  For unbounded transactions such as
 * write(2) and truncate(2) we can write more than this, but we always
 * start off at the maximum transaction size and grow the transaction
 * optimistically as we go. */

#define LFOXFS_MAX_TRANS_DATA		64U

/* We break up a large truncate or write transaction once the handle's
 * buffer credits gets this low, we need either to extend the
 * transaction or to start a new one.  Reserve enough space here for
 * inode, bitmap, superblock, group and indirection updates for at least
 * one block, plus two quota updates.  Quota allocations are not
 * needed. */

#define LFOXFS_RESERVE_TRANS_BLOCKS	12U

/*
 * Number of credits needed if we need to insert an entry into a
 * directory.  For each new index block, we need 4 blocks (old index
 * block, new index block, bitmap block, bg summary).  For normal
 * htree directories there are 2 levels; if the largedir feature
 * enabled it's 3 levels.
 */
#define LFOXFS_INDEX_EXTRA_TRANS_BLOCKS	12U

#ifdef CONFIG_QUOTA
/* Amount of blocks needed for quota update - we know that the structure was
 * allocated so we need to update only data block */
#define LFOXFS_QUOTA_TRANS_BLOCKS(sb) ((lfoxfs_quota_capable(sb)) ? 1 : 0)
/* Amount of blocks needed for quota insert/delete - we do some block writes
 * but inode, sb and group updates are done only once */
#define LFOXFS_QUOTA_INIT_BLOCKS(sb) ((lfoxfs_quota_capable(sb)) ?\
		(DQUOT_INIT_ALLOC*(LFOXFS_SINGLEDATA_TRANS_BLOCKS(sb)-3)\
		 +3+DQUOT_INIT_REWRITE) : 0)

#define LFOXFS_QUOTA_DEL_BLOCKS(sb) ((lfoxfs_quota_capable(sb)) ?\
		(DQUOT_DEL_ALLOC*(LFOXFS_SINGLEDATA_TRANS_BLOCKS(sb)-3)\
		 +3+DQUOT_DEL_REWRITE) : 0)
#else
#define LFOXFS_QUOTA_TRANS_BLOCKS(sb) 0
#define LFOXFS_QUOTA_INIT_BLOCKS(sb) 0
#define LFOXFS_QUOTA_DEL_BLOCKS(sb) 0
#endif
#define LFOXFS_MAXQUOTAS_TRANS_BLOCKS(sb) (LFOXFS_MAXQUOTAS*LFOXFS_QUOTA_TRANS_BLOCKS(sb))
#define LFOXFS_MAXQUOTAS_INIT_BLOCKS(sb) (LFOXFS_MAXQUOTAS*LFOXFS_QUOTA_INIT_BLOCKS(sb))
#define LFOXFS_MAXQUOTAS_DEL_BLOCKS(sb) (LFOXFS_MAXQUOTAS*LFOXFS_QUOTA_DEL_BLOCKS(sb))

/*
 * Lfoxfs handle operation types -- for logging purposes
 */
#define LFOXFS_HT_MISC             0
#define LFOXFS_HT_INODE            1
#define LFOXFS_HT_WRITE_PAGE       2
#define LFOXFS_HT_MAP_BLOCKS       3
#define LFOXFS_HT_DIR              4
#define LFOXFS_HT_TRUNCATE         5
#define LFOXFS_HT_QUOTA            6
#define LFOXFS_HT_RESIZE           7
#define LFOXFS_HT_MIGRATE          8
#define LFOXFS_HT_MOVE_EXTENTS     9
#define LFOXFS_HT_XATTR           10
#define LFOXFS_HT_EXT_CONVERT     11
#define LFOXFS_HT_MAX             12

int
lfoxfs_mark_iloc_dirty(handle_t *handle,
		     struct inode *inode,
		     struct lfoxfs_iloc *iloc);

/*
 * On success, We end up with an outstanding reference count against
 * iloc->bh.  This _must_ be cleaned up later.
 */

int lfoxfs_reserve_inode_write(handle_t *handle, struct inode *inode,
			struct lfoxfs_iloc *iloc);

#define lfoxfs_mark_inode_dirty(__h, __i)					\
		__lfoxfs_mark_inode_dirty((__h), (__i), __func__, __LINE__)
int __lfoxfs_mark_inode_dirty(handle_t *handle, struct inode *inode,
				const char *func, unsigned int line);

int lfoxfs_expand_extra_isize(struct inode *inode,
			    unsigned int new_extra_isize,
			    struct lfoxfs_iloc *iloc);
/*
 * Wrapper functions with which lfoxfs calls into JBD.
 */
int __lfoxfs_journal_get_write_access(const char *where, unsigned int line,
				    handle_t *handle, struct super_block *sb,
				    struct buffer_head *bh,
				    enum lfoxfs_journal_trigger_type trigger_type);

int __lfoxfs_forget(const char *where, unsigned int line, handle_t *handle,
		  int is_metadata, struct inode *inode,
		  struct buffer_head *bh, lfoxfs_fsblk_t blocknr);

int __lfoxfs_journal_get_create_access(const char *where, unsigned int line,
				handle_t *handle, struct super_block *sb,
				struct buffer_head *bh,
				enum lfoxfs_journal_trigger_type trigger_type);

int __lfoxfs_handle_dirty_metadata(const char *where, unsigned int line,
				 handle_t *handle, struct inode *inode,
				 struct buffer_head *bh);

#define lfoxfs_journal_get_write_access(handle, sb, bh, trigger_type) \
	__lfoxfs_journal_get_write_access(__func__, __LINE__, (handle), (sb), \
					(bh), (trigger_type))
#define lfoxfs_forget(handle, is_metadata, inode, bh, block_nr) \
	__lfoxfs_forget(__func__, __LINE__, (handle), (is_metadata), (inode), \
		      (bh), (block_nr))
#define lfoxfs_journal_get_create_access(handle, sb, bh, trigger_type) \
	__lfoxfs_journal_get_create_access(__func__, __LINE__, (handle), (sb), \
					 (bh), (trigger_type))
#define lfoxfs_handle_dirty_metadata(handle, inode, bh) \
	__lfoxfs_handle_dirty_metadata(__func__, __LINE__, (handle), (inode), \
				     (bh))

handle_t *__lfoxfs_journal_start_sb(struct inode *inode, struct super_block *sb,
				  unsigned int line, int type, int blocks,
				  int rsv_blocks, int revoke_creds);
int __lfoxfs_journal_stop(const char *where, unsigned int line, handle_t *handle);

/* Note:  Do not use this for NULL handles.  This is only to determine if
 * a properly allocated handle is using a journal or not. */
static inline int lfoxfs_handle_valid(handle_t *handle)
{
	return (handle && !handle->h_invalid);
}

static inline void lfoxfs_handle_sync(handle_t *handle)
{
	if (lfoxfs_handle_valid(handle))
		handle->h_sync = 1;
}

static inline int lfoxfs_handle_is_aborted(handle_t *handle)
{
	if (lfoxfs_handle_valid(handle))
		return is_handle_aborted(handle);
	return 0;
}

static inline int lfoxfs_free_metadata_revoke_credits(struct super_block *sb,
						    int blocks)
{
	/* Freeing each metadata block can result in freeing one cluster */
	return blocks * LFOXFS_SB(sb)->s_cluster_ratio;
}

static inline int lfoxfs_trans_default_revoke_credits(struct super_block *sb)
{
	return lfoxfs_free_metadata_revoke_credits(sb, 8);
}

#define lfoxfs_journal_start_sb(sb, type, nblocks)			\
	__lfoxfs_journal_start_sb(NULL, (sb), __LINE__, (type), (nblocks), 0,\
				lfoxfs_trans_default_revoke_credits(sb))

#define lfoxfs_journal_start(inode, type, nblocks)			\
	__lfoxfs_journal_start((inode), __LINE__, (type), (nblocks), 0,	\
			     lfoxfs_trans_default_revoke_credits((inode)->i_sb))

#define lfoxfs_journal_start_with_reserve(inode, type, blocks, rsv_blocks)\
	__lfoxfs_journal_start((inode), __LINE__, (type), (blocks), (rsv_blocks),\
			     lfoxfs_trans_default_revoke_credits((inode)->i_sb))

#define lfoxfs_journal_start_with_revoke(inode, type, blocks, revoke_creds) \
	__lfoxfs_journal_start((inode), __LINE__, (type), (blocks), 0,	\
			     (revoke_creds))

static inline handle_t *__lfoxfs_journal_start(struct inode *inode,
					     unsigned int line, int type,
					     int blocks, int rsv_blocks,
					     int revoke_creds)
{
	return __lfoxfs_journal_start_sb(inode, inode->i_sb, line, type, blocks,
				       rsv_blocks, revoke_creds);
}

#define lfoxfs_journal_stop(handle) \
	__lfoxfs_journal_stop(__func__, __LINE__, (handle))

#define lfoxfs_journal_start_reserved(handle, type) \
	__lfoxfs_journal_start_reserved((handle), __LINE__, (type))

handle_t *__lfoxfs_journal_start_reserved(handle_t *handle, unsigned int line,
					int type);

static inline handle_t *lfoxfs_journal_current_handle(void)
{
	return journal_current_handle();
}

static inline int lfoxfs_journal_extend(handle_t *handle, int nblocks, int revoke)
{
	if (lfoxfs_handle_valid(handle))
		return jbd2_journal_extend(handle, nblocks, revoke);
	return 0;
}

static inline int lfoxfs_journal_restart(handle_t *handle, int nblocks,
				       int revoke)
{
	if (lfoxfs_handle_valid(handle))
		return jbd2__journal_restart(handle, nblocks, revoke, GFP_NOFS);
	return 0;
}

int __lfoxfs_journal_ensure_credits(handle_t *handle, int check_cred,
				  int extend_cred, int revoke_cred);


/*
 * Ensure @handle has at least @check_creds credits available. If not,
 * transaction will be extended or restarted to contain at least @extend_cred
 * credits. Before restarting transaction @fn is executed to allow for cleanup
 * before the transaction is restarted.
 *
 * The return value is < 0 in case of error, 0 in case the handle has enough
 * credits or transaction extension succeeded, 1 in case transaction had to be
 * restarted.
 */
#define lfoxfs_journal_ensure_credits_fn(handle, check_cred, extend_cred,	\
				       revoke_cred, fn) \
({									\
	__label__ __ensure_end;						\
	int err = __lfoxfs_journal_ensure_credits((handle), (check_cred),	\
					(extend_cred), (revoke_cred));	\
									\
	if (err <= 0)							\
		goto __ensure_end;					\
	err = (fn);							\
	if (err < 0)							\
		goto __ensure_end;					\
	err = lfoxfs_journal_restart((handle), (extend_cred), (revoke_cred)); \
	if (err == 0)							\
		err = 1;						\
__ensure_end:								\
	err;								\
})

/*
 * Ensure given handle has at least requested amount of credits available,
 * possibly restarting transaction if needed. We also make sure the transaction
 * has space for at least lfoxfs_trans_default_revoke_credits(sb) revoke records
 * as freeing one or two blocks is very common pattern and requesting this is
 * very cheap.
 */
static inline int lfoxfs_journal_ensure_credits(handle_t *handle, int credits,
					      int revoke_creds)
{
	return lfoxfs_journal_ensure_credits_fn(handle, credits, credits,
				revoke_creds, 0);
}

static inline int lfoxfs_journal_blocks_per_folio(struct inode *inode)
{
	if (LFOXFS_JOURNAL(inode) != NULL)
		return jbd2_journal_blocks_per_folio(inode);
	return 0;
}

static inline int lfoxfs_journal_force_commit(journal_t *journal)
{
	if (journal)
		return jbd2_journal_force_commit(journal);
	return 0;
}

static inline int lfoxfs_jbd2_inode_add_write(handle_t *handle,
		struct inode *inode, loff_t start_byte, loff_t length)
{
	if (lfoxfs_handle_valid(handle))
		return jbd2_journal_inode_ranged_write(handle,
				LFOXFS_I(inode)->jinode, start_byte, length);
	return 0;
}

static inline int lfoxfs_jbd2_inode_add_wait(handle_t *handle,
		struct inode *inode, loff_t start_byte, loff_t length)
{
	if (lfoxfs_handle_valid(handle))
		return jbd2_journal_inode_ranged_wait(handle,
				LFOXFS_I(inode)->jinode, start_byte, length);
	return 0;
}

static inline void lfoxfs_update_inode_fsync_trans(handle_t *handle,
						 struct inode *inode,
						 int datasync)
{
	struct lfoxfs_inode_info *ei = LFOXFS_I(inode);

	if (lfoxfs_handle_valid(handle) && !is_handle_aborted(handle)) {
		ei->i_sync_tid = handle->h_transaction->t_tid;
		if (datasync)
			ei->i_datasync_tid = handle->h_transaction->t_tid;
	}
}

/* super.c */
int lfoxfs_force_commit(struct super_block *sb);

/*
 * Lfoxfs inode journal modes
 */
#define LFOXFS_INODE_JOURNAL_DATA_MODE	0x01 /* journal data mode */
#define LFOXFS_INODE_ORDERED_DATA_MODE	0x02 /* ordered data mode */
#define LFOXFS_INODE_WRITEBACK_DATA_MODE	0x04 /* writeback data mode */

int lfoxfs_inode_journal_mode(struct inode *inode);

static inline int lfoxfs_should_journal_data(struct inode *inode)
{
	return lfoxfs_inode_journal_mode(inode) & LFOXFS_INODE_JOURNAL_DATA_MODE;
}

static inline int lfoxfs_should_order_data(struct inode *inode)
{
	/*
	 * inodes using the iomap buffered I/O path do not use the
	 * data=ordered mode.
	 */
	return !lfoxfs_inode_buffered_iomap(inode) &&
		(lfoxfs_inode_journal_mode(inode) & LFOXFS_INODE_ORDERED_DATA_MODE);
}

static inline int lfoxfs_should_writeback_data(struct inode *inode)
{
	return lfoxfs_inode_journal_mode(inode) & LFOXFS_INODE_WRITEBACK_DATA_MODE;
}

static inline int lfoxfs_free_data_revoke_credits(struct inode *inode, int blocks)
{
	if (test_opt(inode->i_sb, DATA_FLAGS) == LFOXFS_MOUNT_JOURNAL_DATA)
		return 0;
	if (!lfoxfs_should_journal_data(inode))
		return 0;
	/*
	 * Data blocks in one extent are contiguous, just account for partial
	 * clusters at extent boundaries
	 */
	return blocks + 2*(LFOXFS_SB(inode->i_sb)->s_cluster_ratio - 1);
}

/*
 * This function controls whether or not we should try to go down the
 * dioread_nolock code paths, which makes it safe to avoid taking
 * i_rwsem for direct I/O reads.  This only works for extent-based
 * files, and it doesn't work if data journaling is enabled, since the
 * dioread_nolock code uses b_private to pass information back to the
 * I/O completion handler, and this conflicts with the jbd's use of
 * b_private.
 */
static inline int lfoxfs_should_dioread_nolock(struct inode *inode)
{
	if (!test_opt(inode->i_sb, DIOREAD_NOLOCK))
		return 0;
	if (!S_ISREG(inode->i_mode))
		return 0;
	if (!(lfoxfs_test_inode_flag(inode, LFOXFS_INODE_EXTENTS)))
		return 0;
	if (lfoxfs_should_journal_data(inode))
		return 0;
	/* temporary fix to prevent generic/422 test failures */
	if (!test_opt(inode->i_sb, DELALLOC))
		return 0;
	return 1;
}

/*
 * Pass journal explicitly as it may not be cached in the sbi->s_journal in some
 * cases
 */
static inline int lfoxfs_journal_destroy(struct lfoxfs_sb_info *sbi, journal_t *journal)
{
	int err = 0;

	/*
	 * At this point only two things can be operating on the journal.
	 * JBD2 thread performing transaction commit and s_sb_upd_work
	 * issuing sb update through the journal. Once we set
	 * LFOXFS_JOURNAL_DESTROY, new lfoxfs_handle_error() calls will not
	 * queue s_sb_upd_work and lfoxfs_force_commit() makes sure any
	 * lfoxfs_handle_error() calls from the running transaction commit are
	 * finished. Hence no new s_sb_upd_work can be queued after we
	 * flush it here.
	 */
	lfoxfs_set_mount_flag(sbi->s_sb, LFOXFS_MF_JOURNAL_DESTROY);

	lfoxfs_force_commit(sbi->s_sb);
	flush_work(&sbi->s_sb_upd_work);

	err = jbd2_journal_destroy(journal);
	sbi->s_journal = NULL;

	return err;
}

#endif	/* _LFOXFS_JBD2_H */
