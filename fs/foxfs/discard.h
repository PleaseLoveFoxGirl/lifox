/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_DISCARD_H
#define FOXFS_DISCARD_H

#include <linux/types.h>
#include <linux/sizes.h>

struct foxfs_fs_info;
struct foxfs_discard_ctl;
struct foxfs_block_group;

/* Discard size limits */
#define FOXFS_ASYNC_DISCARD_DEFAULT_MAX_SIZE		(SZ_64M)
#define FOXFS_ASYNC_DISCARD_MAX_FILTER			(SZ_1M)
#define FOXFS_ASYNC_DISCARD_MIN_FILTER			(SZ_32K)

/* List operations */
void foxfs_discard_check_filter(struct foxfs_block_group *block_group, u64 bytes);

/* Work operations */
void foxfs_discard_cancel_work(struct foxfs_discard_ctl *discard_ctl,
			       struct foxfs_block_group *block_group);
void foxfs_discard_queue_work(struct foxfs_discard_ctl *discard_ctl,
			      struct foxfs_block_group *block_group);
void foxfs_discard_schedule_work(struct foxfs_discard_ctl *discard_ctl,
				 bool override);

/* Update operations */
void foxfs_discard_calc_delay(struct foxfs_discard_ctl *discard_ctl);
void foxfs_discard_update_discardable(struct foxfs_block_group *block_group);

/* Setup/cleanup operations */
void foxfs_discard_punt_unused_bgs_list(struct foxfs_fs_info *fs_info);
void foxfs_discard_resume(struct foxfs_fs_info *fs_info);
void foxfs_discard_stop(struct foxfs_fs_info *fs_info);
void foxfs_discard_init(struct foxfs_fs_info *fs_info);
void foxfs_discard_cleanup(struct foxfs_fs_info *fs_info);

#endif
