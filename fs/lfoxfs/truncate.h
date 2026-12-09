// SPDX-License-Identifier: GPL-2.0
/*
 * linux/fs/lfoxfs/truncate.h
 *
 * Common inline functions needed for truncate support
 */

/*
 * Truncate blocks that were not used by write. We have to truncate the
 * pagecache as well so that corresponding buffers get properly unmapped.
 */
static inline void lfoxfs_truncate_failed_write(struct inode *inode)
{
	struct address_space *mapping = inode->i_mapping;

	/*
	 * We don't need to call lfoxfs_break_layouts() because the blocks we
	 * are truncating were never visible to userspace.
	 */
	filemap_invalidate_lock(mapping);
	truncate_inode_pages(mapping, inode->i_size);
	lfoxfs_truncate(inode);
	filemap_invalidate_unlock(mapping);
}

/*
 * Work out how many blocks we need to proceed with the next chunk of a
 * truncate transaction.
 */
static inline unsigned long lfoxfs_blocks_for_truncate(struct inode *inode)
{
	lfoxfs_lblk_t needed;

	needed = inode->i_blocks >> (inode->i_sb->s_blocksize_bits - 9);

	/* Give ourselves just enough room to cope with inodes in which
	 * i_blocks is corrupt: we've seen disk corruptions in the past
	 * which resulted in random data in an inode which looked enough
	 * like a regular file for lfoxfs to try to delete it.  Things
	 * will go a bit crazy if that happens, but at least we should
	 * try not to panic the whole kernel. */
	if (needed < 2)
		needed = 2;

	/* But we need to bound the transaction so we don't overflow the
	 * journal. */
	if (needed > LFOXFS_MAX_TRANS_DATA)
		needed = LFOXFS_MAX_TRANS_DATA;

	return LFOXFS_DATA_TRANS_BLOCKS(inode->i_sb) + needed;
}
