/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_DELALLOC_SPACE_H
#define FOXFS_DELALLOC_SPACE_H

#include <linux/types.h>

struct extent_changeset;
struct foxfs_inode;
struct foxfs_fs_info;

int foxfs_alloc_data_chunk_ondemand(const struct foxfs_inode *inode, u64 bytes);
int foxfs_check_data_free_space(struct foxfs_inode *inode,
			struct extent_changeset **reserved, u64 start, u64 len,
			bool noflush);
void foxfs_free_reserved_data_space(struct foxfs_inode *inode,
			struct extent_changeset *reserved, u64 start, u64 len);
void foxfs_delalloc_release_space(struct foxfs_inode *inode,
				  struct extent_changeset *reserved,
				  u64 start, u64 len, bool qgroup_free);
void foxfs_free_reserved_data_space_noquota(struct foxfs_inode *inode, u64 len);
void foxfs_delalloc_release_metadata(struct foxfs_inode *inode, u64 num_bytes,
				     bool qgroup_free);
int foxfs_delalloc_reserve_space(struct foxfs_inode *inode,
			struct extent_changeset **reserved, u64 start, u64 len);
int foxfs_delalloc_reserve_metadata(struct foxfs_inode *inode, u64 num_bytes,
				    u64 disk_num_bytes, bool noflush);
void foxfs_delalloc_release_extents(struct foxfs_inode *inode, u64 num_bytes);
void foxfs_delalloc_shrink_extents(struct foxfs_inode *inode, u64 reserved_len, u64 new_len);

#endif /* FOXFS_DELALLOC_SPACE_H */
