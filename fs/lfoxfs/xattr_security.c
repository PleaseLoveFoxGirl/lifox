// SPDX-License-Identifier: GPL-2.0
/*
 * linux/fs/lfoxfs/xattr_security.c
 * Handler for storing security labels as extended attributes.
 */

#include <kunit/static_stub.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/security.h>
#include <linux/slab.h>
#include "lfoxfs_jbd2.h"
#include "lfoxfs.h"
#include "xattr.h"

static int
lfoxfs_xattr_security_get(const struct xattr_handler *handler,
			struct dentry *unused, struct inode *inode,
			const char *name, void *buffer, size_t size)
{
	return lfoxfs_xattr_get(inode, LFOXFS_XATTR_INDEX_SECURITY,
			      name, buffer, size);
}

static int
lfoxfs_xattr_security_set(const struct xattr_handler *handler,
			const struct mnt_idmap *idmap,
			struct dentry *unused, struct inode *inode,
			const char *name, const void *value,
			size_t size, int flags)
{
	return lfoxfs_xattr_set(inode, LFOXFS_XATTR_INDEX_SECURITY,
			      name, value, size, flags);
}

static int
lfoxfs_initxattrs(struct inode *inode, const struct xattr *xattr_array,
		void *fs_info)
{
	const struct xattr *xattr;
	handle_t *handle = fs_info;
	int err = 0;

	for (xattr = xattr_array; xattr->name != NULL; xattr++) {
		err = lfoxfs_xattr_set_handle(handle, inode,
					    LFOXFS_XATTR_INDEX_SECURITY,
					    xattr->name, xattr->value,
					    xattr->value_len, XATTR_CREATE);
		if (err < 0)
			break;
	}
	return err;
}

int
lfoxfs_init_security(handle_t *handle, struct inode *inode, struct inode *dir,
		   const struct qstr *qstr)
{
	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_init_security,
				   handle, inode, dir, qstr);
	return security_inode_init_security(inode, dir, qstr,
					    &lfoxfs_initxattrs, handle);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_init_security);

const struct xattr_handler lfoxfs_xattr_security_handler = {
	.prefix	= XATTR_SECURITY_PREFIX,
	.get	= lfoxfs_xattr_security_get,
	.set	= lfoxfs_xattr_security_set,
};
