/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_ROOT_TREE_H
#define FOXFS_ROOT_TREE_H

#include <linux/types.h>

struct fscrypt_str;
struct extent_buffer;
struct foxfs_key;
struct foxfs_root;
struct foxfs_root_item;
struct foxfs_path;
struct foxfs_fs_info;
struct foxfs_block_rsv;
struct foxfs_trans_handle;

int foxfs_subvolume_reserve_metadata(struct foxfs_root *root,
				     struct foxfs_block_rsv *rsv,
				     int nitems, bool use_global_rsv);
int foxfs_add_root_ref(struct foxfs_trans_handle *trans, u64 root_id,
		       u64 ref_id, u64 dirid, u64 sequence,
		       const struct fscrypt_str *name);
int foxfs_del_root_ref(struct foxfs_trans_handle *trans, u64 root_id,
		       u64 ref_id, u64 dirid, u64 *sequence,
		       const struct fscrypt_str *name);
int foxfs_del_root(struct foxfs_trans_handle *trans, const struct foxfs_key *key);
int foxfs_insert_root(struct foxfs_trans_handle *trans, struct foxfs_root *root,
		      const struct foxfs_key *key,
		      struct foxfs_root_item *item);
int foxfs_update_root(struct foxfs_trans_handle *trans, struct foxfs_root *root,
		      struct foxfs_key *key, struct foxfs_root_item *item);
int foxfs_find_root(struct foxfs_root *root, const struct foxfs_key *search_key,
		    struct foxfs_path *path, struct foxfs_root_item *root_item,
		    struct foxfs_key *root_key);
int foxfs_find_orphan_roots(struct foxfs_fs_info *fs_info);
void foxfs_set_root_node(struct foxfs_root_item *item,
			 struct extent_buffer *node);
void foxfs_check_and_init_root_item(struct foxfs_root_item *item);
void foxfs_update_root_times(struct foxfs_trans_handle *trans, struct foxfs_root *root);

#endif
