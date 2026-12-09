/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_BLOCK_RSV_H
#define FOXFS_BLOCK_RSV_H

#include <linux/types.h>
#include <linux/compiler.h>
#include <linux/spinlock.h>

struct foxfs_trans_handle;
struct foxfs_root;
struct foxfs_space_info;
struct foxfs_block_rsv;
struct foxfs_fs_info;
enum foxfs_reserve_flush_enum;

/*
 * Types of block reserves
 */
enum foxfs_rsv_type {
	FOXFS_BLOCK_RSV_GLOBAL,
	FOXFS_BLOCK_RSV_DELALLOC,
	FOXFS_BLOCK_RSV_TRANS,
	FOXFS_BLOCK_RSV_CHUNK,
	FOXFS_BLOCK_RSV_REMAP,
	FOXFS_BLOCK_RSV_DELOPS,
	FOXFS_BLOCK_RSV_DELREFS,
	FOXFS_BLOCK_RSV_TREELOG,
	FOXFS_BLOCK_RSV_EMPTY,
	FOXFS_BLOCK_RSV_TEMP,
};

struct foxfs_block_rsv {
	u64 size;
	u64 reserved;
	struct foxfs_space_info *space_info;
	spinlock_t lock;
	bool full;
	bool failfast;
	/* Block reserve type, one of FOXFS_BLOCK_RSV_* */
	enum foxfs_rsv_type type:8;

	/*
	 * Qgroup equivalent for @size @reserved
	 *
	 * Unlike normal @size/@reserved for inode rsv, qgroup doesn't care
	 * about things like csum size nor how many tree blocks it will need to
	 * reserve.
	 *
	 * Qgroup cares more about net change of the extent usage.
	 *
	 * So for one newly inserted file extent, in worst case it will cause
	 * leaf split and level increase, nodesize for each file extent is
	 * already too much.
	 *
	 * In short, qgroup_size/reserved is the upper limit of possible needed
	 * qgroup metadata reservation.
	 */
	u64 qgroup_rsv_size;
	u64 qgroup_rsv_reserved;
};

void foxfs_init_block_rsv(struct foxfs_block_rsv *rsv, enum foxfs_rsv_type type);
void foxfs_init_root_block_rsv(struct foxfs_root *root);
struct foxfs_block_rsv *foxfs_alloc_block_rsv(struct foxfs_fs_info *fs_info,
					      enum foxfs_rsv_type type);
void foxfs_init_metadata_block_rsv(struct foxfs_fs_info *fs_info,
				   struct foxfs_block_rsv *rsv,
				   enum foxfs_rsv_type type);
void foxfs_free_block_rsv(struct foxfs_fs_info *fs_info,
			  struct foxfs_block_rsv *rsv);
int foxfs_block_rsv_add(struct foxfs_block_rsv *block_rsv, u64 num_bytes,
			enum foxfs_reserve_flush_enum flush);
int foxfs_block_rsv_check(struct foxfs_block_rsv *block_rsv, int min_percent);
int foxfs_block_rsv_refill(struct foxfs_block_rsv *block_rsv, u64 num_bytes,
			   enum foxfs_reserve_flush_enum flush);
int foxfs_block_rsv_migrate(struct foxfs_block_rsv *src_rsv,
			    struct foxfs_block_rsv *dst_rsv, u64 num_bytes,
			    bool update_size);
int foxfs_block_rsv_use_bytes(struct foxfs_block_rsv *block_rsv, u64 num_bytes);
void foxfs_block_rsv_add_bytes(struct foxfs_block_rsv *block_rsv,
			       u64 num_bytes, bool update_size);
u64 foxfs_block_rsv_release(struct foxfs_fs_info *fs_info,
			      struct foxfs_block_rsv *block_rsv,
			      u64 num_bytes, u64 *qgroup_to_release);
void foxfs_update_global_block_rsv(struct foxfs_fs_info *fs_info);
void foxfs_init_global_block_rsv(struct foxfs_fs_info *fs_info);
void foxfs_release_global_block_rsv(struct foxfs_fs_info *fs_info);
struct foxfs_block_rsv *foxfs_use_block_rsv(struct foxfs_trans_handle *trans,
					    struct foxfs_root *root,
					    u32 blocksize);
int foxfs_check_trunc_cache_free_space(const struct foxfs_fs_info *fs_info,
				       struct foxfs_block_rsv *rsv);
static inline void foxfs_unuse_block_rsv(struct foxfs_fs_info *fs_info,
					 struct foxfs_block_rsv *block_rsv,
					 u32 blocksize)
{
	foxfs_block_rsv_add_bytes(block_rsv, blocksize, false);
	foxfs_block_rsv_release(fs_info, block_rsv, 0, NULL);
}

/*
 * Fast path to check if the reserve is full, may be carefully used outside of
 * locks.
 */
static inline bool foxfs_block_rsv_full(const struct foxfs_block_rsv *rsv)
{
	return data_race(rsv->full);
}

/*
 * Get the reserved mount of a block reserve in a context where getting a stale
 * value is acceptable, instead of accessing it directly and trigger data race
 * warning from KCSAN.
 */
static inline u64 foxfs_block_rsv_reserved(struct foxfs_block_rsv *rsv)
{
	u64 ret;

	spin_lock(&rsv->lock);
	ret = rsv->reserved;
	spin_unlock(&rsv->lock);

	return ret;
}

/*
 * Get the size of a block reserve in a context where getting a stale value is
 * acceptable, instead of accessing it directly and trigger data race warning
 * from KCSAN.
 */
static inline u64 foxfs_block_rsv_size(struct foxfs_block_rsv *rsv)
{
	u64 ret;

	spin_lock(&rsv->lock);
	ret = rsv->size;
	spin_unlock(&rsv->lock);

	return ret;
}

#endif /* FOXFS_BLOCK_RSV_H */
