/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2011 Fujitsu.  All rights reserved.
 * Written by Miao Xie <miaox@cn.fujitsu.com>
 */

#ifndef FOXFS_DELAYED_INODE_H
#define FOXFS_DELAYED_INODE_H

#include <linux/types.h>
#include <linux/rbtree.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/wait.h>
#include <linux/fs.h>
#include <linux/atomic.h>
#include <linux/refcount.h>
#include <linux/ref_tracker.h>
#include "ctree.h"

struct foxfs_disk_key;
struct foxfs_fs_info;
struct foxfs_inode;
struct foxfs_root;
struct foxfs_trans_handle;

enum foxfs_delayed_item_type {
	FOXFS_DELAYED_INSERTION_ITEM,
	FOXFS_DELAYED_DELETION_ITEM
};

struct foxfs_ref_tracker_dir {
#ifdef CONFIG_FOXFS_DEBUG
	struct ref_tracker_dir dir;
#else
	struct {} tracker;
#endif
};

struct foxfs_ref_tracker {
#ifdef CONFIG_FOXFS_DEBUG
	struct ref_tracker *tracker;
#else
	struct {} tracker;
#endif
};

#define FOXFS_DELAYED_NODE_IN_LIST	0
#define FOXFS_DELAYED_NODE_INODE_DIRTY	1
#define FOXFS_DELAYED_NODE_DEL_IREF	2

struct foxfs_delayed_node {
	u64 inode_id;
	u64 bytes_reserved;
	struct foxfs_root *root;
	/* Used to add the node into the delayed root's node list. */
	struct list_head n_list;
	/*
	 * Used to add the node into the prepare list, the nodes in this list
	 * is waiting to be dealt with by the async worker.
	 */
	struct list_head p_list;
	struct rb_root_cached ins_root;
	struct rb_root_cached del_root;
	struct mutex mutex;
	struct foxfs_inode_item inode_item;
	refcount_t refs;
	int count;
	u64 index_cnt;
	unsigned long flags;
	/*
	 * The size of the next batch of dir index items to insert (if this
	 * node is from a directory inode). Protected by @mutex.
	 */
	u32 curr_index_batch_size;
	/*
	 * Number of leaves reserved for inserting dir index items (if this
	 * node belongs to a directory inode). This may be larger then the
	 * actual number of leaves we end up using. Protected by @mutex.
	 */
	u32 index_item_leaves;
	/* Track all references to this delayed node. */
	struct foxfs_ref_tracker_dir ref_dir;
	/* Track delayed node reference stored in node list. */
	struct foxfs_ref_tracker node_list_tracker;
	/* Track delayed node reference stored in inode cache. */
	struct foxfs_ref_tracker inode_cache_tracker;
};

struct foxfs_delayed_item {
	struct rb_node rb_node;
	/* Offset value of the corresponding dir index key. */
	u64 index;
	struct list_head tree_list;	/* used for batch insert/delete items */
	struct list_head readdir_list;	/* used for readdir items */
	/*
	 * Used when logging a directory.
	 * Insertions and deletions to this list are protected by the parent
	 * delayed node's mutex.
	 */
	struct list_head log_list;
	u64 bytes_reserved;
	struct foxfs_delayed_node *delayed_node;
	refcount_t refs;
	enum foxfs_delayed_item_type type:8;
	/*
	 * Track if this delayed item was already logged.
	 * Protected by the mutex of the parent delayed inode.
	 */
	bool logged;
	/* The maximum leaf size is 64K, so u16 is more than enough. */
	u16 data_len;
	char data[] __counted_by(data_len);
};

void foxfs_init_delayed_root(struct foxfs_delayed_root *delayed_root);

struct foxfs_dir_index_prealloc {
	struct foxfs_delayed_node *node;
	struct foxfs_ref_tracker tracker;
	struct foxfs_delayed_item *item;
};

struct foxfs_dir_index_prealloc *foxfs_prealloc_delayed_dir_index(struct foxfs_inode *dir,
								  const char *name,
								  int name_len);
void foxfs_free_delayed_dir_index_prealloc(struct foxfs_trans_handle *trans,
					   struct foxfs_dir_index_prealloc *prealloc);
int foxfs_insert_delayed_dir_index_prealloc(struct foxfs_trans_handle *trans,
					    struct foxfs_inode *dir,
					    struct foxfs_dir_index_prealloc *prealloc,
					    const struct foxfs_disk_key *disk_key,
					    u8 flags, u64 index);

int foxfs_delete_delayed_dir_index(struct foxfs_trans_handle *trans,
				   struct foxfs_inode *dir, u64 index);

int foxfs_inode_delayed_dir_index_count(struct foxfs_inode *inode);

int foxfs_run_delayed_items(struct foxfs_trans_handle *trans);
int foxfs_run_delayed_items_nr(struct foxfs_trans_handle *trans, int nr);

void foxfs_balance_delayed_items(struct foxfs_fs_info *fs_info);

int foxfs_commit_inode_delayed_items(struct foxfs_trans_handle *trans,
				     struct foxfs_inode *inode);
/* Used for evicting the inode. */
void foxfs_remove_delayed_node(struct foxfs_inode *inode);
void foxfs_kill_delayed_inode_items(struct foxfs_inode *inode);
int foxfs_commit_inode_delayed_inode(struct foxfs_inode *inode);


int foxfs_delayed_update_inode(struct foxfs_trans_handle *trans,
			       struct foxfs_inode *inode);
int foxfs_fill_inode(struct foxfs_inode *inode, u32 *rdev);
int foxfs_delayed_delete_inode_ref(struct foxfs_inode *inode);

/* Used for drop dead root */
void foxfs_kill_all_delayed_nodes(struct foxfs_root *root);

/* Used for clean the transaction */
void foxfs_destroy_delayed_inodes(struct foxfs_fs_info *fs_info);

/* Used for readdir() */
bool foxfs_readdir_get_delayed_items(struct foxfs_inode *inode,
				     u64 last_index,
				     struct list_head *ins_list,
				     struct list_head *del_list);
void foxfs_readdir_put_delayed_items(struct foxfs_inode *inode,
				     struct list_head *ins_list,
				     struct list_head *del_list);
bool foxfs_should_delete_dir_index(const struct list_head *del_list, u64 index);
bool foxfs_readdir_delayed_dir_index(struct dir_context *ctx,
				     const struct list_head *ins_list);

/* Used during directory logging. */
void foxfs_log_get_delayed_items(struct foxfs_inode *inode,
				 struct list_head *ins_list,
				 struct list_head *del_list);
void foxfs_log_put_delayed_items(struct foxfs_inode *inode,
				 struct list_head *ins_list,
				 struct list_head *del_list);

/* for init */
int __init foxfs_delayed_inode_init(void);
void __cold foxfs_delayed_inode_exit(void);

/* for debugging */
void foxfs_assert_delayed_root_empty(struct foxfs_fs_info *fs_info);

#define FOXFS_DELAYED_NODE_REF_TRACKER_QUARANTINE_COUNT		16
#define FOXFS_DELAYED_NODE_REF_TRACKER_DISPLAY_LIMIT		16

#ifdef CONFIG_FOXFS_DEBUG
static inline void foxfs_delayed_node_ref_tracker_dir_init(struct foxfs_delayed_node *node)
{
	if (!foxfs_test_opt(node->root->fs_info, REF_TRACKER))
		return;

	ref_tracker_dir_init(&node->ref_dir.dir,
			     FOXFS_DELAYED_NODE_REF_TRACKER_QUARANTINE_COUNT,
			     "delayed_node");
}

static inline void foxfs_delayed_node_ref_tracker_dir_exit(struct foxfs_delayed_node *node)
{
	if (!foxfs_test_opt(node->root->fs_info, REF_TRACKER))
		return;

	ref_tracker_dir_exit(&node->ref_dir.dir);
}

static inline void foxfs_delayed_node_ref_tracker_dir_print(struct foxfs_delayed_node *node)
{
	if (!foxfs_test_opt(node->root->fs_info, REF_TRACKER))
		return;

	/*
	 * Only print if there are leaked references. The caller is
	 * holding one reference, so if refs == 1 there is no leak.
	 */
	if (refcount_read(&node->refs) == 1)
		return;

	ref_tracker_dir_print(&node->ref_dir.dir,
			      FOXFS_DELAYED_NODE_REF_TRACKER_DISPLAY_LIMIT);
}

static inline int foxfs_delayed_node_ref_tracker_alloc(struct foxfs_delayed_node *node,
						       struct foxfs_ref_tracker *tracker,
						       gfp_t gfp)
{
	if (!foxfs_test_opt(node->root->fs_info, REF_TRACKER))
		return 0;

	return ref_tracker_alloc(&node->ref_dir.dir, &tracker->tracker, gfp);
}

static inline int foxfs_delayed_node_ref_tracker_free(struct foxfs_delayed_node *node,
						      struct foxfs_ref_tracker *tracker)
{
	if (!foxfs_test_opt(node->root->fs_info, REF_TRACKER))
		return 0;

	return ref_tracker_free(&node->ref_dir.dir, &tracker->tracker);
}
#else
static inline void foxfs_delayed_node_ref_tracker_dir_init(struct foxfs_delayed_node *node) { }

static inline void foxfs_delayed_node_ref_tracker_dir_exit(struct foxfs_delayed_node *node) { }

static inline void foxfs_delayed_node_ref_tracker_dir_print(struct foxfs_delayed_node *node) { }

static inline int foxfs_delayed_node_ref_tracker_alloc(struct foxfs_delayed_node *node,
						       struct foxfs_ref_tracker *tracker,
						       gfp_t gfp)
{
	return 0;
}

static inline int foxfs_delayed_node_ref_tracker_free(struct foxfs_delayed_node *node,
						      struct foxfs_ref_tracker *tracker)
{
	return 0;
}
#endif

#endif
