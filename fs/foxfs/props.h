/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2014 Filipe David Borba Manana <fdmanana@gmail.com>
 */

#ifndef FOXFS_PROPS_H
#define FOXFS_PROPS_H

#include <linux/types.h>
#include <linux/compiler_types.h>

struct foxfs_inode;
struct foxfs_path;
struct foxfs_trans_handle;

int __init foxfs_props_init(void);

int foxfs_set_prop(struct foxfs_trans_handle *trans, struct foxfs_inode *inode,
		   const char *name, const char *value, size_t value_len,
		   int flags);
int foxfs_validate_prop(const struct foxfs_inode *inode, const char *name,
			const char *value, size_t value_len);
bool foxfs_ignore_prop(const struct foxfs_inode *inode, const char *name);

int foxfs_load_inode_props(struct foxfs_inode *inode, struct foxfs_path *path);

int foxfs_inode_inherit_props(struct foxfs_trans_handle *trans,
			      struct foxfs_inode *inode,
			      const struct foxfs_inode *dir);

#endif
