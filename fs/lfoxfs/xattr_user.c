// SPDX-License-Identifier: GPL-2.0
/*
 * linux/fs/lfoxfs/xattr_user.c
 * Handler for extended user attributes.
 *
 * Copyright (C) 2001 by Andreas Gruenbacher, <a.gruenbacher@computer.org>
 */

#include <linux/string.h>
#include <linux/fs.h>
#include "lfoxfs_jbd2.h"
#include "lfoxfs.h"
#include "xattr.h"

static bool
lfoxfs_xattr_user_list(struct dentry *dentry)
{
	return test_opt(dentry->d_sb, XATTR_USER);
}

static int
lfoxfs_xattr_user_get(const struct xattr_handler *handler,
		    struct dentry *unused, struct inode *inode,
		    const char *name, void *buffer, size_t size)
{
	if (!test_opt(inode->i_sb, XATTR_USER))
		return -EOPNOTSUPP;
	return lfoxfs_xattr_get(inode, LFOXFS_XATTR_INDEX_USER,
			      name, buffer, size);
}

static int
lfoxfs_xattr_user_set(const struct xattr_handler *handler,
		    const struct mnt_idmap *idmap,
		    struct dentry *unused, struct inode *inode,
		    const char *name, const void *value,
		    size_t size, int flags)
{
	if (!test_opt(inode->i_sb, XATTR_USER))
		return -EOPNOTSUPP;
	return lfoxfs_xattr_set(inode, LFOXFS_XATTR_INDEX_USER,
			      name, value, size, flags);
}

const struct xattr_handler lfoxfs_xattr_user_handler = {
	.prefix	= XATTR_USER_PREFIX,
	.list	= lfoxfs_xattr_user_list,
	.get	= lfoxfs_xattr_user_get,
	.set	= lfoxfs_xattr_user_set,
};

#if IS_ENABLED(CONFIG_LFOXFS_KUNIT_TESTS)
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_xattr_user_handler);
#endif
