// SPDX-License-Identifier: GPL-2.0
/*
 *  fs/lfoxfs/mballoc.h
 *
 *  Written by: Alex Tomas <alex@clusterfs.com>
 *
 */
#ifndef _LFOXFS_MBALLOC_H
#define _LFOXFS_MBALLOC_H

#include <linux/time.h>
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/quotaops.h>
#include <linux/buffer_head.h>
#include <linux/module.h>
#include <linux/swap.h>
#include <linux/proc_fs.h>
#include <linux/pagemap.h>
#include <linux/seq_file.h>
#include <linux/blkdev.h>
#include <linux/mutex.h>
#include "lfoxfs_jbd2.h"
#include "lfoxfs.h"

/*
 * mb_debug() dynamic printk msgs could be used to debug mballoc code.
 */
#ifdef CONFIG_LFOXFS_DEBUG
#define mb_debug(sb, fmt, ...)						\
	pr_debug("[%s/%d] LFOXFS-fs (%s): (%s, %d): %s: " fmt,		\
		current->comm, task_pid_nr(current), sb->s_id,		\
	       __FILE__, __LINE__, __func__, ##__VA_ARGS__)
#else
#define mb_debug(sb, fmt, ...)	no_printk(fmt, ##__VA_ARGS__)
#endif

#define LFOXFS_MB_HISTORY_ALLOC		1	/* allocation */
#define LFOXFS_MB_HISTORY_PREALLOC	2	/* preallocated blocks used */

/*
 * How long mballoc can look for a best extent (in found extents)
 */
#define MB_DEFAULT_MAX_TO_SCAN		200

/*
 * How long mballoc must look for a best extent
 */
#define MB_DEFAULT_MIN_TO_SCAN		10

/*
 * with 's_mb_stats' allocator will collect stats that will be
 * shown at umount. The collecting costs though!
 */
#define MB_DEFAULT_STATS		0

/*
 * files smaller than MB_DEFAULT_STREAM_THRESHOLD are served
 * by the stream allocator, which purpose is to pack requests
 * as close each to other as possible to produce smooth I/O traffic
 * We use locality group prealloc space for stream request.
 * We can tune the same via /proc/fs/lfoxfs/<partition>/stream_req
 */
#define MB_DEFAULT_STREAM_THRESHOLD	16	/* 64K */

/*
 * for which requests use 2^N search using buddies
 */
#define MB_DEFAULT_ORDER2_REQS		2

/*
 * default group prealloc size 512 blocks
 */
#define MB_DEFAULT_GROUP_PREALLOC	512

/*
 * Number of groups to search linearly before performing group scanning
 * optimization.
 */
#define MB_DEFAULT_LINEAR_LIMIT		4

/*
 * Minimum number of groups that should be present in the file system to perform
 * group scanning optimizations.
 */
#define MB_DEFAULT_LINEAR_SCAN_THRESHOLD	16

/*
 * The maximum order up to which CR_BEST_AVAIL_LEN can trim a particular
 * allocation request. Example, if we have an order 7 request and max trim order
 * of 3, we can trim this request up to order 4.
 */
#define MB_DEFAULT_BEST_AVAIL_TRIM_ORDER	3

/*
 * Number of valid buddy orders
 */
#define MB_NUM_ORDERS(sb)		((sb)->s_blocksize_bits + 2)

struct lfoxfs_free_data {
	/* this links the free block information from sb_info */
	struct list_head		efd_list;

	/* this links the free block information from group_info */
	struct rb_node			efd_node;

	/* group which free block extent belongs */
	lfoxfs_group_t			efd_group;

	/* free block extent */
	lfoxfs_grpblk_t			efd_start_cluster;
	lfoxfs_grpblk_t			efd_count;

	/* transaction which freed this extent */
	tid_t				efd_tid;
};

struct lfoxfs_prealloc_space {
	union {
		struct rb_node	inode_node;		/* for inode PA rbtree */
		struct list_head	lg_list;	/* for lg PAs */
	} pa_node;
	struct list_head	pa_group_list;
	union {
		struct list_head pa_tmp_list;
		struct rcu_head	pa_rcu;
	} u;
	spinlock_t		pa_lock;
	atomic_t		pa_count;
	unsigned		pa_deleted;
	lfoxfs_fsblk_t		pa_pstart;	/* phys. block */
	lfoxfs_lblk_t		pa_lstart;	/* log. block */
	lfoxfs_grpblk_t		pa_len;		/* len of preallocated chunk */
	lfoxfs_grpblk_t		pa_free;	/* how many blocks are free */
	unsigned short		pa_type;	/* pa type. inode or group */
	union {
		rwlock_t		*inode_lock;	/* locks the rbtree holding this PA */
		spinlock_t		*lg_lock;	/* locks the lg list holding this PA */
	} pa_node_lock;
	struct inode		*pa_inode;	/* used to get the inode during group discard */
};

enum {
	MB_INODE_PA = 0,
	MB_GROUP_PA = 1
};

struct lfoxfs_free_extent {
	lfoxfs_lblk_t fe_logical;
	lfoxfs_grpblk_t fe_start;	/* In cluster units */
	lfoxfs_group_t fe_group;
	lfoxfs_grpblk_t fe_len;	/* In cluster units */
};

/*
 * Locality group:
 *   we try to group all related changes together
 *   so that writeback can flush/allocate them together as well
 *   Size of lg_prealloc_list hash is determined by MB_DEFAULT_GROUP_PREALLOC
 *   (512). We store prealloc space into the hash based on the pa_free blocks
 *   order value.ie, fls(pa_free)-1;
 */
#define PREALLOC_TB_SIZE 10
struct lfoxfs_locality_group {
	/* for allocator */
	/* to serialize allocates */
	struct mutex		lg_mutex;
	/* list of preallocations */
	struct list_head	lg_prealloc_list[PREALLOC_TB_SIZE];
	spinlock_t		lg_prealloc_lock;
};

struct lfoxfs_allocation_context {
	struct inode *ac_inode;
	struct super_block *ac_sb;

	/* original request */
	struct lfoxfs_free_extent ac_o_ex;

	/* goal request (normalized ac_o_ex) */
	struct lfoxfs_free_extent ac_g_ex;

	/* the best found extent */
	struct lfoxfs_free_extent ac_b_ex;

	/* copy of the best found extent taken before preallocation efforts */
	struct lfoxfs_free_extent ac_f_ex;

	/*
	 * goal len can change in CR_BEST_AVAIL_LEN, so save the original len.
	 * This is used while adjusting the PA window and for accounting.
	 */
	lfoxfs_grpblk_t	ac_orig_goal_len;

	lfoxfs_group_t ac_prefetch_grp;
	unsigned int ac_prefetch_ios;
	unsigned int ac_prefetch_nr;

	int ac_first_err;

	__u32 ac_flags;		/* allocation hints */
	__u16 ac_groups_scanned;
	__u16 ac_found;
	__u16 ac_cX_found[LFOXFS_MB_NUM_CRS];
	__u16 ac_tail;
	__u16 ac_buddy;
	__u8 ac_status;
	__u8 ac_criteria;
	__u8 ac_2order;		/* if request is to allocate 2^N blocks and
				 * N > 0, the field stores N, otherwise 0 */
	__u8 ac_op;		/* operation, for history only */

	struct lfoxfs_buddy *ac_e4b;
	struct folio *ac_bitmap_folio;
	struct folio *ac_buddy_folio;
	struct lfoxfs_prealloc_space *ac_pa;
	struct lfoxfs_locality_group *ac_lg;
};

#define AC_STATUS_CONTINUE	1
#define AC_STATUS_FOUND		2
#define AC_STATUS_BREAK		3

struct lfoxfs_buddy {
	struct folio *bd_buddy_folio;
	void *bd_buddy;
	struct folio *bd_bitmap_folio;
	void *bd_bitmap;
	struct lfoxfs_group_info *bd_info;
	struct super_block *bd_sb;
	__u16 bd_blkbits;
	lfoxfs_group_t bd_group;
};

static inline lfoxfs_fsblk_t lfoxfs_grp_offs_to_block(struct super_block *sb,
					struct lfoxfs_free_extent *fex)
{
	return lfoxfs_group_first_block_no(sb, fex->fe_group) +
		(fex->fe_start << LFOXFS_SB(sb)->s_cluster_bits);
}

static inline loff_t extent_logical_end(struct lfoxfs_sb_info *sbi,
					struct lfoxfs_free_extent *fex)
{
	/* Use loff_t to avoid end exceeding lfoxfs_lblk_t max. */
	return (loff_t)fex->fe_logical + LFOXFS_C2B(sbi, fex->fe_len);
}

static inline loff_t pa_logical_end(struct lfoxfs_sb_info *sbi,
				    struct lfoxfs_prealloc_space *pa)
{
	/* Use loff_t to avoid end exceeding lfoxfs_lblk_t max. */
	return (loff_t)pa->pa_lstart + LFOXFS_C2B(sbi, pa->pa_len);
}

typedef int (*lfoxfs_mballoc_query_range_fn)(
	struct super_block		*sb,
	lfoxfs_group_t			agno,
	lfoxfs_grpblk_t			start,
	lfoxfs_grpblk_t			len,
	void				*priv);

int
lfoxfs_mballoc_query_range(
	struct super_block		*sb,
	lfoxfs_group_t			agno,
	lfoxfs_grpblk_t			start,
	lfoxfs_grpblk_t			end,
	lfoxfs_mballoc_query_range_fn	meta_formatter,
	lfoxfs_mballoc_query_range_fn	formatter,
	void				*priv);

extern int lfoxfs_mb_mark_context(handle_t *handle,
		struct super_block *sb, bool state,
		lfoxfs_group_t group, lfoxfs_grpblk_t blkoff,
		lfoxfs_grpblk_t len, int flags,
		lfoxfs_grpblk_t *ret_changed);
extern int lfoxfs_issue_discard(struct super_block *sb,
		lfoxfs_group_t block_group, lfoxfs_grpblk_t cluster, int count);
#if IS_ENABLED(CONFIG_LFOXFS_KUNIT_TESTS)
extern void mb_clear_bits_test(void *bm, int cur, int len);
extern lfoxfs_fsblk_t
lfoxfs_mb_new_blocks_simple_test(struct lfoxfs_allocation_request *ar,
			       int *errp);
extern int mb_find_next_zero_bit_test(void *addr, int max, int start);
extern int mb_find_next_bit_test(void *addr, int max, int start);
extern void mb_clear_bit_test(int bit, void *addr);
extern void mb_set_bit_test(int bit, void *addr);
extern int mb_test_bit_test(int bit, void *addr);
extern int mb_test_and_clear_bits_test(void *bm, int cur, int len);
extern void *mb_find_buddy_test(struct lfoxfs_buddy *e4b, int order, int *max);
extern int mb_find_order_for_block_test(struct lfoxfs_buddy *e4b, int block);
extern int mb_find_extent_test(struct lfoxfs_buddy *e4b, int block, int needed,
			       struct lfoxfs_free_extent *ex);
extern int mb_avg_fragment_size_order_test(struct super_block *sb,
					   lfoxfs_grpblk_t len);
extern void mb_update_avg_fragment_size_test(struct super_block *sb,
					     struct lfoxfs_group_info *grp);
extern void mb_set_largest_free_order_test(struct super_block *sb,
					   struct lfoxfs_group_info *grp);
extern bool lfoxfs_mb_good_group_test(struct lfoxfs_allocation_context *ac,
				    lfoxfs_group_t group, enum criteria cr);
extern int lfoxfs_mb_good_group_nolock_test(struct lfoxfs_allocation_context *ac,
					  lfoxfs_group_t group, enum criteria cr);
extern int lfoxfs_mb_find_by_goal_test(struct lfoxfs_allocation_context *ac,
				     struct lfoxfs_buddy *e4b);
extern void lfoxfs_mb_simple_scan_group_test(struct lfoxfs_allocation_context *ac,
					   struct lfoxfs_buddy *e4b);
extern void lfoxfs_mb_scan_aligned_test(struct lfoxfs_allocation_context *ac,
				      struct lfoxfs_buddy *e4b);
extern void lfoxfs_mb_complex_scan_group_test(struct lfoxfs_allocation_context *ac,
					    struct lfoxfs_buddy *e4b);
extern void lfoxfs_mb_try_best_found_test(struct lfoxfs_allocation_context *ac,
					struct lfoxfs_buddy *e4b);
extern int lfoxfs_mb_regular_allocator_test(struct lfoxfs_allocation_context *ac);
extern void lfoxfs_mb_initialize_context_test(struct lfoxfs_allocation_context *ac,
					    struct lfoxfs_allocation_request *ar);
extern void lfoxfs_mb_normalize_request_test(struct lfoxfs_allocation_context *ac,
					   struct lfoxfs_allocation_request *ar);
extern void lfoxfs_mb_new_preallocation_test(struct lfoxfs_allocation_context *ac);
extern void lfoxfs_mb_release_context_test(struct lfoxfs_allocation_context *ac);
extern int lfoxfs_mb_pa_alloc_test(struct lfoxfs_allocation_context *ac);
extern void lfoxfs_mb_generate_from_pa_test(struct super_block *sb, void *bitmap,
					  lfoxfs_group_t group);
extern int lfoxfs_mb_discard_preallocations_test(struct super_block *sb,
					       int needed);
extern int
lfoxfs_mb_mark_diskspace_used_test(struct lfoxfs_allocation_context *ac,
				 handle_t *handle);
extern int mb_mark_used_test(struct lfoxfs_buddy *e4b,
			     struct lfoxfs_free_extent *ex);
extern void lfoxfs_mb_generate_buddy_test(struct super_block *sb,
		void *buddy, void *bitmap, lfoxfs_group_t group,
		struct lfoxfs_group_info *grp);
extern int lfoxfs_mb_load_buddy_test(struct super_block *sb,
		lfoxfs_group_t group, struct lfoxfs_buddy *e4b);
extern void lfoxfs_mb_unload_buddy_test(struct lfoxfs_buddy *e4b);
extern void mb_free_blocks_test(struct inode *inode,
		struct lfoxfs_buddy *e4b, int first, int count);
extern void lfoxfs_free_blocks_simple_test(struct inode *inode,
		lfoxfs_fsblk_t block, unsigned long count);
#endif
#endif
