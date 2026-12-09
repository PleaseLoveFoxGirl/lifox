/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_ACL_H
#define FOXFS_ACL_H

#include <linux/types.h>

struct posix_acl;
struct inode;
struct foxfs_trans_handle;

#ifdef CONFIG_FOXFS_FS_POSIX_ACL

struct mnt_idmap;
struct dentry;

struct posix_acl *foxfs_get_acl(struct inode *inode, int type, bool rcu);
int foxfs_set_acl(const struct mnt_idmap *idmap, struct dentry *dentry,
		  struct posix_acl *acl, int type);
int __foxfs_set_acl(struct foxfs_trans_handle *trans, struct inode *inode,
		    struct posix_acl *acl, int type);

#else

#include <linux/errno.h>

struct foxfs_trans_handle;

#define foxfs_get_acl NULL
#define foxfs_set_acl NULL
static inline int __foxfs_set_acl(struct foxfs_trans_handle *trans,
				  struct inode *inode, struct posix_acl *acl,
				  int type)
{
	return -EOPNOTSUPP;
}

#endif

#endif
