// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/lfoxfs/symlink.c
 *
 * Only fast symlinks left here - the rest is done by generic code. AV, 1999
 *
 * Copyright (C) 1992, 1993, 1994, 1995
 * Remy Card (card@masi.ibp.fr)
 * Laboratoire MASI - Institut Blaise Pascal
 * Universite Pierre et Marie Curie (Paris VI)
 *
 *  from
 *
 *  linux/fs/minix/symlink.c
 *
 *  Copyright (C) 1991, 1992  Linus Torvalds
 *
 *  lfoxfs symlink handling code
 */

#include <linux/fs.h>
#include <linux/namei.h>
#include "lfoxfs.h"
#include "xattr.h"

static const char *lfoxfs_encrypted_get_link(struct dentry *dentry,
					   struct inode *inode,
					   struct delayed_call *done)
{
	struct buffer_head *bh = NULL;
	const void *caddr;
	unsigned int max_size;
	const char *paddr;

	if (!dentry)
		return ERR_PTR(-ECHILD);

	if (lfoxfs_inode_is_fast_symlink(inode)) {
		caddr = LFOXFS_I(inode)->i_data;
		max_size = sizeof(LFOXFS_I(inode)->i_data);
	} else {
		bh = lfoxfs_bread(NULL, inode, 0, 0);
		if (IS_ERR(bh))
			return ERR_CAST(bh);
		if (!bh) {
			LFOXFS_ERROR_INODE(inode, "bad symlink.");
			return ERR_PTR(-EFSCORRUPTED);
		}
		caddr = bh->b_data;
		max_size = inode->i_sb->s_blocksize;
	}

	paddr = fscrypt_get_symlink(inode, caddr, max_size, done);
	brelse(bh);
	return paddr;
}

static int lfoxfs_encrypted_symlink_getattr(const struct mnt_idmap *idmap,
					  const struct path *path,
					  struct kstat *stat, u32 request_mask,
					  unsigned int query_flags)
{
	lfoxfs_getattr(idmap, path, stat, request_mask, query_flags);

	return fscrypt_symlink_getattr(path, stat);
}

static void lfoxfs_free_link(void *bh)
{
	brelse(bh);
}

static const char *lfoxfs_get_link(struct dentry *dentry, struct inode *inode,
				 struct delayed_call *callback)
{
	struct buffer_head *bh;
	char *inline_link;

	/*
	 * Create a new inlined symlink is not supported, just provide a
	 * method to read the leftovers.
	 */
	if (lfoxfs_has_inline_data(inode)) {
		if (!dentry)
			return ERR_PTR(-ECHILD);

		inline_link = lfoxfs_read_inline_link(inode);
		if (!IS_ERR(inline_link))
			set_delayed_call(callback, kfree_link, inline_link);
		return inline_link;
	}

	if (!dentry) {
		bh = lfoxfs_getblk(NULL, inode, 0, LFOXFS_GET_BLOCKS_CACHED_NOWAIT);
		if (IS_ERR_OR_NULL(bh))
			return ERR_PTR(-ECHILD);
		if (!lfoxfs_buffer_uptodate(bh)) {
			brelse(bh);
			return ERR_PTR(-ECHILD);
		}
	} else {
		bh = lfoxfs_bread(NULL, inode, 0, 0);
		if (IS_ERR(bh))
			return ERR_CAST(bh);
		if (!bh) {
			LFOXFS_ERROR_INODE(inode, "bad symlink.");
			return ERR_PTR(-EFSCORRUPTED);
		}
	}

	set_delayed_call(callback, lfoxfs_free_link, bh);
	nd_terminate_link(bh->b_data, inode->i_size,
			  inode->i_sb->s_blocksize - 1);
	return bh->b_data;
}

const struct inode_operations lfoxfs_encrypted_symlink_inode_operations = {
	.get_link	= lfoxfs_encrypted_get_link,
	.setattr	= lfoxfs_setattr,
	.getattr	= lfoxfs_encrypted_symlink_getattr,
	.listxattr	= lfoxfs_listxattr,
};

const struct inode_operations lfoxfs_symlink_inode_operations = {
	.get_link	= lfoxfs_get_link,
	.setattr	= lfoxfs_setattr,
	.getattr	= lfoxfs_getattr,
	.listxattr	= lfoxfs_listxattr,
};

const struct inode_operations lfoxfs_fast_symlink_inode_operations = {
	.get_link	= simple_get_link,
	.setattr	= lfoxfs_setattr,
	.getattr	= lfoxfs_getattr,
	.listxattr	= lfoxfs_listxattr,
};
