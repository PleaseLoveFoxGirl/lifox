// SPDX-License-Identifier: GPL-2.0
/*
 * linux/fs/lfoxfs/xattr_trusted.c
 * Handler for trusted extended attributes.
 *
 * Copyright (C) 2003 by Andreas Gruenbacher, <a.gruenbacher@computer.org>
 */

#include <linux/string.h>
#include <linux/capability.h>
#include <linux/fs.h>
#include "lfoxfs_jbd2.h"
#include "lfoxfs.h"
#include "xattr.h"

static bool
lfoxfs_xattr_trusted_list(struct dentry *dentry)
{
	return capable(CAP_SYS_ADMIN);
}

static int
lfoxfs_xattr_trusted_get(const struct xattr_handler *handler,
		       struct dentry *unused, struct inode *inode,
		       const char *name, void *buffer, size_t size)
{
	return lfoxfs_xattr_get(inode, LFOXFS_XATTR_INDEX_TRUSTED,
			      name, buffer, size);
}

static int
lfoxfs_xattr_trusted_set(const struct xattr_handler *handler,
		       const struct mnt_idmap *idmap,
		       struct dentry *unused, struct inode *inode,
		       const char *name, const void *value,
		       size_t size, int flags)
{
	return lfoxfs_xattr_set(inode, LFOXFS_XATTR_INDEX_TRUSTED,
			      name, value, size, flags);
}

const struct xattr_handler lfoxfs_xattr_trusted_handler = {
	.prefix	= XATTR_TRUSTED_PREFIX,
	.list	= lfoxfs_xattr_trusted_list,
	.get	= lfoxfs_xattr_trusted_get,
	.set	= lfoxfs_xattr_trusted_set,
};

#if IS_ENABLED(CONFIG_LFOXFS_KUNIT_TESTS)
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_xattr_trusted_handler);
#endif
