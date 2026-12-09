/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2007 Red Hat.  All rights reserved.
 */

#ifndef FOXFS_XATTR_H
#define FOXFS_XATTR_H

#include <linux/types.h>

struct dentry;
struct inode;
struct qstr;
struct xattr_handler;
struct foxfs_trans_handle;

extern const struct xattr_handler * const foxfs_xattr_handlers[];

int foxfs_getxattr(const struct inode *inode, const char *name,
		void *buffer, size_t size);
int foxfs_setxattr(struct foxfs_trans_handle *trans, struct inode *inode,
		   const char *name, const void *value, size_t size, int flags);
int foxfs_setxattr_trans(struct inode *inode, const char *name,
			 const void *value, size_t size, int flags);
ssize_t foxfs_listxattr(struct dentry *dentry, char *buffer, size_t size);

int foxfs_xattr_security_init(struct foxfs_trans_handle *trans,
				     struct inode *inode, struct inode *dir,
				     const struct qstr *qstr);

#endif
