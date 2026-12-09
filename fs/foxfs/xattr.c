// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2007 Red Hat.  All rights reserved.
 */

#include <linux/init.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/rwsem.h>
#include <linux/xattr.h>
#include <linux/security.h>
#include <linux/posix_acl_xattr.h>
#include <linux/iversion.h>
#include <linux/sched/mm.h>
#include "ctree.h"
#include "fs.h"
#include "messages.h"
#include "foxfs_inode.h"
#include "transaction.h"
#include "xattr.h"
#include "disk-io.h"
#include "props.h"
#include "locking.h"
#include "accessors.h"
#include "dir-item.h"

int foxfs_getxattr(const struct inode *inode, const char *name,
				void *buffer, size_t size)
{
	struct foxfs_dir_item *di;
	struct foxfs_root *root = FOXFS_I(inode)->root;
	FOXFS_PATH_AUTO_FREE(path);
	struct extent_buffer *leaf;
	unsigned long data_ptr;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;

	/* lookup the xattr by name */
	di = foxfs_lookup_xattr(NULL, root, path, foxfs_ino(FOXFS_I(inode)),
			name, strlen(name), 0);
	if (!di)
		return -ENODATA;
	if (IS_ERR(di))
		return PTR_ERR(di);

	leaf = path->nodes[0];
	/* if size is 0, that means we want the size of the attr */
	if (!size)
		return foxfs_dir_data_len(leaf, di);

	/* now get the data out of our dir_item */
	if (foxfs_dir_data_len(leaf, di) > size)
		return -ERANGE;

	/*
	 * The way things are packed into the leaf is like this
	 * |struct foxfs_dir_item|name|data|
	 * where name is the xattr name, so security.foo, and data is the
	 * content of the xattr.  data_ptr points to the location in memory
	 * where the data starts in the in memory leaf
	 */
	data_ptr = (unsigned long)((char *)(di + 1) +
				   foxfs_dir_name_len(leaf, di));
	read_extent_buffer(leaf, buffer, data_ptr,
			   foxfs_dir_data_len(leaf, di));
	return foxfs_dir_data_len(leaf, di);
}

int foxfs_setxattr(struct foxfs_trans_handle *trans, struct inode *inode,
		   const char *name, const void *value, size_t size, int flags)
{
	struct foxfs_dir_item *di = NULL;
	struct foxfs_root *root = FOXFS_I(inode)->root;
	FOXFS_PATH_AUTO_FREE(path);
	size_t name_len = strlen(name);
	int ret = 0;

	ASSERT(trans);

	if (name_len + size > FOXFS_MAX_XATTR_SIZE(root->fs_info))
		return -ENOSPC;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;
	path->skip_release_on_error = true;

	if (!value) {
		di = foxfs_lookup_xattr(trans, root, path,
				foxfs_ino(FOXFS_I(inode)), name, name_len, -1);
		if (!di && (flags & XATTR_REPLACE))
			ret = -ENODATA;
		else if (IS_ERR(di))
			ret = PTR_ERR(di);
		else if (di)
			ret = foxfs_delete_one_dir_name(trans, root, path, di);
		goto out;
	}

	/*
	 * For a replace we can't just do the insert blindly.
	 * Do a lookup first (read-only foxfs_search_slot), and return if xattr
	 * doesn't exist. If it exists, fall down below to the insert/replace
	 * path - we can't race with a concurrent xattr delete, because the VFS
	 * locks the inode's i_mutex before calling setxattr or removexattr.
	 */
	if (flags & XATTR_REPLACE) {
		foxfs_assert_inode_locked(FOXFS_I(inode));
		di = foxfs_lookup_xattr(NULL, root, path,
				foxfs_ino(FOXFS_I(inode)), name, name_len, 0);
		if (!di)
			ret = -ENODATA;
		else if (IS_ERR(di))
			ret = PTR_ERR(di);
		if (ret)
			goto out;
		foxfs_release_path(path);
		di = NULL;
	}

	ret = foxfs_insert_xattr_item(trans, root, path, foxfs_ino(FOXFS_I(inode)),
				      name, name_len, value, size);
	if (ret == -EOVERFLOW) {
		/*
		 * We have an existing item in a leaf, split_leaf couldn't
		 * expand it. That item might have or not a dir_item that
		 * matches our target xattr, so lets check.
		 */
		ret = 0;
		foxfs_assert_tree_write_locked(path->nodes[0]);
		di = foxfs_match_dir_item_name(path, name, name_len);
		if (!di && !(flags & XATTR_REPLACE)) {
			ret = -ENOSPC;
			goto out;
		}
	} else if (ret == -EEXIST) {
		ret = 0;
		di = foxfs_match_dir_item_name(path, name, name_len);
		ASSERT(di); /* logic error */
	} else if (ret) {
		goto out;
	}

	if (di && (flags & XATTR_CREATE)) {
		ret = -EEXIST;
		goto out;
	}

	if (di) {
		/*
		 * We're doing a replace, and it must be atomic, that is, at
		 * any point in time we have either the old or the new xattr
		 * value in the tree. We don't want readers (getxattr and
		 * listxattrs) to miss a value, this is specially important
		 * for ACLs.
		 */
		const int slot = path->slots[0];
		struct extent_buffer *leaf = path->nodes[0];
		const u16 old_data_len = foxfs_dir_data_len(leaf, di);
		const u32 item_size = foxfs_item_size(leaf, slot);
		const u32 data_size = sizeof(*di) + name_len + size;
		unsigned long name_ptr;
		unsigned long data_ptr;
		char *ptr;

		if (size > old_data_len) {
			if (foxfs_leaf_free_space(leaf) <
			    (size - old_data_len)) {
				ret = -ENOSPC;
				goto out;
			}
		}

		if (old_data_len + name_len + sizeof(*di) == item_size) {
			/* No other xattrs packed in the same leaf item. */
			if (size > old_data_len)
				foxfs_extend_item(trans, path, size - old_data_len);
			else if (size < old_data_len)
				foxfs_truncate_item(trans, path, data_size, 1);
		} else {
			/* There are other xattrs packed in the same item. */
			ret = foxfs_delete_one_dir_name(trans, root, path, di);
			if (ret)
				goto out;
			foxfs_extend_item(trans, path, data_size);
		}

		ptr = foxfs_item_ptr(leaf, slot, char);
		ptr += foxfs_item_size(leaf, slot) - data_size;
		di = (struct foxfs_dir_item *)ptr;
		memzero_extent_buffer(leaf, (unsigned long)ptr +
				      offsetof(struct foxfs_dir_item, location),
				      sizeof(struct foxfs_disk_key));
		foxfs_set_dir_flags(leaf, di, FOXFS_FT_XATTR);
		foxfs_set_dir_transid(leaf, di, trans->transid);
		foxfs_set_dir_name_len(leaf, di, name_len);
		foxfs_set_dir_data_len(leaf, di, size);
		name_ptr = (unsigned long)(di + 1);
		data_ptr = ((unsigned long)(di + 1)) + name_len;
		write_extent_buffer(leaf, name, name_ptr, name_len);
		write_extent_buffer(leaf, value, data_ptr, size);
	} else {
		/*
		 * Insert, and we had space for the xattr, so path->slots[0] is
		 * where our xattr dir_item is and foxfs_insert_xattr_item()
		 * filled it.
		 */
	}
out:
	if (!ret) {
		set_bit(FOXFS_INODE_COPY_EVERYTHING,
			&FOXFS_I(inode)->runtime_flags);
		clear_bit(FOXFS_INODE_NO_XATTRS, &FOXFS_I(inode)->runtime_flags);
	}
	return ret;
}

/*
 * @value: "" makes the attribute to empty, NULL removes it
 */
int foxfs_setxattr_trans(struct inode *inode, const char *name,
			 const void *value, size_t size, int flags)
{
	struct foxfs_root *root = FOXFS_I(inode)->root;
	struct foxfs_trans_handle *trans;
	const bool start_trans = (current->journal_info == NULL);
	int ret;

	if (start_trans) {
		/*
		 * 1 unit for inserting/updating/deleting the xattr
		 * 1 unit for the inode item update
		 */
		trans = foxfs_start_transaction(root, 2);
		if (IS_ERR(trans))
			return PTR_ERR(trans);
	} else {
		/*
		 * This can happen when smack is enabled and a directory is being
		 * created. It happens through d_instantiate_new(), which calls
		 * smack_d_instantiate(), which in turn calls __vfs_setxattr() to
		 * set the transmute xattr (XATTR_NAME_SMACKTRANSMUTE) on the
		 * inode. We have already reserved space for the xattr and inode
		 * update at foxfs_mkdir(), so just use the transaction handle.
		 * We don't join or start a transaction, as that will reset the
		 * block_rsv of the handle and trigger a warning for the start
		 * case.
		 */
		ASSERT(strncmp(name, XATTR_SECURITY_PREFIX,
			       XATTR_SECURITY_PREFIX_LEN) == 0);
		trans = current->journal_info;
	}

	ret = foxfs_setxattr(trans, inode, name, value, size, flags);
	if (ret)
		goto out;

	inode_inc_iversion(inode);
	inode_set_ctime_current(inode);
	ret = foxfs_update_inode(trans, FOXFS_I(inode));
	if (ret)
		foxfs_abort_transaction(trans, ret);
out:
	if (start_trans)
		foxfs_end_transaction(trans);
	return ret;
}

ssize_t foxfs_listxattr(struct dentry *dentry, char *buffer, size_t size)
{
	struct foxfs_key found_key;
	struct foxfs_key key;
	struct inode *inode = d_inode(dentry);
	struct foxfs_root *root = FOXFS_I(inode)->root;
	FOXFS_PATH_AUTO_FREE(path);
	int iter_ret = 0;
	int ret = 0;
	size_t total_size = 0, size_left = size;

	/*
	 * ok we want all objects associated with this id.
	 * NOTE: we set key.offset = 0; because we want to start with the
	 * first xattr that we find and walk forward
	 */
	key.objectid = foxfs_ino(FOXFS_I(inode));
	key.type = FOXFS_XATTR_ITEM_KEY;
	key.offset = 0;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;
	path->reada = READA_FORWARD;

	/* search for our xattrs */
	foxfs_for_each_slot(root, &key, &found_key, path, iter_ret) {
		struct extent_buffer *leaf;
		int slot;
		struct foxfs_dir_item *di;
		u32 item_size;
		u32 cur;

		leaf = path->nodes[0];
		slot = path->slots[0];

		/* check to make sure this item is what we want */
		if (found_key.objectid != key.objectid)
			break;
		if (found_key.type > FOXFS_XATTR_ITEM_KEY)
			break;
		if (found_key.type < FOXFS_XATTR_ITEM_KEY)
			continue;

		di = foxfs_item_ptr(leaf, slot, struct foxfs_dir_item);
		item_size = foxfs_item_size(leaf, slot);
		cur = 0;
		while (cur < item_size) {
			u16 name_len = foxfs_dir_name_len(leaf, di);
			u16 data_len = foxfs_dir_data_len(leaf, di);
			u32 this_len = sizeof(*di) + name_len + data_len;
			unsigned long name_ptr = (unsigned long)(di + 1);

			total_size += name_len + 1;
			/*
			 * We are just looking for how big our buffer needs to
			 * be.
			 */
			if (!size)
				goto next;

			if (!buffer || (name_len + 1) > size_left)
				return -ERANGE;

			read_extent_buffer(leaf, buffer, name_ptr, name_len);
			buffer[name_len] = '\0';

			size_left -= name_len + 1;
			buffer += name_len + 1;
next:
			cur += this_len;
			di = (struct foxfs_dir_item *)((char *)di + this_len);
		}
	}

	if (iter_ret < 0)
		ret = iter_ret;
	else
		ret = total_size;

	return ret;
}

static int foxfs_xattr_handler_get(const struct xattr_handler *handler,
				   struct dentry *unused, struct inode *inode,
				   const char *name, void *buffer, size_t size)
{
	name = xattr_full_name(handler, name);
	return foxfs_getxattr(inode, name, buffer, size);
}

static int foxfs_xattr_handler_set(const struct xattr_handler *handler,
				   const struct mnt_idmap *idmap,
				   struct dentry *unused, struct inode *inode,
				   const char *name, const void *buffer,
				   size_t size, int flags)
{
	if (foxfs_root_readonly(FOXFS_I(inode)->root))
		return -EROFS;

	name = xattr_full_name(handler, name);
	return foxfs_setxattr_trans(inode, name, buffer, size, flags);
}

static int foxfs_xattr_handler_get_security(const struct xattr_handler *handler,
					    struct dentry *unused,
					    struct inode *inode,
					    const char *name, void *buffer,
					    size_t size)
{
	int ret;
	bool is_cap = false;

	name = xattr_full_name(handler, name);

	/*
	 * security.capability doesn't cache the results, so calls into us
	 * constantly to see if there's a capability xattr.  Cache the result
	 * here in order to avoid wasting time doing lookups for xattrs we know
	 * don't exist.
	 */
	if (strcmp(name, XATTR_NAME_CAPS) == 0) {
		is_cap = true;
		if (test_bit(FOXFS_INODE_NO_CAP_XATTR, &FOXFS_I(inode)->runtime_flags))
			return -ENODATA;
	}

	ret = foxfs_getxattr(inode, name, buffer, size);
	if (ret == -ENODATA && is_cap)
		set_bit(FOXFS_INODE_NO_CAP_XATTR, &FOXFS_I(inode)->runtime_flags);
	return ret;
}

static int foxfs_xattr_handler_set_security(const struct xattr_handler *handler,
					    const struct mnt_idmap *idmap,
					    struct dentry *unused,
					    struct inode *inode,
					    const char *name,
					    const void *buffer,
					    size_t size, int flags)
{
	if (foxfs_root_readonly(FOXFS_I(inode)->root))
		return -EROFS;

	name = xattr_full_name(handler, name);
	if (strcmp(name, XATTR_NAME_CAPS) == 0)
		clear_bit(FOXFS_INODE_NO_CAP_XATTR, &FOXFS_I(inode)->runtime_flags);

	return foxfs_setxattr_trans(inode, name, buffer, size, flags);
}

static int foxfs_xattr_handler_set_prop(const struct xattr_handler *handler,
					const struct mnt_idmap *idmap,
					struct dentry *unused, struct inode *inode,
					const char *name, const void *value,
					size_t size, int flags)
{
	int ret;
	struct foxfs_trans_handle *trans;
	struct foxfs_root *root = FOXFS_I(inode)->root;

	name = xattr_full_name(handler, name);
	ret = foxfs_validate_prop(FOXFS_I(inode), name, value, size);
	if (ret)
		return ret;

	if (foxfs_ignore_prop(FOXFS_I(inode), name))
		return 0;

	trans = foxfs_start_transaction(root, 2);
	if (IS_ERR(trans))
		return PTR_ERR(trans);

	ret = foxfs_set_prop(trans, FOXFS_I(inode), name, value, size, flags);
	if (!ret) {
		inode_inc_iversion(inode);
		inode_set_ctime_current(inode);
		ret = foxfs_update_inode(trans, FOXFS_I(inode));
		if (ret)
			foxfs_abort_transaction(trans, ret);
	}

	foxfs_end_transaction(trans);

	return ret;
}

static const struct xattr_handler foxfs_security_xattr_handler = {
	.prefix = XATTR_SECURITY_PREFIX,
	.get = foxfs_xattr_handler_get_security,
	.set = foxfs_xattr_handler_set_security,
};

static const struct xattr_handler foxfs_trusted_xattr_handler = {
	.prefix = XATTR_TRUSTED_PREFIX,
	.get = foxfs_xattr_handler_get,
	.set = foxfs_xattr_handler_set,
};

static const struct xattr_handler foxfs_user_xattr_handler = {
	.prefix = XATTR_USER_PREFIX,
	.get = foxfs_xattr_handler_get,
	.set = foxfs_xattr_handler_set,
};

static const struct xattr_handler foxfs_foxfs_xattr_handler = {
	.prefix = XATTR_FOXFS_PREFIX,
	.get = foxfs_xattr_handler_get,
	.set = foxfs_xattr_handler_set_prop,
};

const struct xattr_handler * const foxfs_xattr_handlers[] = {
	&foxfs_security_xattr_handler,
	&foxfs_trusted_xattr_handler,
	&foxfs_user_xattr_handler,
	&foxfs_foxfs_xattr_handler,
	NULL,
};

static int foxfs_initxattrs(struct inode *inode,
			    const struct xattr *xattr_array, void *fs_private)
{
	struct foxfs_trans_handle *trans = fs_private;
	const struct xattr *xattr;
	unsigned int nofs_flag;
	char *name;
	int ret = 0;

	/*
	 * We're holding a transaction handle, so use a NOFS memory allocation
	 * context to avoid deadlock if reclaim happens.
	 */
	nofs_flag = memalloc_nofs_save();
	for (xattr = xattr_array; xattr->name != NULL; xattr++) {
		const size_t name_len = XATTR_SECURITY_PREFIX_LEN +
					strlen(xattr->name) + 1;

		name = kmalloc(name_len, GFP_KERNEL);
		if (!name) {
			ret = -ENOMEM;
			break;
		}
		scnprintf(name, name_len, "%s%s", XATTR_SECURITY_PREFIX, xattr->name);

		if (strcmp(name, XATTR_NAME_CAPS) == 0)
			clear_bit(FOXFS_INODE_NO_CAP_XATTR, &FOXFS_I(inode)->runtime_flags);

		ret = foxfs_setxattr(trans, inode, name, xattr->value,
				     xattr->value_len, 0);
		kfree(name);
		if (ret < 0)
			break;
	}
	memalloc_nofs_restore(nofs_flag);
	return ret;
}

int foxfs_xattr_security_init(struct foxfs_trans_handle *trans,
			      struct inode *inode, struct inode *dir,
			      const struct qstr *qstr)
{
	return security_inode_init_security(inode, dir, qstr,
					    &foxfs_initxattrs, trans);
}
