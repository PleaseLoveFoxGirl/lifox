// SPDX-License-Identifier: GPL-2.0
/*
 * Interface between lfoxfs and JBD
 */

#include "lfoxfs_jbd2.h"
#include <kunit/static_stub.h>

#include <trace/events/lfoxfs.h>

int lfoxfs_inode_journal_mode(struct inode *inode)
{
	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_inode_journal_mode, inode);

	if (LFOXFS_JOURNAL(inode) == NULL)
		return LFOXFS_INODE_WRITEBACK_DATA_MODE;	/* writeback */
	/* We do not support data journalling with delayed allocation */
	if (!S_ISREG(inode->i_mode) ||
	    lfoxfs_test_inode_flag(inode, LFOXFS_INODE_EA_INODE) ||
	    test_opt(inode->i_sb, DATA_FLAGS) == LFOXFS_MOUNT_JOURNAL_DATA ||
	    (lfoxfs_test_inode_flag(inode, LFOXFS_INODE_JOURNAL_DATA) &&
	    !test_opt(inode->i_sb, DELALLOC))) {
		/*
		 * We do not support data journalling for encrypted data
		 * and buffered IOMAP path.
		 */
		if (S_ISREG(inode->i_mode) &&
		    (IS_ENCRYPTED(inode) || lfoxfs_inode_buffered_iomap(inode)))
			return LFOXFS_INODE_ORDERED_DATA_MODE;  /* ordered */
		return LFOXFS_INODE_JOURNAL_DATA_MODE;	/* journal data */
	}
	if (test_opt(inode->i_sb, DATA_FLAGS) == LFOXFS_MOUNT_ORDERED_DATA)
		return LFOXFS_INODE_ORDERED_DATA_MODE;	/* ordered */
	if (test_opt(inode->i_sb, DATA_FLAGS) == LFOXFS_MOUNT_WRITEBACK_DATA)
		return LFOXFS_INODE_WRITEBACK_DATA_MODE;	/* writeback */
	BUG();
}

/* Just increment the non-pointer handle value */
static handle_t *lfoxfs_get_nojournal(void)
{
	handle_t *handle = current->journal_info;

	BUG_ON(handle && !handle->h_invalid);

	if (!handle) {
		handle = jbd2_alloc_handle(GFP_NOFS);
		if (!handle)
			return ERR_PTR(-ENOMEM);
		handle->h_invalid = 1;
		/*
		 * This is done by start_this_handle() if journalling
		 * is enabled.
		 */
		handle->saved_alloc_context = memalloc_nofs_save();
		current->journal_info = handle;
	}
	handle->h_ref++;
	return handle;
}


/* Decrement the non-pointer handle value */
static void lfoxfs_put_nojournal(handle_t *handle)
{
	BUG_ON(handle->h_ref == 0);

	handle->h_ref--;
	if (handle->h_ref == 0) {
		memalloc_nofs_restore(handle->saved_alloc_context);
		jbd2_free_handle(handle);
		current->journal_info = NULL;
	}
}

/*
 * Wrappers for jbd2_journal_start/end.
 */
static int lfoxfs_journal_check_start(struct super_block *sb)
{
	int ret;
	journal_t *journal;

	might_sleep();

	ret = lfoxfs_emergency_state(sb);
	if (unlikely(ret))
		return ret;

	if (WARN_ON_ONCE(sb_rdonly(sb)))
		return -EROFS;

	WARN_ON(sb->s_writers.frozen == SB_FREEZE_COMPLETE);
	journal = LFOXFS_SB(sb)->s_journal;
	/*
	 * Special case here: if the journal has aborted behind our
	 * backs (eg. EIO in the commit thread), then we still need to
	 * take the FS itself readonly cleanly.
	 */
	if (journal && is_journal_aborted(journal)) {
		lfoxfs_abort(sb, -journal->j_errno, "Detected aborted journal");
		return -EROFS;
	}
	return 0;
}

handle_t *__lfoxfs_journal_start_sb(struct inode *inode,
				  struct super_block *sb, unsigned int line,
				  int type, int blocks, int rsv_blocks,
				  int revoke_creds)
{
	journal_t *journal;
	int err;
	if (inode)
		trace_lfoxfs_journal_start_inode(inode, blocks, rsv_blocks,
					revoke_creds, type,
					_RET_IP_);
	else
		trace_lfoxfs_journal_start_sb(sb, blocks, rsv_blocks,
					revoke_creds, type,
					_RET_IP_);
	err = lfoxfs_journal_check_start(sb);
	if (err < 0)
		return ERR_PTR(err);

	journal = LFOXFS_SB(sb)->s_journal;
	if (!journal || (LFOXFS_SB(sb)->s_mount_state & LFOXFS_FC_REPLAY))
		return lfoxfs_get_nojournal();
	return jbd2__journal_start(journal, blocks, rsv_blocks, revoke_creds,
				   GFP_NOFS, type, line);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(__lfoxfs_journal_start_sb);

int __lfoxfs_journal_stop(const char *where, unsigned int line, handle_t *handle)
{
	struct super_block *sb;
	int err;
	int rc;

	if (!lfoxfs_handle_valid(handle)) {
		lfoxfs_put_nojournal(handle);
		return 0;
	}

	err = handle->h_err;
	if (!handle->h_transaction) {
		rc = jbd2_journal_stop(handle);
		return err ? err : rc;
	}

	sb = handle->h_transaction->t_journal->j_private;
	rc = jbd2_journal_stop(handle);

	if (!err)
		err = rc;
	if (err)
		__lfoxfs_std_error(sb, where, line, err);
	return err;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(__lfoxfs_journal_stop);

handle_t *__lfoxfs_journal_start_reserved(handle_t *handle, unsigned int line,
					int type)
{
	struct super_block *sb;
	int err;

	if (!lfoxfs_handle_valid(handle))
		return lfoxfs_get_nojournal();

	sb = handle->h_journal->j_private;
	trace_lfoxfs_journal_start_reserved(sb,
				jbd2_handle_buffer_credits(handle), _RET_IP_);
	err = lfoxfs_journal_check_start(sb);
	if (err < 0) {
		jbd2_journal_free_reserved(handle);
		return ERR_PTR(err);
	}

	err = jbd2_journal_start_reserved(handle, type, line);
	if (err < 0)
		return ERR_PTR(err);
	return handle;
}

int __lfoxfs_journal_ensure_credits(handle_t *handle, int check_cred,
				  int extend_cred, int revoke_cred)
{
	KUNIT_STATIC_STUB_REDIRECT(__lfoxfs_journal_ensure_credits, handle,
				   check_cred, extend_cred, revoke_cred);

	if (!lfoxfs_handle_valid(handle))
		return 0;
	if (is_handle_aborted(handle))
		return -EROFS;
	if (jbd2_handle_buffer_credits(handle) >= check_cred &&
	    handle->h_revoke_credits >= revoke_cred)
		return 0;
	extend_cred = max(0, extend_cred - jbd2_handle_buffer_credits(handle));
	revoke_cred = max(0, revoke_cred - handle->h_revoke_credits);
	return lfoxfs_journal_extend(handle, extend_cred, revoke_cred);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(__lfoxfs_journal_ensure_credits);

static void lfoxfs_journal_abort_handle(const char *caller, unsigned int line,
				      const char *err_fn,
				      struct buffer_head *bh,
				      handle_t *handle, int err)
{
	char nbuf[16];
	const char *errstr = lfoxfs_decode_error(NULL, err, nbuf);

	BUG_ON(!lfoxfs_handle_valid(handle));

	if (bh)
		BUFFER_TRACE(bh, "abort");

	if (!handle->h_err)
		handle->h_err = err;

	if (is_handle_aborted(handle))
		return;

	printk(KERN_ERR "LFOXFS-fs: %s:%d: aborting transaction: %s in %s\n",
	       caller, line, errstr, err_fn);

	jbd2_journal_abort_handle(handle);
}

static void lfoxfs_check_bdev_write_error(struct super_block *sb)
{
	struct address_space *mapping = sb->s_bdev->bd_mapping;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	int err;

	/*
	 * If the block device has write error flag, it may have failed to
	 * async write out metadata buffers in the background. In this case,
	 * we could read old data from disk and write it out again, which
	 * may lead to on-disk filesystem inconsistency.
	 */
	if (errseq_check(&mapping->wb_err, READ_ONCE(sbi->s_bdev_wb_err))) {
		spin_lock(&sbi->s_bdev_wb_lock);
		err = errseq_check_and_advance(&mapping->wb_err, &sbi->s_bdev_wb_err);
		spin_unlock(&sbi->s_bdev_wb_lock);
		if (err)
			lfoxfs_error_err(sb, -err,
				       "Error while async write back metadata");
	}
}

int __lfoxfs_journal_get_write_access(const char *where, unsigned int line,
				    handle_t *handle, struct super_block *sb,
				    struct buffer_head *bh,
				    enum lfoxfs_journal_trigger_type trigger_type)
{
	int err;

	KUNIT_STATIC_STUB_REDIRECT(__lfoxfs_journal_get_write_access, where, line,
				   handle, sb, bh, trigger_type);

	might_sleep();

	if (lfoxfs_handle_valid(handle)) {
		err = jbd2_journal_get_write_access(handle, bh);
		if (err) {
			lfoxfs_journal_abort_handle(where, line, __func__, bh,
						  handle, err);
			return err;
		}
	} else
		lfoxfs_check_bdev_write_error(sb);
	if (trigger_type == LFOXFS_JTR_NONE ||
	    !lfoxfs_has_feature_metadata_csum(sb))
		return 0;
	BUG_ON(trigger_type >= LFOXFS_JOURNAL_TRIGGER_COUNT);
	jbd2_journal_set_triggers(bh,
		&LFOXFS_SB(sb)->s_journal_triggers[trigger_type].tr_triggers);
	return 0;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(__lfoxfs_journal_get_write_access);

/*
 * The lfoxfs forget function must perform a revoke if we are freeing data
 * which has been journaled.  Metadata (eg. indirect blocks) must be
 * revoked in all cases.
 *
 * "bh" may be NULL: a metadata block may have been freed from memory
 * but there may still be a record of it in the journal, and that record
 * still needs to be revoked.
 */
int __lfoxfs_forget(const char *where, unsigned int line, handle_t *handle,
		  int is_metadata, struct inode *inode,
		  struct buffer_head *bh, lfoxfs_fsblk_t blocknr)
{
	int err;

	might_sleep();

	trace_lfoxfs_forget(inode, is_metadata, blocknr);
	BUFFER_TRACE(bh, "enter");

	lfoxfs_debug("forgetting bh %p: is_metadata=%d, mode %o, data mode %x\n",
		  bh, is_metadata, inode->i_mode,
		  test_opt(inode->i_sb, DATA_FLAGS));

	/*
	 * In the no journal case, we should wait for the ongoing buffer
	 * to complete and do a forget.
	 */
	if (!lfoxfs_handle_valid(handle)) {
		if (bh) {
			clear_buffer_dirty(bh);
			wait_on_buffer(bh);
			__bforget(bh);
		}
		return 0;
	}

	/* Never use the revoke function if we are doing full data
	 * journaling: there is no need to, and a V1 superblock won't
	 * support it.  Otherwise, only skip the revoke on un-journaled
	 * data blocks. */

	if (test_opt(inode->i_sb, DATA_FLAGS) == LFOXFS_MOUNT_JOURNAL_DATA ||
	    (!is_metadata && !lfoxfs_should_journal_data(inode))) {
		if (bh) {
			BUFFER_TRACE(bh, "call jbd2_journal_forget");
			err = jbd2_journal_forget(handle, bh);
			if (err)
				lfoxfs_journal_abort_handle(where, line, __func__,
							  bh, handle, err);
			return err;
		}
		return 0;
	}

	/*
	 * data!=journal && (is_metadata || should_journal_data(inode))
	 */
	BUFFER_TRACE(bh, "call jbd2_journal_revoke");
	err = jbd2_journal_revoke(handle, blocknr, bh);
	if (err) {
		lfoxfs_journal_abort_handle(where, line, __func__,
					  bh, handle, err);
		__lfoxfs_error(inode->i_sb, where, line, true, -err, 0,
			     "error %d when attempting revoke", err);
	}
	BUFFER_TRACE(bh, "exit");
	return err;
}

int __lfoxfs_journal_get_create_access(const char *where, unsigned int line,
				handle_t *handle, struct super_block *sb,
				struct buffer_head *bh,
				enum lfoxfs_journal_trigger_type trigger_type)
{
	int err;

	if (!lfoxfs_handle_valid(handle))
		return 0;

	err = jbd2_journal_get_create_access(handle, bh);
	if (err) {
		lfoxfs_journal_abort_handle(where, line, __func__, bh, handle,
					  err);
		return err;
	}
	if (trigger_type == LFOXFS_JTR_NONE ||
	    !lfoxfs_has_feature_metadata_csum(sb))
		return 0;
	BUG_ON(trigger_type >= LFOXFS_JOURNAL_TRIGGER_COUNT);
	jbd2_journal_set_triggers(bh,
		&LFOXFS_SB(sb)->s_journal_triggers[trigger_type].tr_triggers);
	return 0;
}

static void lfoxfs_inode_attach_mmb(struct inode *inode)
{
	struct mapping_metadata_bhs *mmb;

	/*
	 * It's difficult to handle failure when marking buffer dirty without
	 * leaving filesystem corrupted
	 */
	mmb = kmalloc_obj(*mmb, GFP_NOFS | __GFP_NOFAIL | __GFP_ACCOUNT);
	mmb_init(mmb, &inode->i_data);
	/* Someone swapped another mmb before us? */
	if (cmpxchg(&LFOXFS_I(inode)->i_metadata_bhs, NULL, mmb))
		kfree(mmb);
}

int __lfoxfs_handle_dirty_metadata(const char *where, unsigned int line,
				 handle_t *handle, struct inode *inode,
				 struct buffer_head *bh)
{
	int err = 0;

	KUNIT_STATIC_STUB_REDIRECT(__lfoxfs_handle_dirty_metadata, where, line,
				   handle, inode, bh);

	might_sleep();

	set_buffer_meta(bh);
	set_buffer_prio(bh);
	set_buffer_uptodate(bh);
	if (lfoxfs_handle_valid(handle)) {
		err = jbd2_journal_dirty_metadata(handle, bh);
		/* Errors can only happen due to aborted journal or a nasty bug */
		if (!is_handle_aborted(handle) && WARN_ON_ONCE(err)) {
			lfoxfs_journal_abort_handle(where, line, __func__, bh,
						  handle, err);
			if (inode == NULL) {
				pr_err("LFOXFS: jbd2_journal_dirty_metadata "
				       "failed: handle type %u started at "
				       "line %u, credits %u/%u, errcode %d",
				       handle->h_type,
				       handle->h_line_no,
				       handle->h_requested_credits,
				       jbd2_handle_buffer_credits(handle), err);
				return err;
			}
			lfoxfs_error_inode(inode, where, line,
					 bh->b_blocknr,
					 "journal_dirty_metadata failed: "
					 "handle type %u started at line %u, "
					 "credits %u/%u, errcode %d",
					 handle->h_type,
					 handle->h_line_no,
					 handle->h_requested_credits,
					 jbd2_handle_buffer_credits(handle),
					 err);
		}
	} else {
		/*
		 * Fast commit replay runs without a handle, before the
		 * writeback paths are set up.  Don't track the buffer in the
		 * inode's metadata list then: mmb_mark_buffer_dirty() sets
		 * I_METADATA_WRITEBACK, and since the superblock isn't active
		 * yet the iput() ending the replay step writes the inode out
		 * and enters lfoxfs_writepages() before s_writepages_rwsem is
		 * initialized.  Journal recovery flushes the whole block
		 * device once replay is done, so the buffer still gets
		 * written.
		 */
		if (inode && !(LFOXFS_SB(inode->i_sb)->s_mount_state &
			       LFOXFS_FC_REPLAY)) {
			if (!lfoxfs_i_metadata_bhs(inode))
				lfoxfs_inode_attach_mmb(inode);
			mmb_mark_buffer_dirty(bh, lfoxfs_i_metadata_bhs(inode));
		} else {
			mark_buffer_dirty(bh);
		}
		if (inode && inode_needs_sync(inode)) {
			sync_dirty_buffer(bh);
			if (buffer_write_io_error(bh)) {
				lfoxfs_error_inode_err(inode, where, line,
						     bh->b_blocknr, EIO,
					"IO error syncing itable block");
				err = -EIO;
			}
		}
	}
	return err;
}

#if IS_ENABLED(CONFIG_LFOXFS_KUNIT_TESTS)
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_inode_journal_mode);
EXPORT_SYMBOL_FOR_LFOXFS_TEST(__lfoxfs_handle_dirty_metadata);
#endif
