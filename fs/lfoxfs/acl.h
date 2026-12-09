// SPDX-License-Identifier: GPL-2.0
/*
  File: fs/lfoxfs/acl.h

  (C) 2001 Andreas Gruenbacher, <a.gruenbacher@computer.org>
*/

#include <linux/posix_acl_xattr.h>

#define LFOXFS_ACL_VERSION	0x0001

typedef struct {
	__le16		e_tag;
	__le16		e_perm;
	__le32		e_id;
} lfoxfs_acl_entry;

typedef struct {
	__le16		e_tag;
	__le16		e_perm;
} lfoxfs_acl_entry_short;

typedef struct {
	__le32		a_version;
} lfoxfs_acl_header;

static inline size_t lfoxfs_acl_size(int count)
{
	if (count <= 4) {
		return sizeof(lfoxfs_acl_header) +
		       count * sizeof(lfoxfs_acl_entry_short);
	} else {
		return sizeof(lfoxfs_acl_header) +
		       4 * sizeof(lfoxfs_acl_entry_short) +
		       (count - 4) * sizeof(lfoxfs_acl_entry);
	}
}

static inline int lfoxfs_acl_count(size_t size)
{
	ssize_t s;
	size -= sizeof(lfoxfs_acl_header);
	s = size - 4 * sizeof(lfoxfs_acl_entry_short);
	if (s < 0) {
		if (size % sizeof(lfoxfs_acl_entry_short))
			return -1;
		return size / sizeof(lfoxfs_acl_entry_short);
	} else {
		if (s % sizeof(lfoxfs_acl_entry))
			return -1;
		return s / sizeof(lfoxfs_acl_entry) + 4;
	}
}

#ifdef CONFIG_LFOXFS_FS_POSIX_ACL

/* acl.c */
struct posix_acl *lfoxfs_get_acl(struct inode *inode, int type, bool rcu);
int lfoxfs_set_acl(const struct mnt_idmap *idmap, struct dentry *dentry,
		 struct posix_acl *acl, int type);
extern int lfoxfs_init_acl(handle_t *, struct inode *, struct inode *);

#else  /* CONFIG_LFOXFS_FS_POSIX_ACL */
#include <linux/sched.h>
#define lfoxfs_get_acl NULL
#define lfoxfs_set_acl NULL

static inline int
lfoxfs_init_acl(handle_t *handle, struct inode *inode, struct inode *dir)
{
	return 0;
}
#endif  /* CONFIG_LFOXFS_FS_POSIX_ACL */
