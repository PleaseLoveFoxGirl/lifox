/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 * Copyright (C) 2014 Fujitsu.  All rights reserved.
 */

#ifndef FOXFS_ASYNC_THREAD_H
#define FOXFS_ASYNC_THREAD_H

#include <linux/compiler_types.h>
#include <linux/workqueue.h>
#include <linux/list.h>

struct foxfs_fs_info;
struct foxfs_workqueue;
struct foxfs_work;

typedef void (*foxfs_func_t)(struct foxfs_work *arg);
typedef void (*foxfs_ordered_func_t)(struct foxfs_work *arg, bool);

struct foxfs_work {
	foxfs_func_t func;
	foxfs_ordered_func_t ordered_func;

	/* Don't touch things below */
	struct work_struct normal_work;
	struct list_head ordered_list;
	struct foxfs_workqueue *wq;
	unsigned long flags;
};

struct foxfs_workqueue *foxfs_alloc_workqueue(struct foxfs_fs_info *fs_info,
					      const char *name,
					      unsigned int flags,
					      int limit_active,
					      int thresh);
struct foxfs_workqueue *foxfs_alloc_ordered_workqueue(
				struct foxfs_fs_info *fs_info, const char *name,
				unsigned int flags);
void foxfs_init_work(struct foxfs_work *work, foxfs_func_t func,
		     foxfs_ordered_func_t ordered_func);
void foxfs_queue_work(struct foxfs_workqueue *wq,
		      struct foxfs_work *work);
void foxfs_destroy_workqueue(struct foxfs_workqueue *wq);
void foxfs_workqueue_set_max(struct foxfs_workqueue *wq, int max);
struct foxfs_fs_info * __pure foxfs_work_owner(const struct foxfs_work *work);
struct foxfs_fs_info * __pure foxfs_workqueue_owner(const struct foxfs_workqueue *wq);
bool foxfs_workqueue_normal_congested(const struct foxfs_workqueue *wq);
void foxfs_flush_workqueue(struct foxfs_workqueue *wq);

#endif
