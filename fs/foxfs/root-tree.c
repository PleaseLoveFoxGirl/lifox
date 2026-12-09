// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#include <linux/err.h>
#include <linux/uuid.h>
#include "ctree.h"
#include "fs.h"
#include "messages.h"
#include "transaction.h"
#include "disk-io.h"
#include "qgroup.h"
#include "space-info.h"
#include "accessors.h"
#include "root-tree.h"
#include "orphan.h"

/*
 * Read a root item from the tree. In case we detect a root item smaller then
 * sizeof(root_item), we know it's an old version of the root structure and
 * initialize all new fields to zero. The same happens if we detect mismatching
 * generation numbers as then we know the root was once mounted with an older
 * kernel that was not aware of the root item structure change.
 */
static void foxfs_read_root_item(struct extent_buffer *eb, int slot,
				struct foxfs_root_item *item)
{
	u32 len;
	bool need_reset = false;

	len = foxfs_item_size(eb, slot);
	read_extent_buffer(eb, item, foxfs_item_ptr_offset(eb, slot),
			   min_t(u32, len, sizeof(*item)));
	if (len < sizeof(*item))
		need_reset = true;
	if (!need_reset && foxfs_root_generation(item)
		!= foxfs_root_generation_v2(item)) {
		if (foxfs_root_generation_v2(item) != 0) {
			foxfs_warn(eb->fs_info,
					"mismatching generation and generation_v2 found in root item. This root was probably mounted with an older kernel. Resetting all new fields.");
		}
		need_reset = true;
	}
	if (need_reset) {
		/* Clear all members from generation_v2 onwards. */
		memset_startat(item, 0, generation_v2);
		generate_random_guid(item->uuid);
	}
}

/*
 * Lookup the root by the key.
 *
 * root: the root of the root tree
 * search_key: the key to search
 * path: the path we search
 * root_item: the root item of the tree we look for
 * root_key: the root key of the tree we look for
 *
 * If ->offset of 'search_key' is -1ULL, it means we are not sure the offset
 * of the search key, just lookup the root with the highest offset for a
 * given objectid.
 *
 * If we find something return 0, otherwise > 0, < 0 on error.
 */
int foxfs_find_root(struct foxfs_root *root, const struct foxfs_key *search_key,
		    struct foxfs_path *path, struct foxfs_root_item *root_item,
		    struct foxfs_key *root_key)
{
	struct foxfs_key found_key;
	struct extent_buffer *l;
	int ret;
	int slot;

	ret = foxfs_search_slot(NULL, root, search_key, path, 0, 0);
	if (ret < 0)
		return ret;

	if (search_key->offset != -1ULL) {	/* the search key is exact */
		if (ret > 0)
			goto out;
	} else {
		/*
		 * Key with offset -1 found, there would have to exist a root
		 * with such id, but this is out of the valid range.
		 */
		if (unlikely(ret == 0)) {
			ret = -EUCLEAN;
			goto out;
		}
		if (path->slots[0] == 0)
			goto out;
		path->slots[0]--;
		ret = 0;
	}

	l = path->nodes[0];
	slot = path->slots[0];

	foxfs_item_key_to_cpu(l, &found_key, slot);
	if (found_key.objectid != search_key->objectid ||
	    found_key.type != FOXFS_ROOT_ITEM_KEY) {
		ret = 1;
		goto out;
	}

	if (root_item)
		foxfs_read_root_item(l, slot, root_item);
	if (root_key)
		memcpy(root_key, &found_key, sizeof(found_key));
out:
	foxfs_release_path(path);
	return ret;
}

void foxfs_set_root_node(struct foxfs_root_item *item,
			 struct extent_buffer *node)
{
	foxfs_set_root_bytenr(item, node->start);
	foxfs_set_root_level(item, foxfs_header_level(node));
	foxfs_set_root_generation(item, foxfs_header_generation(node));
}

/*
 * copy the data in 'item' into the btree
 */
int foxfs_update_root(struct foxfs_trans_handle *trans, struct foxfs_root
		      *root, struct foxfs_key *key, struct foxfs_root_item
		      *item)
{
	struct foxfs_fs_info *fs_info = root->fs_info;
	FOXFS_PATH_AUTO_FREE(path);
	struct extent_buffer *l;
	int ret;
	int slot;
	unsigned long ptr;
	u32 old_len;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;

	ret = foxfs_search_slot(trans, root, key, path, 0, 1);
	if (ret < 0)
		return ret;

	if (unlikely(ret > 0)) {
		foxfs_crit(fs_info,
			   "unable to find root key " FOXFS_KEY_FMT " in tree %llu",
			   FOXFS_KEY_FMT_VALUE(key), foxfs_root_id(root));
		ret = -EUCLEAN;
		foxfs_abort_transaction(trans, ret);
		return ret;
	}

	l = path->nodes[0];
	slot = path->slots[0];
	ptr = foxfs_item_ptr_offset(l, slot);
	old_len = foxfs_item_size(l, slot);

	/*
	 * If this is the first time we update the root item which originated
	 * from an older kernel, we need to enlarge the item size to make room
	 * for the added fields.
	 */
	if (old_len < sizeof(*item)) {
		foxfs_release_path(path);
		ret = foxfs_search_slot(trans, root, key, path,
				-1, 1);
		if (unlikely(ret < 0)) {
			foxfs_abort_transaction(trans, ret);
			return ret;
		}

		ret = foxfs_del_item(trans, root, path);
		if (unlikely(ret < 0)) {
			foxfs_abort_transaction(trans, ret);
			return ret;
		}
		foxfs_release_path(path);
		ret = foxfs_insert_empty_item(trans, root, path,
				key, sizeof(*item));
		if (unlikely(ret < 0)) {
			foxfs_abort_transaction(trans, ret);
			return ret;
		}
		l = path->nodes[0];
		slot = path->slots[0];
		ptr = foxfs_item_ptr_offset(l, slot);
	}

	/*
	 * Update generation_v2 so at the next mount we know the new root
	 * fields are valid.
	 */
	foxfs_set_root_generation_v2(item, foxfs_root_generation(item));

	write_extent_buffer(l, item, ptr, sizeof(*item));
	return ret;
}

int foxfs_insert_root(struct foxfs_trans_handle *trans, struct foxfs_root *root,
		      const struct foxfs_key *key, struct foxfs_root_item *item)
{
	/*
	 * Make sure generation v1 and v2 match. See update_root for details.
	 */
	foxfs_set_root_generation_v2(item, foxfs_root_generation(item));
	return foxfs_insert_item(trans, root, key, item, sizeof(*item));
}

int foxfs_find_orphan_roots(struct foxfs_fs_info *fs_info)
{
	struct foxfs_root *tree_root = fs_info->tree_root;
	struct extent_buffer *leaf;
	FOXFS_PATH_AUTO_FREE(path);
	struct foxfs_key key;
	struct foxfs_root *root;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;

	key.objectid = FOXFS_ORPHAN_OBJECTID;
	key.type = FOXFS_ORPHAN_ITEM_KEY;
	key.offset = 0;

	while (1) {
		u64 root_objectid;
		int ret;

		ret = foxfs_search_slot(NULL, tree_root, &key, path, 0, 0);
		if (ret < 0)
			return ret;

		leaf = path->nodes[0];
		if (path->slots[0] >= foxfs_header_nritems(leaf)) {
			ret = foxfs_next_leaf(tree_root, path);
			if (ret < 0)
				return ret;
			else if (ret > 0)
				return 0;
			leaf = path->nodes[0];
		}

		foxfs_item_key_to_cpu(leaf, &key, path->slots[0]);
		foxfs_release_path(path);

		if (key.objectid != FOXFS_ORPHAN_OBJECTID ||
		    key.type != FOXFS_ORPHAN_ITEM_KEY)
			return 0;

		root_objectid = key.offset;
		key.offset++;

		root = foxfs_get_fs_root(fs_info, root_objectid, false);
		ret = PTR_ERR_OR_ZERO(root);
		if (ret && ret != -ENOENT) {
			return ret;
		} else if (ret == -ENOENT) {
			struct foxfs_trans_handle *trans;

			trans = foxfs_join_transaction(tree_root);
			if (IS_ERR(trans)) {
				ret = PTR_ERR(trans);
				foxfs_err(fs_info,
			  "failed to join transaction to delete orphan item: %pe",
					  ERR_PTR(ret));
				return ret;
			}
			ret = foxfs_del_orphan_item(trans, tree_root, root_objectid);
			foxfs_end_transaction(trans);
			if (ret) {
				foxfs_err(fs_info,
				  "failed to delete root orphan item: %pe", ERR_PTR(ret));
				return ret;
			}
			continue;
		}

		WARN_ON(!test_bit(FOXFS_ROOT_ORPHAN_ITEM_INSERTED, &root->state));
		if (foxfs_root_refs(&root->root_item) == 0) {
			struct foxfs_key drop_key;

			foxfs_disk_key_to_cpu(&drop_key, &root->root_item.drop_progress);
			/*
			 * If we have a non-zero drop_progress then we know we
			 * made it partly through deleting this snapshot, and
			 * thus we need to make sure we block any balance from
			 * happening until this snapshot is completely dropped.
			 */
			if (drop_key.objectid != 0 || drop_key.type != 0 ||
			    drop_key.offset != 0) {
				set_bit(FOXFS_FS_UNFINISHED_DROPS, &fs_info->flags);
				set_bit(FOXFS_ROOT_UNFINISHED_DROP, &root->state);
			}

			set_bit(FOXFS_ROOT_DEAD_TREE, &root->state);
			foxfs_add_dead_root(root);
		}
		foxfs_put_root(root);
	}

	return 0;
}

/* drop the root item for 'key' from the tree root */
int foxfs_del_root(struct foxfs_trans_handle *trans,
		   const struct foxfs_key *key)
{
	struct foxfs_root *root = trans->fs_info->tree_root;
	FOXFS_PATH_AUTO_FREE(path);
	int ret;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;
	ret = foxfs_search_slot(trans, root, key, path, -1, 1);
	if (ret < 0)
		return ret;
	if (unlikely(ret > 0))
		/* The root must exist but we did not find it by the key. */
		return -EUCLEAN;

	return foxfs_del_item(trans, root, path);
}

int foxfs_del_root_ref(struct foxfs_trans_handle *trans, u64 root_id,
		       u64 ref_id, u64 dirid, u64 *sequence,
		       const struct fscrypt_str *name)
{
	struct foxfs_root *tree_root = trans->fs_info->tree_root;
	FOXFS_PATH_AUTO_FREE(path);
	struct foxfs_root_ref *ref;
	struct extent_buffer *leaf;
	struct foxfs_key key;
	unsigned long ptr;
	int ret;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;

	key.objectid = root_id;
	key.type = FOXFS_ROOT_BACKREF_KEY;
	key.offset = ref_id;
again:
	ret = foxfs_search_slot(trans, tree_root, &key, path, -1, 1);
	if (ret < 0) {
		return ret;
	} else if (ret == 0) {
		leaf = path->nodes[0];
		ref = foxfs_item_ptr(leaf, path->slots[0],
				     struct foxfs_root_ref);
		ptr = (unsigned long)(ref + 1);
		if ((foxfs_root_ref_dirid(leaf, ref) != dirid) ||
		    (foxfs_root_ref_name_len(leaf, ref) != name->len) ||
		    memcmp_extent_buffer(leaf, name->name, ptr, name->len))
			return -ENOENT;

		*sequence = foxfs_root_ref_sequence(leaf, ref);

		ret = foxfs_del_item(trans, tree_root, path);
		if (ret)
			return ret;
	} else {
		return -ENOENT;
	}

	if (key.type == FOXFS_ROOT_BACKREF_KEY) {
		foxfs_release_path(path);
		key.objectid = ref_id;
		key.type = FOXFS_ROOT_REF_KEY;
		key.offset = root_id;
		goto again;
	}

	return ret;
}

/*
 * add a foxfs_root_ref item.  type is either FOXFS_ROOT_REF_KEY
 * or FOXFS_ROOT_BACKREF_KEY.
 *
 * The dirid, sequence, name and name_len refer to the directory entry
 * that is referencing the root.
 *
 * For a forward ref, the root_id is the id of the tree referencing
 * the root and ref_id is the id of the subvol  or snapshot.
 *
 * For a back ref the root_id is the id of the subvol or snapshot and
 * ref_id is the id of the tree referencing it.
 *
 * Will return 0, -ENOMEM, or anything from the CoW path
 */
int foxfs_add_root_ref(struct foxfs_trans_handle *trans, u64 root_id,
		       u64 ref_id, u64 dirid, u64 sequence,
		       const struct fscrypt_str *name)
{
	struct foxfs_root *tree_root = trans->fs_info->tree_root;
	struct foxfs_key key;
	int ret;
	FOXFS_PATH_AUTO_FREE(path);
	struct foxfs_root_ref *ref;
	struct extent_buffer *leaf;
	unsigned long ptr;

	path = foxfs_alloc_path();
	if (!path)
		return -ENOMEM;

	key.objectid = root_id;
	key.type = FOXFS_ROOT_BACKREF_KEY;
	key.offset = ref_id;
again:
	ret = foxfs_insert_empty_item(trans, tree_root, path, &key,
				      sizeof(*ref) + name->len);
	if (unlikely(ret)) {
		foxfs_abort_transaction(trans, ret);
		return ret;
	}

	leaf = path->nodes[0];
	ref = foxfs_item_ptr(leaf, path->slots[0], struct foxfs_root_ref);
	foxfs_set_root_ref_dirid(leaf, ref, dirid);
	foxfs_set_root_ref_sequence(leaf, ref, sequence);
	foxfs_set_root_ref_name_len(leaf, ref, name->len);
	ptr = (unsigned long)(ref + 1);
	write_extent_buffer(leaf, name->name, ptr, name->len);

	if (key.type == FOXFS_ROOT_BACKREF_KEY) {
		foxfs_release_path(path);
		key.objectid = ref_id;
		key.type = FOXFS_ROOT_REF_KEY;
		key.offset = root_id;
		goto again;
	}

	return 0;
}

/*
 * Old foxfs forgets to init root_item->flags and root_item->byte_limit
 * for subvolumes. To work around this problem, we steal a bit from
 * root_item->inode_item->flags, and use it to indicate if those fields
 * have been properly initialized.
 */
void foxfs_check_and_init_root_item(struct foxfs_root_item *root_item)
{
	u64 inode_flags = foxfs_stack_inode_flags(&root_item->inode);

	if (!(inode_flags & FOXFS_INODE_ROOT_ITEM_INIT)) {
		inode_flags |= FOXFS_INODE_ROOT_ITEM_INIT;
		foxfs_set_stack_inode_flags(&root_item->inode, inode_flags);
		foxfs_set_root_flags(root_item, 0);
		foxfs_set_root_limit(root_item, 0);
	}
}

void foxfs_update_root_times(struct foxfs_trans_handle *trans,
			     struct foxfs_root *root)
{
	struct foxfs_root_item *item = &root->root_item;
	struct timespec64 ct;

	ktime_get_real_ts64(&ct);
	spin_lock(&root->root_item_lock);
	foxfs_set_root_ctransid(item, trans->transid);
	foxfs_set_stack_timespec_sec(&item->ctime, ct.tv_sec);
	foxfs_set_stack_timespec_nsec(&item->ctime, ct.tv_nsec);
	spin_unlock(&root->root_item_lock);
}

/*
 * Reserve space for subvolume operation.
 *
 * root: the root of the parent directory
 * rsv: block reservation
 * items: the number of items that we need do reservation
 * use_global_rsv: allow fallback to the global block reservation
 *
 * This function is used to reserve the space for snapshot/subvolume
 * creation and deletion. Those operations are different with the
 * common file/directory operations, they change two fs/file trees
 * and root tree, the number of items that the qgroup reserves is
 * different with the free space reservation. So we can not use
 * the space reservation mechanism in start_transaction().
 */
int foxfs_subvolume_reserve_metadata(struct foxfs_root *root,
				     struct foxfs_block_rsv *rsv, int items,
				     bool use_global_rsv)
{
	u64 qgroup_num_bytes = 0;
	u64 num_bytes;
	int ret;
	struct foxfs_fs_info *fs_info = root->fs_info;
	struct foxfs_block_rsv *global_rsv = &fs_info->global_block_rsv;

	if (foxfs_qgroup_enabled(fs_info)) {
		/* One for parent inode, two for dir entries */
		qgroup_num_bytes = 3 * fs_info->nodesize;
		ret = foxfs_qgroup_reserve_meta_prealloc(root,
							 qgroup_num_bytes, true,
							 false);
		if (ret)
			return ret;
	}

	num_bytes = foxfs_calc_insert_metadata_size(fs_info, items);
	rsv->space_info = foxfs_find_space_info(fs_info,
					    FOXFS_BLOCK_GROUP_METADATA);
	ret = foxfs_block_rsv_add(rsv, num_bytes, FOXFS_RESERVE_FLUSH_ALL);

	if (ret == -ENOSPC && use_global_rsv)
		ret = foxfs_block_rsv_migrate(global_rsv, rsv, num_bytes, true);

	if (ret && qgroup_num_bytes)
		foxfs_qgroup_free_meta_prealloc(root, qgroup_num_bytes);

	if (!ret) {
		spin_lock(&rsv->lock);
		rsv->qgroup_rsv_reserved += qgroup_num_bytes;
		spin_unlock(&rsv->lock);
	}
	return ret;
}
