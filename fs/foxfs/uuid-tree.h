/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_UUID_TREE_H
#define FOXFS_UUID_TREE_H

#include <linux/types.h>

struct foxfs_trans_handle;
struct foxfs_fs_info;

int foxfs_uuid_tree_add(struct foxfs_trans_handle *trans, const u8 *uuid, u8 type,
			u64 subid);
int foxfs_uuid_tree_remove(struct foxfs_trans_handle *trans, const u8 *uuid, u8 type,
			u64 subid);
int foxfs_uuid_tree_check_overflow(struct foxfs_fs_info *fs_info,
				   const u8 *uuid, u8 type);
int foxfs_uuid_tree_iterate(struct foxfs_fs_info *fs_info);
int foxfs_create_uuid_tree(struct foxfs_fs_info *fs_info);
int foxfs_uuid_scan_kthread(void *data);

#endif
