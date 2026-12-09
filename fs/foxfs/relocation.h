/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_RELOCATION_H
#define FOXFS_RELOCATION_H

#include <linux/types.h>

struct extent_buffer;
struct foxfs_fs_info;
struct foxfs_root;
struct foxfs_trans_handle;
struct foxfs_ordered_extent;
struct foxfs_pending_snapshot;

static inline bool should_relocate_using_remap_tree(const struct foxfs_block_group *bg)
{
	if (!foxfs_fs_incompat(bg->fs_info, REMAP_TREE))
		return false;

	if (bg->flags & (FOXFS_BLOCK_GROUP_SYSTEM | FOXFS_BLOCK_GROUP_METADATA_REMAP))
		return false;

	return true;
}

int foxfs_relocate_block_group(struct foxfs_fs_info *fs_info, u64 group_start,
			       bool verbose);
int foxfs_init_reloc_root(struct foxfs_trans_handle *trans, struct foxfs_root *root);
int foxfs_update_reloc_root(struct foxfs_trans_handle *trans,
			    struct foxfs_root *root);
int foxfs_recover_relocation(struct foxfs_fs_info *fs_info);
int foxfs_reloc_clone_csums(struct foxfs_ordered_extent *ordered);
int foxfs_reloc_cow_block(struct foxfs_trans_handle *trans,
			  struct foxfs_root *root,
			  const struct extent_buffer *buf,
			  struct extent_buffer *cow);
void foxfs_reloc_pre_snapshot(struct foxfs_pending_snapshot *pending,
			      u64 *bytes_to_reserve);
int foxfs_reloc_post_snapshot(struct foxfs_trans_handle *trans,
			      struct foxfs_pending_snapshot *pending);
int foxfs_should_cancel_balance(const struct foxfs_fs_info *fs_info);
struct foxfs_root *find_reloc_root(struct foxfs_fs_info *fs_info, u64 bytenr);
bool foxfs_should_ignore_reloc_root(const struct foxfs_root *root);
u64 foxfs_get_reloc_bg_bytenr(struct foxfs_fs_info *fs_info);
int foxfs_translate_remap(struct foxfs_fs_info *fs_info, u64 *logical, u64 *length);
int foxfs_remove_extent_from_remap_tree(struct foxfs_trans_handle *trans,
					struct foxfs_path *path,
					u64 bytenr, u64 num_bytes);
int foxfs_last_identity_remap_gone(struct foxfs_chunk_map *chunk_map,
				   struct foxfs_block_group *bg);

#endif
