/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_ZONED_H
#define FOXFS_ZONED_H

#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/blkdev.h>
#include <linux/blkzoned.h>
#include <linux/errno.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/seq_file.h>
#include "messages.h"
#include "volumes.h"
#include "disk-io.h"
#include "block-group.h"
#include "foxfs_inode.h"

struct block_device;
struct extent_buffer;
struct foxfs_bio;
struct foxfs_ordered_extent;
struct foxfs_fs_info;
struct foxfs_space_info;
struct foxfs_eb_write_context;
struct foxfs_fs_devices;

#define FOXFS_DEFAULT_RECLAIM_THRESH           			(75)

struct foxfs_zoned_device_info {
	/*
	 * Number of zones, zone size and types of zones if bdev is a
	 * zoned block device.
	 */
	u64 zone_size;
	u8  zone_size_shift;
	u32 nr_zones;
	unsigned int max_active_zones;
	/*
	 * Reserved active zones for one metadata and one system block group.
	 * It can vary per-device depending on the allocation status.
	 */
	int reserved_active_zones;
	atomic_t active_zones_left;
	unsigned long *seq_zones;
	unsigned long *empty_zones;
	unsigned long *active_zones;
	struct blk_zone *zone_cache;
	struct blk_zone sb_zones[2 * FOXFS_SUPER_MIRROR_MAX];
};

void foxfs_finish_ordered_zoned(struct foxfs_ordered_extent *ordered);

#ifdef CONFIG_BLK_DEV_ZONED
int foxfs_get_dev_zone_info_all_devices(struct foxfs_fs_info *fs_info);
int foxfs_get_dev_zone_info(struct foxfs_device *device, bool populate_cache);
void foxfs_destroy_dev_zone_info(struct foxfs_device *device);
struct foxfs_zoned_device_info *foxfs_clone_dev_zone_info(struct foxfs_device *orig_dev);
int foxfs_check_zoned_mode(struct foxfs_fs_info *fs_info);
int foxfs_check_mountopts_zoned(const struct foxfs_fs_info *info,
				unsigned long long *mount_opt);
int foxfs_sb_log_location_bdev(struct block_device *bdev, int mirror, int rw,
			       u64 *bytenr_ret);
int foxfs_sb_log_location(struct foxfs_device *device, int mirror, int rw,
			  u64 *bytenr_ret);
int foxfs_advance_sb_log(struct foxfs_device *device, int mirror);
int foxfs_reset_sb_log_zones(struct block_device *bdev, int mirror);
u64 foxfs_find_allocatable_zones(struct foxfs_device *device, u64 hole_start,
				 u64 hole_end, u64 num_bytes);
int foxfs_reset_device_zone(struct foxfs_device *device, u64 physical,
			    u64 length, u64 *bytes);
int foxfs_ensure_empty_zones(struct foxfs_device *device, u64 start, u64 size);
int foxfs_load_block_group_zone_info(struct foxfs_block_group *cache, bool new);
void foxfs_calc_zone_unusable(struct foxfs_block_group *cache);
bool foxfs_use_zone_append(struct foxfs_bio *bbio);
void foxfs_record_physical_zoned(struct foxfs_bio *bbio);
int foxfs_check_meta_write_pointer(struct foxfs_fs_info *fs_info,
				   struct foxfs_eb_write_context *ctx);
int foxfs_zoned_issue_zeroout(struct foxfs_device *device, u64 physical, u64 length);
int foxfs_sync_zone_write_pointer(struct foxfs_device *tgt_dev, u64 logical,
				  u64 physical_start, u64 physical_pos);
bool foxfs_zone_activate(struct foxfs_block_group *block_group);
int foxfs_zone_finish(struct foxfs_block_group *block_group);
bool foxfs_can_activate_zone(struct foxfs_fs_devices *fs_devices, u64 flags);
int foxfs_zone_finish_endio(struct foxfs_fs_info *fs_info, u64 logical,
			     u64 length);
void foxfs_schedule_zone_finish_bg(struct foxfs_block_group *bg,
				   struct extent_buffer *eb);
void foxfs_clear_data_reloc_bg(struct foxfs_block_group *bg);
void foxfs_zoned_reserve_data_reloc_bg(struct foxfs_fs_info *fs_info);
void foxfs_free_zone_cache(struct foxfs_fs_info *fs_info);
bool foxfs_zoned_should_reclaim(const struct foxfs_fs_info *fs_info);
void foxfs_zoned_release_data_reloc_bg(struct foxfs_fs_info *fs_info, u64 logical,
				       u64 length);
int foxfs_zone_finish_one_bg(struct foxfs_fs_info *fs_info);
int foxfs_zoned_activate_one_bg(struct foxfs_space_info *space_info, bool do_finish);
void foxfs_check_active_zone_reservation(struct foxfs_fs_info *fs_info);
int foxfs_reset_unused_block_groups(struct foxfs_space_info *space_info, u64 num_bytes);
void foxfs_show_zoned_stats(struct foxfs_fs_info *fs_info, struct seq_file *seq);

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
struct zone_info;

int foxfs_load_block_group_by_raid_type(struct foxfs_block_group *bg,
					struct foxfs_chunk_map *map,
					struct zone_info *zone_info,
					unsigned long *active, u64 last_alloc);
#endif

#else /* CONFIG_BLK_DEV_ZONED */

static inline int foxfs_get_dev_zone_info_all_devices(struct foxfs_fs_info *fs_info)
{
	return 0;
}

static inline int foxfs_get_dev_zone_info(struct foxfs_device *device,
					  bool populate_cache)
{
	return 0;
}

static inline void foxfs_destroy_dev_zone_info(struct foxfs_device *device) { }

/*
 * In case the kernel is compiled without CONFIG_BLK_DEV_ZONED we'll never call
 * into foxfs_clone_dev_zone_info() so it's safe to return NULL here.
 */
static inline struct foxfs_zoned_device_info *foxfs_clone_dev_zone_info(
						 struct foxfs_device *orig_dev)
{
	return NULL;
}

static inline int foxfs_check_zoned_mode(const struct foxfs_fs_info *fs_info)
{
	if (!foxfs_is_zoned(fs_info))
		return 0;

	foxfs_err(fs_info, "zoned block devices support is not enabled");
	return -EOPNOTSUPP;
}

static inline int foxfs_check_mountopts_zoned(const struct foxfs_fs_info *info,
					      unsigned long long *mount_opt)
{
	return 0;
}

static inline int foxfs_sb_log_location_bdev(struct block_device *bdev,
					     int mirror, int rw, u64 *bytenr_ret)
{
	*bytenr_ret = foxfs_sb_offset(mirror);
	return 0;
}

static inline int foxfs_sb_log_location(struct foxfs_device *device, int mirror,
					int rw, u64 *bytenr_ret)
{
	*bytenr_ret = foxfs_sb_offset(mirror);
	return 0;
}

static inline int foxfs_advance_sb_log(struct foxfs_device *device, int mirror)
{
	return 0;
}

static inline int foxfs_reset_sb_log_zones(struct block_device *bdev, int mirror)
{
	return 0;
}

static inline u64 foxfs_find_allocatable_zones(struct foxfs_device *device,
					       u64 hole_start, u64 hole_end,
					       u64 num_bytes)
{
	return hole_start;
}

static inline int foxfs_reset_device_zone(struct foxfs_device *device,
					  u64 physical, u64 length, u64 *bytes)
{
	*bytes = 0;
	return 0;
}

static inline int foxfs_ensure_empty_zones(struct foxfs_device *device,
					   u64 start, u64 size)
{
	return 0;
}

static inline int foxfs_load_block_group_zone_info(
		struct foxfs_block_group *cache, bool new)
{
	return 0;
}

static inline void foxfs_calc_zone_unusable(struct foxfs_block_group *cache) { }

static inline bool foxfs_use_zone_append(struct foxfs_bio *bbio)
{
	return false;
}

static inline void foxfs_record_physical_zoned(struct foxfs_bio *bbio)
{
}

static inline int foxfs_check_meta_write_pointer(struct foxfs_fs_info *fs_info,
						 struct foxfs_eb_write_context *ctx)
{
	return 0;
}

static inline int foxfs_zoned_issue_zeroout(struct foxfs_device *device,
					    u64 physical, u64 length)
{
	return -EOPNOTSUPP;
}

static inline int foxfs_sync_zone_write_pointer(struct foxfs_device *tgt_dev,
						u64 logical, u64 physical_start,
						u64 physical_pos)
{
	return -EOPNOTSUPP;
}

static inline bool foxfs_zone_activate(struct foxfs_block_group *block_group)
{
	return true;
}

static inline int foxfs_zone_finish(struct foxfs_block_group *block_group)
{
	return 0;
}

static inline bool foxfs_can_activate_zone(struct foxfs_fs_devices *fs_devices,
					   u64 flags)
{
	return true;
}

static inline int foxfs_zone_finish_endio(struct foxfs_fs_info *fs_info,
					   u64 logical, u64 length)
{
	return 0;
}

static inline void foxfs_schedule_zone_finish_bg(struct foxfs_block_group *bg,
						 struct extent_buffer *eb) { }

static inline void foxfs_clear_data_reloc_bg(struct foxfs_block_group *bg) { }

static inline void foxfs_zoned_reserve_data_reloc_bg(struct foxfs_fs_info *fs_info) { }

static inline void foxfs_free_zone_cache(struct foxfs_fs_info *fs_info) { }

static inline bool foxfs_zoned_should_reclaim(const struct foxfs_fs_info *fs_info)
{
	return false;
}

static inline void foxfs_zoned_release_data_reloc_bg(struct foxfs_fs_info *fs_info,
						     u64 logical, u64 length) { }

static inline int foxfs_zone_finish_one_bg(struct foxfs_fs_info *fs_info)
{
	return 1;
}

static inline int foxfs_zoned_activate_one_bg(struct foxfs_space_info *space_info,
					      bool do_finish)
{
	/* Consider all the block groups are active */
	return 0;
}

static inline void foxfs_check_active_zone_reservation(struct foxfs_fs_info *fs_info) { }

static inline int foxfs_reset_unused_block_groups(struct foxfs_space_info *space_info,
						  u64 num_bytes)
{
	return 0;
}

static inline int foxfs_show_zoned_stats(struct foxfs_fs_info *fs_info, struct seq_file *seq)
{
	return 0;
}

#endif

static inline bool foxfs_dev_is_sequential(struct foxfs_device *device, u64 pos)
{
	struct foxfs_zoned_device_info *zone_info = device->zone_info;

	if (!zone_info)
		return false;

	return test_bit(pos >> zone_info->zone_size_shift, zone_info->seq_zones);
}

static inline bool foxfs_dev_is_empty_zone(struct foxfs_device *device, u64 pos)
{
	struct foxfs_zoned_device_info *zone_info = device->zone_info;

	if (!zone_info)
		return true;

	return test_bit(pos >> zone_info->zone_size_shift, zone_info->empty_zones);
}

static inline void foxfs_dev_set_empty_zone_bit(struct foxfs_device *device,
						u64 pos, bool set)
{
	struct foxfs_zoned_device_info *zone_info = device->zone_info;
	unsigned int zno;

	if (!zone_info)
		return;

	zno = pos >> zone_info->zone_size_shift;
	if (set)
		set_bit(zno, zone_info->empty_zones);
	else
		clear_bit(zno, zone_info->empty_zones);
}

static inline void foxfs_dev_set_zone_empty(struct foxfs_device *device, u64 pos)
{
	foxfs_dev_set_empty_zone_bit(device, pos, true);
}

static inline void foxfs_dev_clear_zone_empty(struct foxfs_device *device, u64 pos)
{
	foxfs_dev_set_empty_zone_bit(device, pos, false);
}

static inline bool foxfs_check_device_zone_type(const struct foxfs_fs_info *fs_info,
						struct block_device *bdev)
{
	if (foxfs_is_zoned(fs_info)) {
		/*
		 * We can allow a regular device on a zoned filesystem, because
		 * we will emulate the zoned capabilities.
		 */
		if (!bdev_is_zoned(bdev))
			return true;

		return fs_info->zone_size ==
			(bdev_zone_sectors(bdev) << SECTOR_SHIFT);
	}

	/* Do not allow Host Managed zoned device. */
	return !bdev_is_zoned(bdev);
}

static inline bool foxfs_check_super_location(struct foxfs_device *device, u64 pos)
{
	/*
	 * On a non-zoned device, any address is OK. On a zoned device,
	 * non-SEQUENTIAL WRITE REQUIRED zones are capable.
	 */
	return device->zone_info == NULL || !foxfs_dev_is_sequential(device, pos);
}

static inline bool foxfs_can_zone_reset(struct foxfs_device *device,
					u64 physical, u64 length)
{
	u64 zone_size;

	if (!foxfs_dev_is_sequential(device, physical))
		return false;

	zone_size = device->zone_info->zone_size;
	if (!IS_ALIGNED(physical, zone_size) || !IS_ALIGNED(length, zone_size))
		return false;

	return true;
}

static inline void foxfs_zoned_meta_io_lock(struct foxfs_fs_info *fs_info)
{
	if (!foxfs_is_zoned(fs_info))
		return;
	mutex_lock(&fs_info->zoned_meta_io_lock);
}

static inline void foxfs_zoned_meta_io_unlock(struct foxfs_fs_info *fs_info)
{
	if (!foxfs_is_zoned(fs_info))
		return;
	mutex_unlock(&fs_info->zoned_meta_io_lock);
}

static inline void foxfs_clear_treelog_bg(struct foxfs_block_group *bg)
{
	struct foxfs_fs_info *fs_info = bg->fs_info;

	if (!foxfs_is_zoned(fs_info))
		return;

	spin_lock(&fs_info->treelog_bg_lock);
	if (fs_info->treelog_bg == bg->start)
		fs_info->treelog_bg = 0;
	spin_unlock(&fs_info->treelog_bg_lock);
}

static inline void foxfs_zoned_data_reloc_lock(struct foxfs_inode *inode)
{
	struct foxfs_root *root = inode->root;

	if (foxfs_is_data_reloc_root(root) && foxfs_is_zoned(root->fs_info))
		mutex_lock(&root->fs_info->zoned_data_reloc_io_lock);
}

static inline void foxfs_zoned_data_reloc_unlock(struct foxfs_inode *inode)
{
	struct foxfs_root *root = inode->root;

	if (foxfs_is_data_reloc_root(root) && foxfs_is_zoned(root->fs_info))
		mutex_unlock(&root->fs_info->zoned_data_reloc_io_lock);
}

static inline bool foxfs_zoned_bg_is_full(const struct foxfs_block_group *bg)
{
	ASSERT(foxfs_is_zoned(bg->fs_info));
	return (bg->alloc_offset == bg->zone_capacity);
}

#endif
