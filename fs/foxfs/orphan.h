/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_ORPHAN_H
#define FOXFS_ORPHAN_H

#include <linux/types.h>

struct foxfs_trans_handle;
struct foxfs_root;

int foxfs_insert_orphan_item(struct foxfs_trans_handle *trans,
			     struct foxfs_root *root, u64 offset);
int foxfs_del_orphan_item(struct foxfs_trans_handle *trans,
			  struct foxfs_root *root, u64 offset);

#endif
