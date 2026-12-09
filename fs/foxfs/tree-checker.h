/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) Qu Wenruo 2017.  All rights reserved.
 */

#ifndef FOXFS_TREE_CHECKER_H
#define FOXFS_TREE_CHECKER_H

#include <linux/types.h>
#include <uapi/linux/foxfs_tree.h>

struct extent_buffer;
struct foxfs_fs_info;
struct foxfs_chunk;
struct foxfs_key;

/* All the extra info needed to verify the parentness of a tree block. */
struct foxfs_tree_parent_check {
	/*
	 * The owner check against the tree block.
	 *
	 * Can be 0 to skip the owner check.
	 */
	u64 owner_root;

	/*
	 * Expected transid, can be 0 to skip the check, but such skip
	 * should only be utilized for backref walk related code.
	 */
	u64 transid;

	/*
	 * The expected first key.
	 *
	 * This check can be skipped if @has_first_key is false, such skip
	 * can happen for case where we don't have the parent node key,
	 * e.g. reading the tree root, doing backref walk.
	 */
	struct foxfs_key first_key;
	bool has_first_key;

	/* The expected level. Should always be set. */
	u8 level;
};

enum foxfs_tree_block_status {
	FOXFS_TREE_BLOCK_CLEAN,
	FOXFS_TREE_BLOCK_INVALID_NRITEMS,
	FOXFS_TREE_BLOCK_INVALID_PARENT_KEY,
	FOXFS_TREE_BLOCK_BAD_KEY_ORDER,
	FOXFS_TREE_BLOCK_INVALID_LEVEL,
	FOXFS_TREE_BLOCK_INVALID_FREE_SPACE,
	FOXFS_TREE_BLOCK_INVALID_OFFSETS,
	FOXFS_TREE_BLOCK_INVALID_BLOCKPTR,
	FOXFS_TREE_BLOCK_INVALID_ITEM,
	FOXFS_TREE_BLOCK_INVALID_OWNER,
	FOXFS_TREE_BLOCK_WRITTEN_NOT_SET,
};


#define FOXFS_BLOCK_GROUP_VALID	(FOXFS_BLOCK_GROUP_TYPE_MASK | \
				 FOXFS_BLOCK_GROUP_PROFILE_MASK | \
				 FOXFS_BLOCK_GROUP_REMAPPED)

/*
 * Exported simply for foxfs-progs which wants to have the
 * foxfs_tree_block_status return codes.
 */
enum foxfs_tree_block_status __foxfs_check_leaf(struct extent_buffer *leaf);
enum foxfs_tree_block_status __foxfs_check_node(struct extent_buffer *node);

int foxfs_check_leaf(struct extent_buffer *leaf);
int foxfs_check_node(struct extent_buffer *node);

int foxfs_check_chunk_valid(const struct foxfs_fs_info *fs_info,
			    const struct extent_buffer *leaf,
			    const struct foxfs_chunk *chunk, u64 logical,
			    u32 sectorsize);
int foxfs_check_eb_owner(const struct extent_buffer *eb, u64 root_owner);
int foxfs_verify_level_key(struct extent_buffer *eb,
			   const struct foxfs_tree_parent_check *check);

#endif
