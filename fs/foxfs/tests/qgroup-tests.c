// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2013 Facebook.  All rights reserved.
 */

#include <linux/types.h>
#include "foxfs-tests.h"
#include "../ctree.h"
#include "../transaction.h"
#include "../disk-io.h"
#include "../qgroup.h"
#include "../backref.h"
#include "../fs.h"
#include "../accessors.h"

static int insert_normal_tree_ref(struct foxfs_root *root, u64 bytenr,
				  u64 num_bytes, u64 parent, u64 root_objectid)
{
	struct foxfs_trans_handle trans;
	struct foxfs_extent_item *item;
	struct foxfs_extent_inline_ref *iref;
	struct foxfs_tree_block_info *block_info;
	FOXFS_PATH_AUTO_FREE(path);
	struct extent_buffer *leaf;
	struct foxfs_key ins;
	u32 size = sizeof(*item) + sizeof(*iref) + sizeof(*block_info);
	int ret;

	foxfs_init_dummy_trans(&trans, NULL);

	ins.objectid = bytenr;
	ins.type = FOXFS_EXTENT_ITEM_KEY;
	ins.offset = num_bytes;

	path = foxfs_alloc_path();
	if (!path) {
		test_std_err(TEST_ALLOC_ROOT);
		return -ENOMEM;
	}

	ret = foxfs_insert_empty_item(&trans, root, path, &ins, size);
	if (ret) {
		test_err("couldn't insert ref %d", ret);
		return ret;
	}

	leaf = path->nodes[0];
	item = foxfs_item_ptr(leaf, path->slots[0], struct foxfs_extent_item);
	foxfs_set_extent_refs(leaf, item, 1);
	foxfs_set_extent_generation(leaf, item, 1);
	foxfs_set_extent_flags(leaf, item, FOXFS_EXTENT_FLAG_TREE_BLOCK);
	block_info = (struct foxfs_tree_block_info *)(item + 1);
	foxfs_set_tree_block_level(leaf, block_info, 0);
	iref = (struct foxfs_extent_inline_ref *)(block_info + 1);
	if (parent > 0) {
		foxfs_set_extent_inline_ref_type(leaf, iref,
						 FOXFS_SHARED_BLOCK_REF_KEY);
		foxfs_set_extent_inline_ref_offset(leaf, iref, parent);
	} else {
		foxfs_set_extent_inline_ref_type(leaf, iref, FOXFS_TREE_BLOCK_REF_KEY);
		foxfs_set_extent_inline_ref_offset(leaf, iref, root_objectid);
	}
	return 0;
}

static int add_tree_ref(struct foxfs_root *root, u64 bytenr, u64 num_bytes,
			u64 parent, u64 root_objectid)
{
	struct foxfs_trans_handle trans;
	struct foxfs_extent_item *item;
	FOXFS_PATH_AUTO_FREE(path);
	struct foxfs_key key;
	u64 refs;
	int ret;

	foxfs_init_dummy_trans(&trans, NULL);

	key.objectid = bytenr;
	key.type = FOXFS_EXTENT_ITEM_KEY;
	key.offset = num_bytes;

	path = foxfs_alloc_path();
	if (!path) {
		test_std_err(TEST_ALLOC_ROOT);
		return -ENOMEM;
	}

	ret = foxfs_search_slot(&trans, root, &key, path, 0, 1);
	if (ret) {
		test_err("couldn't find extent ref");
		return ret;
	}

	item = foxfs_item_ptr(path->nodes[0], path->slots[0],
			      struct foxfs_extent_item);
	refs = foxfs_extent_refs(path->nodes[0], item);
	foxfs_set_extent_refs(path->nodes[0], item, refs + 1);
	foxfs_release_path(path);

	key.objectid = bytenr;
	if (parent) {
		key.type = FOXFS_SHARED_BLOCK_REF_KEY;
		key.offset = parent;
	} else {
		key.type = FOXFS_TREE_BLOCK_REF_KEY;
		key.offset = root_objectid;
	}

	ret = foxfs_insert_empty_item(&trans, root, path, &key, 0);
	if (ret)
		test_err("failed to insert backref");
	return ret;
}

static int remove_extent_item(struct foxfs_root *root, u64 bytenr,
			      u64 num_bytes)
{
	struct foxfs_trans_handle trans;
	struct foxfs_key key;
	FOXFS_PATH_AUTO_FREE(path);
	int ret;

	foxfs_init_dummy_trans(&trans, NULL);

	key.objectid = bytenr;
	key.type = FOXFS_EXTENT_ITEM_KEY;
	key.offset = num_bytes;

	path = foxfs_alloc_path();
	if (!path) {
		test_std_err(TEST_ALLOC_ROOT);
		return -ENOMEM;
	}

	ret = foxfs_search_slot(&trans, root, &key, path, -1, 1);
	if (ret) {
		test_err("didn't find our key %d", ret);
		return ret;
	}
	foxfs_del_item(&trans, root, path);
	return 0;
}

static int remove_extent_ref(struct foxfs_root *root, u64 bytenr,
			     u64 num_bytes, u64 parent, u64 root_objectid)
{
	struct foxfs_trans_handle trans;
	struct foxfs_extent_item *item;
	FOXFS_PATH_AUTO_FREE(path);
	struct foxfs_key key;
	u64 refs;
	int ret;

	foxfs_init_dummy_trans(&trans, NULL);

	key.objectid = bytenr;
	key.type = FOXFS_EXTENT_ITEM_KEY;
	key.offset = num_bytes;

	path = foxfs_alloc_path();
	if (!path) {
		test_std_err(TEST_ALLOC_ROOT);
		return -ENOMEM;
	}

	ret = foxfs_search_slot(&trans, root, &key, path, 0, 1);
	if (ret) {
		test_err("couldn't find extent ref");
		return ret;
	}

	item = foxfs_item_ptr(path->nodes[0], path->slots[0],
			      struct foxfs_extent_item);
	refs = foxfs_extent_refs(path->nodes[0], item);
	foxfs_set_extent_refs(path->nodes[0], item, refs - 1);
	foxfs_release_path(path);

	key.objectid = bytenr;
	if (parent) {
		key.type = FOXFS_SHARED_BLOCK_REF_KEY;
		key.offset = parent;
	} else {
		key.type = FOXFS_TREE_BLOCK_REF_KEY;
		key.offset = root_objectid;
	}

	ret = foxfs_search_slot(&trans, root, &key, path, -1, 1);
	if (ret) {
		test_err("couldn't find backref %d", ret);
		return ret;
	}
	foxfs_del_item(&trans, root, path);
	return ret;
}

static int test_no_shared_qgroup(struct foxfs_root *root,
		u32 sectorsize, u32 nodesize)
{
	struct foxfs_backref_walk_ctx ctx = { 0 };
	struct foxfs_trans_handle trans;
	struct foxfs_fs_info *fs_info = root->fs_info;
	struct ulist *old_roots = NULL;
	struct ulist *new_roots = NULL;
	int ret;

	foxfs_init_dummy_trans(&trans, fs_info);

	test_msg("running qgroup add/remove tests");
	ret = foxfs_create_qgroup(&trans, FOXFS_FS_TREE_OBJECTID);
	if (ret) {
		test_err("couldn't create a qgroup %d", ret);
		return ret;
	}

	ctx.bytenr = nodesize;
	ctx.trans = &trans;
	ctx.fs_info = fs_info;

	/*
	 * Since the test trans doesn't have the complicated delayed refs,
	 * we can only call foxfs_qgroup_account_extent() directly to test
	 * quota.
	 */
	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	old_roots = ctx.roots;
	ctx.roots = NULL;

	ret = insert_normal_tree_ref(root, nodesize, nodesize, 0,
				FOXFS_FS_TREE_OBJECTID);
	if (ret) {
		ulist_free(old_roots);
		return ret;
	}

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		ulist_free(old_roots);
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	new_roots = ctx.roots;
	ctx.roots = NULL;

	ret = foxfs_qgroup_account_extent(&trans, nodesize, nodesize, old_roots,
					  new_roots);
	if (ret) {
		test_err("couldn't account space for a qgroup %d", ret);
		return ret;
	}

	/* foxfs_qgroup_account_extent() always frees the ulists passed to it. */
	old_roots = NULL;
	new_roots = NULL;

	if (foxfs_verify_qgroup_counts(fs_info, FOXFS_FS_TREE_OBJECTID,
				nodesize, nodesize)) {
		test_err("qgroup counts didn't match expected values");
		return -EINVAL;
	}

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	old_roots = ctx.roots;
	ctx.roots = NULL;

	ret = remove_extent_item(root, nodesize, nodesize);
	if (ret) {
		ulist_free(old_roots);
		return -EINVAL;
	}

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		ulist_free(old_roots);
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	new_roots = ctx.roots;
	ctx.roots = NULL;

	ret = foxfs_qgroup_account_extent(&trans, nodesize, nodesize, old_roots,
					  new_roots);
	if (ret) {
		test_err("couldn't account space for a qgroup %d", ret);
		return -EINVAL;
	}

	if (foxfs_verify_qgroup_counts(fs_info, FOXFS_FS_TREE_OBJECTID, 0, 0)) {
		test_err("qgroup counts didn't match expected values");
		return -EINVAL;
	}

	return 0;
}

/*
 * Add a ref for two different roots to make sure the shared value comes out
 * right, also remove one of the roots and make sure the exclusive count is
 * adjusted properly.
 */
static int test_multiple_refs(struct foxfs_root *root,
		u32 sectorsize, u32 nodesize)
{
	struct foxfs_backref_walk_ctx ctx = { 0 };
	struct foxfs_trans_handle trans;
	struct foxfs_fs_info *fs_info = root->fs_info;
	struct ulist *old_roots = NULL;
	struct ulist *new_roots = NULL;
	int ret;

	foxfs_init_dummy_trans(&trans, fs_info);

	test_msg("running qgroup multiple refs test");

	/*
	 * We have FOXFS_FS_TREE_OBJECTID created already from the
	 * previous test.
	 */
	ret = foxfs_create_qgroup(&trans, FOXFS_FIRST_FREE_OBJECTID);
	if (ret) {
		test_err("couldn't create a qgroup %d", ret);
		return ret;
	}

	ctx.bytenr = nodesize;
	ctx.trans = &trans;
	ctx.fs_info = fs_info;

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	old_roots = ctx.roots;
	ctx.roots = NULL;

	ret = insert_normal_tree_ref(root, nodesize, nodesize, 0,
				FOXFS_FS_TREE_OBJECTID);
	if (ret) {
		ulist_free(old_roots);
		return ret;
	}

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		ulist_free(old_roots);
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	new_roots = ctx.roots;
	ctx.roots = NULL;

	ret = foxfs_qgroup_account_extent(&trans, nodesize, nodesize, old_roots,
					  new_roots);
	if (ret) {
		test_err("couldn't account space for a qgroup %d", ret);
		return ret;
	}

	if (foxfs_verify_qgroup_counts(fs_info, FOXFS_FS_TREE_OBJECTID,
				       nodesize, nodesize)) {
		test_err("qgroup counts didn't match expected values");
		return -EINVAL;
	}

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	old_roots = ctx.roots;
	ctx.roots = NULL;

	ret = add_tree_ref(root, nodesize, nodesize, 0,
			FOXFS_FIRST_FREE_OBJECTID);
	if (ret) {
		ulist_free(old_roots);
		return ret;
	}

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		ulist_free(old_roots);
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	new_roots = ctx.roots;
	ctx.roots = NULL;

	ret = foxfs_qgroup_account_extent(&trans, nodesize, nodesize, old_roots,
					  new_roots);
	if (ret) {
		test_err("couldn't account space for a qgroup %d", ret);
		return ret;
	}

	if (foxfs_verify_qgroup_counts(fs_info, FOXFS_FS_TREE_OBJECTID,
					nodesize, 0)) {
		test_err("qgroup counts didn't match expected values");
		return -EINVAL;
	}

	if (foxfs_verify_qgroup_counts(fs_info, FOXFS_FIRST_FREE_OBJECTID,
					nodesize, 0)) {
		test_err("qgroup counts didn't match expected values");
		return -EINVAL;
	}

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	old_roots = ctx.roots;
	ctx.roots = NULL;

	ret = remove_extent_ref(root, nodesize, nodesize, 0,
				FOXFS_FIRST_FREE_OBJECTID);
	if (ret) {
		ulist_free(old_roots);
		return ret;
	}

	ret = foxfs_find_all_roots(&ctx, false);
	if (ret) {
		ulist_free(old_roots);
		test_err("couldn't find old roots: %d", ret);
		return ret;
	}
	new_roots = ctx.roots;
	ctx.roots = NULL;

	ret = foxfs_qgroup_account_extent(&trans, nodesize, nodesize, old_roots,
					  new_roots);
	if (ret) {
		test_err("couldn't account space for a qgroup %d", ret);
		return ret;
	}

	if (foxfs_verify_qgroup_counts(fs_info, FOXFS_FIRST_FREE_OBJECTID,
					0, 0)) {
		test_err("qgroup counts didn't match expected values");
		return -EINVAL;
	}

	if (foxfs_verify_qgroup_counts(fs_info, FOXFS_FS_TREE_OBJECTID,
					nodesize, nodesize)) {
		test_err("qgroup counts didn't match expected values");
		return -EINVAL;
	}

	return 0;
}

int foxfs_test_qgroups(u32 sectorsize, u32 nodesize)
{
	struct foxfs_fs_info *fs_info = NULL;
	struct foxfs_root *root;
	struct foxfs_root *tmp_root;
	int ret = 0;

	fs_info = foxfs_alloc_dummy_fs_info(nodesize, sectorsize);
	if (!fs_info) {
		test_std_err(TEST_ALLOC_FS_INFO);
		return -ENOMEM;
	}

	root = foxfs_alloc_dummy_root(fs_info);
	if (IS_ERR(root)) {
		test_std_err(TEST_ALLOC_ROOT);
		ret = PTR_ERR(root);
		goto out;
	}

	/* We are using this root as our extent root */
	root->root_key.objectid = FOXFS_EXTENT_TREE_OBJECTID;
	root->root_key.type = FOXFS_ROOT_ITEM_KEY;
	root->root_key.offset = 0;
	foxfs_global_root_insert(root);

	/*
	 * Some of the paths we test assume we have a filled out fs_info, so we
	 * just need to add the root in there so we don't panic.
	 */
	root->fs_info->tree_root = root;
	root->fs_info->quota_root = root;
	set_bit(FOXFS_FS_QUOTA_ENABLED, &fs_info->flags);

	/*
	 * Can't use bytenr 0, some things freak out
	 * *cough*backref walking code*cough*
	 */
	root->node = alloc_test_extent_buffer(root->fs_info, nodesize);
	if (IS_ERR(root->node)) {
		test_err("couldn't allocate dummy buffer");
		ret = PTR_ERR(root->node);
		goto out;
	}
	foxfs_set_header_level(root->node, 0);
	foxfs_set_header_nritems(root->node, 0);
	root->alloc_bytenr += 2 * nodesize;

	tmp_root = foxfs_alloc_dummy_root(fs_info);
	if (IS_ERR(tmp_root)) {
		test_std_err(TEST_ALLOC_ROOT);
		ret = PTR_ERR(tmp_root);
		goto out;
	}

	tmp_root->root_key.objectid = FOXFS_FS_TREE_OBJECTID;
	root->fs_info->fs_root = tmp_root;
	ret = foxfs_insert_fs_root(root->fs_info, tmp_root);
	foxfs_put_root(tmp_root);
	if (ret) {
		test_err("couldn't insert fs root %d", ret);
		goto out;
	}

	tmp_root = foxfs_alloc_dummy_root(fs_info);
	if (IS_ERR(tmp_root)) {
		test_std_err(TEST_ALLOC_ROOT);
		ret = PTR_ERR(tmp_root);
		goto out;
	}

	tmp_root->root_key.objectid = FOXFS_FIRST_FREE_OBJECTID;
	ret = foxfs_insert_fs_root(root->fs_info, tmp_root);
	foxfs_put_root(tmp_root);
	if (ret) {
		test_err("couldn't insert subvolume root %d", ret);
		goto out;
	}

	test_msg("running qgroup tests");
	ret = test_no_shared_qgroup(root, sectorsize, nodesize);
	if (ret)
		goto out;
	ret = test_multiple_refs(root, sectorsize, nodesize);
out:
	foxfs_free_dummy_root(root);
	foxfs_free_dummy_fs_info(fs_info);
	return ret;
}
