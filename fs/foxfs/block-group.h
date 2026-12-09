/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_BLOCK_GROUP_H
#define FOXFS_BLOCK_GROUP_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/refcount.h>
#include <linux/wait.h>
#include <linux/sizes.h>
#include <linux/rwsem.h>
#include <linux/rbtree.h>
#include <uapi/linux/foxfs_tree.h>
#include "free-space-cache.h"

struct foxfs_chunk_map;
struct foxfs_fs_info;
struct foxfs_inode;
struct foxfs_trans_handle;

enum foxfs_block_group_size_class {
	/* Unset */
	FOXFS_BG_SZ_NONE,
	/* 0 < size <= 128K */
	FOXFS_BG_SZ_SMALL,
	/* 128K < size <= 8M */
	FOXFS_BG_SZ_MEDIUM,
	/* 8M < size < BG_LENGTH */
	FOXFS_BG_SZ_LARGE,
};

/*
 * This describes the state of the block_group for async discard.  This is due
 * to the two pass nature of it where extent discarding is prioritized over
 * bitmap discarding.  FOXFS_DISCARD_RESET_CURSOR is set when we are resetting
 * between lists to prevent contention for discard state variables
 * (eg. discard_cursor).
 */
enum foxfs_discard_state {
	FOXFS_DISCARD_EXTENTS,
	FOXFS_DISCARD_BITMAPS,
	FOXFS_DISCARD_RESET_CURSOR,
	FOXFS_DISCARD_FULLY_REMAPPED,
};

/*
 * Control flags for do_chunk_alloc's force field CHUNK_ALLOC_NO_FORCE means to
 * only allocate a chunk if we really need one.
 *
 * CHUNK_ALLOC_LIMITED means to only try and allocate one if we have very few
 * chunks already allocated.  This is used as part of the clustering code to
 * help make sure we have a good pool of storage to cluster in, without filling
 * the FS with empty chunks
 *
 * CHUNK_ALLOC_FORCE means it must try to allocate one
 *
 * CHUNK_ALLOC_FORCE_FOR_EXTENT like CHUNK_ALLOC_FORCE but called from
 * find_free_extent() that also activates the zone
 */
enum foxfs_chunk_alloc_enum {
	CHUNK_ALLOC_NO_FORCE,
	CHUNK_ALLOC_LIMITED,
	CHUNK_ALLOC_FORCE,
	CHUNK_ALLOC_FORCE_FOR_EXTENT,
};

/* Block group flags set at runtime */
enum foxfs_block_group_flags {
	BLOCK_GROUP_FLAG_IREF,
	BLOCK_GROUP_FLAG_REMOVED,
	BLOCK_GROUP_FLAG_TO_COPY,
	BLOCK_GROUP_FLAG_RELOCATING_REPAIR,
	BLOCK_GROUP_FLAG_CHUNK_ITEM_INSERTED,
	BLOCK_GROUP_FLAG_ZONE_IS_ACTIVE,
	BLOCK_GROUP_FLAG_ZONED_DATA_RELOC,
	/* Does the block group need to be added to the free space tree? */
	BLOCK_GROUP_FLAG_NEEDS_FREE_SPACE,
	/* Set after we add a new block group to the free space tree. */
	BLOCK_GROUP_FLAG_FREE_SPACE_ADDED,
	/* Indicate that the block group is placed on a sequential zone */
	BLOCK_GROUP_FLAG_SEQUENTIAL_ZONE,
	/*
	 * Indicate that block group is in the list of new block groups of a
	 * transaction.
	 */
	BLOCK_GROUP_FLAG_NEW,
	BLOCK_GROUP_FLAG_FULLY_REMAPPED,
	BLOCK_GROUP_FLAG_STRIPE_REMOVAL_PENDING,
};

enum foxfs_caching_type {
	FOXFS_CACHE_NO,
	FOXFS_CACHE_STARTED,
	FOXFS_CACHE_FINISHED,
	FOXFS_CACHE_ERROR,
};

struct foxfs_caching_control {
	struct list_head list;
	struct mutex mutex;
	wait_queue_head_t wait;
	struct foxfs_work work;
	struct foxfs_block_group *block_group;
	/* Track progress of caching during allocation. */
	atomic_t progress;
	refcount_t count;
};

/* Once caching_thread() finds this much free space, it will wake up waiters. */
#define CACHING_CTL_WAKE_UP SZ_2M

struct foxfs_block_group {
	struct foxfs_fs_info *fs_info;
	struct foxfs_inode *inode;
	spinlock_t lock;
	unsigned int ro;
	u64 start;
	u64 length;
	u64 pinned;
	u64 reserved;
	u64 used;
	u64 delalloc_bytes;
	u64 bytes_super;
	u64 flags;
	u64 global_root_id;
	u64 remap_bytes;
	u32 identity_remap_count;
	/* The last committed identity_remap_count value of this block group. */
	u32 last_identity_remap_count;
	/*
	 * The last committed used bytes of this block group, if the above @used
	 * is still the same as @last_used, we don't need to update block
	 * group item of this block group.
	 */
	u64 last_used;
	/* The last committed remap_bytes value of this block group. */
	u64 last_remap_bytes;
	/* The last committed flags value for this block group. */
	u64 last_flags;

	/*
	 * If the free space extent count exceeds this number, convert the block
	 * group to bitmaps.
	 */
	u32 bitmap_high_thresh;

	/*
	 * If the free space extent count drops below this number, convert the
	 * block group back to extents.
	 */
	u32 bitmap_low_thresh;

	/*
	 * It is just used for the delayed data space allocation because
	 * only the data space allocation and the relative metadata update
	 * can be done cross the transaction.
	 */
	struct rw_semaphore data_rwsem;

	/* For raid56, this is a full stripe, without parity */
	unsigned long full_stripe_len;
	unsigned long runtime_flags;

	/* Cache tracking stuff */
	enum foxfs_caching_type cached;
	struct foxfs_caching_control *caching_ctl;

	struct foxfs_space_info *space_info;

	/* Free space cache stuff */
	struct foxfs_free_space_ctl *free_space_ctl;

	/* Block group cache stuff */
	struct rb_node cache_node;

	/* For block groups in the same raid type */
	struct list_head list;

	refcount_t refs;

	/*
	 * When non-zero it means the block group's logical address and its
	 * device extents can not be reused for future block group allocations
	 * until the counter goes down to 0. This is to prevent them from being
	 * reused while some task is still using the block group after it was
	 * deleted - we want to make sure they can only be reused for new block
	 * groups after that task is done with the deleted block group.
	 */
	atomic_t frozen;

	/*
	 * List of struct foxfs_free_clusters for this block group.
	 * Today it will only have one thing on it, but that may change
	 */
	struct list_head cluster_list;

	/*
	 * Used for several lists:
	 *
	 * 1) struct foxfs_fs_info::unused_bgs
	 * 2) struct foxfs_fs_info::reclaim_bgs
	 * 3) struct foxfs_transaction::deleted_bgs
	 * 4) struct foxfs_trans_handle::new_bgs
	 */
	struct list_head bg_list;

	/* For read-only block groups */
	struct list_head ro_list;

	/* For discard operations */
	struct list_head discard_list;
	int discard_index;
	enum foxfs_discard_state discard_state;
	u64 discard_eligible_time;
	u64 discard_cursor;

	/* For dirty block groups */
	struct list_head dirty_list;

	/*
	 * Incremented when doing extent allocations and holding a read lock
	 * on the space_info's groups_sem semaphore.
	 * Decremented when an ordered extent that represents an IO against this
	 * block group's range is created (after it's added to its inode's
	 * root's list of ordered extents) or immediately after the allocation
	 * if it's a metadata extent or fallocate extent (for these cases we
	 * don't create ordered extents).
	 */
	atomic_t reservations;

	/*
	 * Incremented while holding the spinlock *lock* by a task checking if
	 * it can perform a nocow write (incremented if the value for the *ro*
	 * field is 0). Decremented by such tasks once they create an ordered
	 * extent or before that if some error happens before reaching that step.
	 * This is to prevent races between block group relocation and nocow
	 * writes through direct IO.
	 */
	atomic_t nocow_writers;

	/* Lock for free space tree operations. */
	struct mutex free_space_lock;

	/* Protected by @free_space_lock. */
	bool using_free_space_bitmaps;
	/* Protected by @free_space_lock. */
	bool using_free_space_bitmaps_cached;

	enum foxfs_block_group_size_class size_class:8;

	/* If set, this blockgroup is not used for allocation between two reclaim sweeps. */
	bool reclaim_mark;

	/*
	 * Number of extents in this block group used for swap files.
	 * All accesses protected by the spinlock 'lock'.
	 */
	int swap_extents;

	/*
	 * Allocation offset for the block group to implement sequential
	 * allocation. This is used only on a zoned filesystem.
	 */
	u64 alloc_offset;
	u64 zone_unusable;
	u64 zone_capacity;
	u64 meta_write_pointer;
	struct foxfs_chunk_map *physical_map;
	struct list_head active_bg_list;
	struct work_struct zone_finish_work;
	struct extent_buffer *last_eb;
};

static inline u64 foxfs_block_group_end(const struct foxfs_block_group *block_group)
{
	return (block_group->start + block_group->length);
}

static inline bool foxfs_is_block_group_used(const struct foxfs_block_group *bg)
{
	lockdep_assert_held(&bg->lock);

	return (bg->used > 0 || bg->reserved > 0 || bg->pinned > 0 ||
		bg->remap_bytes > 0);
}

static inline bool foxfs_is_block_group_data_only(const struct foxfs_block_group *block_group)
{
	/*
	 * In mixed mode the fragmentation is expected to be high, lowering the
	 * efficiency, so only proper data block groups are considered.
	 */
	return (block_group->flags & FOXFS_BLOCK_GROUP_DATA) &&
	       !(block_group->flags & FOXFS_BLOCK_GROUP_METADATA);
}

static inline u64 foxfs_block_group_available_space(const struct foxfs_block_group *bg)
{
	lockdep_assert_held(&bg->lock);

	return (bg->length - bg->used - bg->pinned - bg->reserved -
		bg->bytes_super - bg->zone_unusable);
}

#ifdef CONFIG_FOXFS_DEBUG
int foxfs_should_fragment_free_space(const struct foxfs_block_group *block_group);
#endif

int __init foxfs_init_block_group(void);
void __cold foxfs_exit_block_group(void);

struct foxfs_block_group *foxfs_lookup_first_block_group(
		struct foxfs_fs_info *info, u64 bytenr);
struct foxfs_block_group *foxfs_lookup_block_group(
		struct foxfs_fs_info *info, u64 bytenr);
struct foxfs_block_group *foxfs_next_block_group(
		struct foxfs_block_group *cache);
void foxfs_get_block_group(struct foxfs_block_group *cache);
void foxfs_put_block_group(struct foxfs_block_group *cache);
void foxfs_dec_block_group_reservations(struct foxfs_fs_info *fs_info,
					const u64 start);
void foxfs_wait_block_group_reservations(struct foxfs_block_group *bg);
struct foxfs_block_group *foxfs_inc_nocow_writers(struct foxfs_fs_info *fs_info,
						  u64 bytenr);
void foxfs_dec_nocow_writers(struct foxfs_block_group *bg);
void foxfs_wait_nocow_writers(struct foxfs_block_group *bg);
void foxfs_wait_block_group_cache_progress(struct foxfs_block_group *cache,
				           u64 num_bytes);
int foxfs_cache_block_group(struct foxfs_block_group *cache, bool wait);
struct foxfs_caching_control *foxfs_get_caching_control(
		struct foxfs_block_group *cache);
int foxfs_add_new_free_space(struct foxfs_block_group *block_group,
			     u64 start, u64 end, u64 *total_added_ret);
struct foxfs_trans_handle *foxfs_start_trans_remove_block_group(
				struct foxfs_fs_info *fs_info,
				const u64 chunk_offset);
void foxfs_remove_bg_from_sinfo(struct foxfs_block_group *bg);
int foxfs_remove_block_group(struct foxfs_trans_handle *trans,
			     struct foxfs_chunk_map *map);
void foxfs_delete_unused_bgs(struct foxfs_fs_info *fs_info);
void foxfs_mark_bg_unused(struct foxfs_block_group *bg);
void foxfs_reclaim_block_groups(struct foxfs_fs_info *fs_info, unsigned int limit);
void foxfs_reclaim_bgs_work(struct work_struct *work);
void foxfs_reclaim_bgs(struct foxfs_fs_info *fs_info);
void foxfs_mark_bg_to_reclaim(struct foxfs_block_group *bg);
int foxfs_read_block_groups(struct foxfs_fs_info *info);
struct foxfs_block_group *foxfs_make_block_group(struct foxfs_trans_handle *trans,
						 struct foxfs_space_info *space_info,
						 u64 type, u64 chunk_offset, u64 size);
void foxfs_create_pending_block_groups(struct foxfs_trans_handle *trans);
int foxfs_inc_block_group_ro(struct foxfs_block_group *cache,
			     bool do_chunk_alloc);
void foxfs_dec_block_group_ro(struct foxfs_block_group *cache);
int foxfs_start_dirty_block_groups(struct foxfs_trans_handle *trans);
int foxfs_write_dirty_block_groups(struct foxfs_trans_handle *trans);
int foxfs_update_block_group(struct foxfs_trans_handle *trans,
			     u64 bytenr, u64 num_bytes, bool alloc);
int foxfs_add_reserved_bytes(struct foxfs_block_group *cache,
			     u64 ram_bytes, u64 num_bytes, bool delalloc,
			     bool force_wrong_size_class);
void foxfs_free_reserved_bytes(struct foxfs_block_group *cache, u64 num_bytes,
			       bool is_delalloc);
int foxfs_chunk_alloc(struct foxfs_trans_handle *trans,
		      struct foxfs_space_info *space_info, u64 flags,
		      enum foxfs_chunk_alloc_enum force);
int foxfs_force_chunk_alloc(struct foxfs_trans_handle *trans, u64 type);
void check_system_chunk(struct foxfs_trans_handle *trans, const u64 type);
void foxfs_reserve_chunk_metadata(struct foxfs_trans_handle *trans,
				  bool is_item_insertion);
u64 foxfs_get_alloc_profile(struct foxfs_fs_info *fs_info, u64 orig_flags);
void foxfs_put_block_group_cache(struct foxfs_fs_info *info);
int foxfs_free_block_groups(struct foxfs_fs_info *info);
int foxfs_rmap_block(struct foxfs_fs_info *fs_info, u64 chunk_start,
		     u64 physical, u64 **logical, int *naddrs, int *stripe_len);

static inline u64 foxfs_data_alloc_profile(struct foxfs_fs_info *fs_info)
{
	return foxfs_get_alloc_profile(fs_info, FOXFS_BLOCK_GROUP_DATA);
}

static inline u64 foxfs_metadata_alloc_profile(struct foxfs_fs_info *fs_info)
{
	return foxfs_get_alloc_profile(fs_info, FOXFS_BLOCK_GROUP_METADATA);
}

static inline u64 foxfs_system_alloc_profile(struct foxfs_fs_info *fs_info)
{
	return foxfs_get_alloc_profile(fs_info, FOXFS_BLOCK_GROUP_SYSTEM);
}

static inline int foxfs_block_group_done(const struct foxfs_block_group *cache)
{
	smp_mb();
	return cache->cached == FOXFS_CACHE_FINISHED ||
		cache->cached == FOXFS_CACHE_ERROR;
}

void foxfs_freeze_block_group(struct foxfs_block_group *cache);
void foxfs_unfreeze_block_group(struct foxfs_block_group *cache);

bool foxfs_inc_block_group_swap_extents(struct foxfs_block_group *bg);
void foxfs_dec_block_group_swap_extents(struct foxfs_block_group *bg, int amount);

enum foxfs_block_group_size_class foxfs_calc_block_group_size_class(u64 size);
int foxfs_use_block_group_size_class(struct foxfs_block_group *bg,
				     enum foxfs_block_group_size_class size_class,
				     bool force_wrong_size_class);
bool foxfs_block_group_should_use_size_class(const struct foxfs_block_group *bg);
void foxfs_mark_bg_fully_remapped(struct foxfs_block_group *bg,
				  struct foxfs_trans_handle *trans);
int foxfs_populate_fully_remapped_bgs_list(struct foxfs_fs_info *fs_info);

#endif /* FOXFS_BLOCK_GROUP_H */
