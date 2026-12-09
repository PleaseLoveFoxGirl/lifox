/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_TREE_MOD_LOG_H
#define FOXFS_TREE_MOD_LOG_H

#include <linux/list.h>

struct extent_buffer;
struct foxfs_fs_info;
struct foxfs_path;
struct foxfs_root;
struct foxfs_seq_list;

/* Represents a tree mod log user. */
struct foxfs_seq_list {
	struct list_head list;
	u64 seq;
};

#define FOXFS_SEQ_LIST_INIT(name) { .list = LIST_HEAD_INIT((name).list), .seq = 0 }
#define FOXFS_SEQ_LAST            ((u64)-1)

enum foxfs_mod_log_op {
	FOXFS_MOD_LOG_KEY_REPLACE,
	FOXFS_MOD_LOG_KEY_ADD,
	FOXFS_MOD_LOG_KEY_REMOVE,
	FOXFS_MOD_LOG_KEY_REMOVE_WHILE_FREEING,
	FOXFS_MOD_LOG_KEY_REMOVE_WHILE_MOVING,
	FOXFS_MOD_LOG_MOVE_KEYS,
	FOXFS_MOD_LOG_ROOT_REPLACE,
};

u64 foxfs_get_tree_mod_seq(struct foxfs_fs_info *fs_info,
			   struct foxfs_seq_list *elem);
void foxfs_put_tree_mod_seq(struct foxfs_fs_info *fs_info,
			    struct foxfs_seq_list *elem);
int foxfs_tree_mod_log_insert_root(struct extent_buffer *old_root,
				   struct extent_buffer *new_root,
				   bool log_removal);
int foxfs_tree_mod_log_insert_key(const struct extent_buffer *eb, int slot,
				  enum foxfs_mod_log_op op);
int foxfs_tree_mod_log_free_eb(struct extent_buffer *eb);
struct extent_buffer *foxfs_tree_mod_log_rewind(struct foxfs_fs_info *fs_info,
						struct extent_buffer *eb,
						u64 time_seq);
struct extent_buffer *foxfs_get_old_root(struct foxfs_root *root, u64 time_seq);
int foxfs_old_root_level(struct foxfs_root *root, u64 time_seq);
int foxfs_tree_mod_log_eb_copy(struct extent_buffer *dst,
			       const struct extent_buffer *src,
			       unsigned long dst_offset,
			       unsigned long src_offset,
			       int nr_items);
int foxfs_tree_mod_log_insert_move(const struct extent_buffer *eb,
				   int dst_slot, int src_slot,
				   int nr_items);
u64 foxfs_tree_mod_log_lowest_seq(struct foxfs_fs_info *fs_info);

#endif
