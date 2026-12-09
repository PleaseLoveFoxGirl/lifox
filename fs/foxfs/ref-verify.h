/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2014 Facebook.  All rights reserved.
 */

#ifndef FOXFS_REF_VERIFY_H
#define FOXFS_REF_VERIFY_H

#include <linux/types.h>
#include <linux/rbtree_types.h>

struct foxfs_fs_info;
struct foxfs_ref;

#ifdef CONFIG_FOXFS_DEBUG

#include <linux/spinlock.h>

int foxfs_build_ref_tree(struct foxfs_fs_info *fs_info);
void foxfs_free_ref_cache(struct foxfs_fs_info *fs_info);
int foxfs_ref_tree_mod(struct foxfs_fs_info *fs_info,
		       const struct foxfs_ref *generic_ref);
void foxfs_free_ref_tree_range(struct foxfs_fs_info *fs_info, u64 start,
			       u64 len);

static inline void foxfs_init_ref_verify(struct foxfs_fs_info *fs_info)
{
	spin_lock_init(&fs_info->ref_verify_lock);
	fs_info->block_tree = RB_ROOT;
}
#else
static inline int foxfs_build_ref_tree(struct foxfs_fs_info *fs_info)
{
	return 0;
}

static inline void foxfs_free_ref_cache(struct foxfs_fs_info *fs_info)
{
}

static inline int foxfs_ref_tree_mod(struct foxfs_fs_info *fs_info,
				     const struct foxfs_ref *generic_ref)
{
	return 0;
}

static inline void foxfs_free_ref_tree_range(struct foxfs_fs_info *fs_info,
					     u64 start, u64 len)
{
}

static inline void foxfs_init_ref_verify(struct foxfs_fs_info *fs_info)
{
}

#endif /* CONFIG_FOXFS_DEBUG */

#endif
