/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_SCRUB_H
#define FOXFS_SCRUB_H

#include <linux/types.h>

struct foxfs_fs_info;
struct foxfs_device;
struct foxfs_scrub_progress;

int foxfs_scrub_dev(struct foxfs_fs_info *fs_info, u64 devid, u64 start,
		    u64 end, struct foxfs_scrub_progress *progress,
		    bool readonly, bool is_dev_replace);
void foxfs_scrub_pause(struct foxfs_fs_info *fs_info);
void foxfs_scrub_continue(struct foxfs_fs_info *fs_info);
int foxfs_scrub_cancel(struct foxfs_fs_info *info);
int foxfs_scrub_cancel_dev(struct foxfs_device *dev);
int foxfs_scrub_progress(struct foxfs_fs_info *fs_info, u64 devid,
			 struct foxfs_scrub_progress *progress);

#endif
