/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_DIR_ITEM_H
#define FOXFS_DIR_ITEM_H

#include <linux/types.h>
#include <linux/crc32c.h>

struct fscrypt_str;
struct foxfs_fs_info;
struct foxfs_key;
struct foxfs_path;
struct foxfs_inode;
struct foxfs_root;
struct foxfs_trans_handle;
struct foxfs_dir_index_prealloc;

int foxfs_check_dir_item_collision(struct foxfs_root *root, u64 dir_ino,
			  const struct fscrypt_str *name);
int foxfs_insert_dir_item(struct foxfs_trans_handle *trans,
			  const struct fscrypt_str *name, struct foxfs_inode *dir,
			  const struct foxfs_key *location, u8 type, u64 index,
			  struct foxfs_dir_index_prealloc *prealloc);
struct foxfs_dir_item *foxfs_lookup_dir_item(struct foxfs_trans_handle *trans,
					     struct foxfs_root *root,
					     struct foxfs_path *path, u64 dir,
					     const struct fscrypt_str *name, int mod);
struct foxfs_dir_item *foxfs_lookup_dir_index_item(
			struct foxfs_trans_handle *trans,
			struct foxfs_root *root,
			struct foxfs_path *path, u64 dir,
			u64 index, const struct fscrypt_str *name, int mod);
struct foxfs_dir_item *foxfs_search_dir_index_item(struct foxfs_root *root,
			    struct foxfs_path *path, u64 dirid,
			    const struct fscrypt_str *name);
int foxfs_delete_one_dir_name(struct foxfs_trans_handle *trans,
			      struct foxfs_root *root,
			      struct foxfs_path *path,
			      const struct foxfs_dir_item *di);
int foxfs_insert_xattr_item(struct foxfs_trans_handle *trans,
			    struct foxfs_root *root,
			    struct foxfs_path *path, u64 objectid,
			    const char *name, u16 name_len,
			    const void *data, u16 data_len);
struct foxfs_dir_item *foxfs_lookup_xattr(struct foxfs_trans_handle *trans,
					  struct foxfs_root *root,
					  struct foxfs_path *path, u64 dir,
					  const char *name, u16 name_len,
					  int mod);
struct foxfs_dir_item *foxfs_match_dir_item_name(const struct foxfs_path *path,
						 const char *name,
						 int name_len);

static inline u64 foxfs_name_hash(const char *name, int len)
{
       return crc32c((u32)~1, name, len);
}
#endif
