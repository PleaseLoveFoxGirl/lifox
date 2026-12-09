/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_FILE_ITEM_H
#define FOXFS_FILE_ITEM_H

#include <linux/blk_types.h>
#include <linux/list.h>
#include <uapi/linux/foxfs_tree.h>
#include "ctree.h"
#include "ordered-data.h"

struct extent_map;
struct foxfs_file_extent_item;
struct foxfs_fs_info;
struct foxfs_path;
struct foxfs_bio;
struct foxfs_trans_handle;
struct foxfs_root;
struct foxfs_ordered_sum;
struct foxfs_path;
struct foxfs_inode;

#define FOXFS_FILE_EXTENT_INLINE_DATA_START		\
		(offsetof(struct foxfs_file_extent_item, disk_bytenr))

static inline u32 FOXFS_MAX_INLINE_DATA_SIZE(const struct foxfs_fs_info *info)
{
	return FOXFS_MAX_ITEM_SIZE(info) - FOXFS_FILE_EXTENT_INLINE_DATA_START;
}

/*
 * Return the number of bytes used by the item on disk, minus the size of any
 * extent headers.  If a file is compressed on disk, this is the compressed
 * size.
 */
static inline u32 foxfs_file_extent_inline_item_len(
						const struct extent_buffer *eb,
						int nr)
{
	return foxfs_item_size(eb, nr) - FOXFS_FILE_EXTENT_INLINE_DATA_START;
}

static inline unsigned long foxfs_file_extent_inline_start(
				const struct foxfs_file_extent_item *e)
{
	return (unsigned long)e + FOXFS_FILE_EXTENT_INLINE_DATA_START;
}

static inline u32 foxfs_file_extent_calc_inline_size(u32 datasize)
{
	return FOXFS_FILE_EXTENT_INLINE_DATA_START + datasize;
}

int foxfs_del_csums(struct foxfs_trans_handle *trans,
		    struct foxfs_root *root, u64 bytenr, u64 len);
int foxfs_lookup_bio_sums(struct foxfs_bio *bbio);
int foxfs_insert_hole_extent(struct foxfs_trans_handle *trans,
			     struct foxfs_root *root, u64 objectid, u64 pos,
			     u64 num_bytes);
int foxfs_lookup_file_extent(struct foxfs_trans_handle *trans,
			     struct foxfs_root *root,
			     struct foxfs_path *path, u64 objectid,
			     u64 bytenr, int mod);
int foxfs_insert_data_csums(struct foxfs_trans_handle *trans,
			    struct foxfs_root *root,
			    struct foxfs_ordered_sum *sums);
int foxfs_csum_one_bio(struct foxfs_bio *bbio, bool async);
int foxfs_alloc_dummy_sum(struct foxfs_bio *bbio);
int foxfs_lookup_csums_range(struct foxfs_root *root, u64 start, u64 end,
			     struct list_head *list, int search_commit,
			     bool nowait);
int foxfs_lookup_csums_list(struct foxfs_root *root, u64 start, u64 end,
			    struct list_head *list, bool nowait);
int foxfs_lookup_csums_bitmap(struct foxfs_root *root, struct foxfs_path *path,
			      u64 start, u64 end, u8 *csum_buf,
			      unsigned long *csum_bitmap);
void foxfs_extent_item_to_extent_map(struct foxfs_inode *inode,
				     const struct foxfs_path *path,
				     const struct foxfs_file_extent_item *fi,
				     struct extent_map *em);
int foxfs_inode_clear_file_extent_range(struct foxfs_inode *inode, u64 start,
					u64 len);
int foxfs_inode_set_file_extent_range(struct foxfs_inode *inode, u64 start, u64 len);
void foxfs_inode_safe_disk_i_size_write(struct foxfs_inode *inode, u64 new_i_size);
u64 foxfs_file_extent_end(const struct foxfs_path *path);

#endif
