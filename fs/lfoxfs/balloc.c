// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/lfoxfs/balloc.c
 *
 * Copyright (C) 1992, 1993, 1994, 1995
 * Remy Card (card@masi.ibp.fr)
 * Laboratoire MASI - Institut Blaise Pascal
 * Universite Pierre et Marie Curie (Paris VI)
 *
 *  Enhanced block allocation by Stephen Tweedie (sct@redhat.com), 1993
 *  Big-endian to little-endian byte-swapping/bitmaps by
 *        David S. Miller (davem@caip.rutgers.edu), 1995
 */

#include <linux/time.h>
#include <linux/capability.h>
#include <linux/fs.h>
#include <linux/quotaops.h>
#include <linux/buffer_head.h>
#include "lfoxfs.h"
#include "lfoxfs_jbd2.h"
#include "mballoc.h"

#include <trace/events/lfoxfs.h>
#include <kunit/static_stub.h>

static unsigned lfoxfs_num_base_meta_clusters(struct super_block *sb,
					    lfoxfs_group_t block_group);
/*
 * balloc.c contains the blocks allocation and deallocation routines
 */

/*
 * Calculate block group number for a given block number
 */
lfoxfs_group_t lfoxfs_get_group_number(struct super_block *sb,
				   lfoxfs_fsblk_t block)
{
	lfoxfs_group_t group;

	if (test_opt2(sb, STD_GROUP_SIZE))
		group = (block -
			 le32_to_cpu(LFOXFS_SB(sb)->s_es->s_first_data_block)) >>
			(LFOXFS_BLOCK_SIZE_BITS(sb) + LFOXFS_CLUSTER_BITS(sb) + 3);
	else
		lfoxfs_get_group_no_and_offset(sb, block, &group, NULL);
	return group;
}

/*
 * Calculate the block group number and offset into the block/cluster
 * allocation bitmap, given a block number
 */
void lfoxfs_get_group_no_and_offset(struct super_block *sb, lfoxfs_fsblk_t blocknr,
		lfoxfs_group_t *blockgrpp, lfoxfs_grpblk_t *offsetp)
{
	struct lfoxfs_super_block *es = LFOXFS_SB(sb)->s_es;
	lfoxfs_grpblk_t offset;

	blocknr = blocknr - le32_to_cpu(es->s_first_data_block);
	offset = do_div(blocknr, LFOXFS_BLOCKS_PER_GROUP(sb)) >>
		LFOXFS_SB(sb)->s_cluster_bits;
	if (offsetp)
		*offsetp = offset;
	if (blockgrpp)
		*blockgrpp = blocknr;

}

/*
 * Check whether the 'block' lives within the 'block_group'. Returns 1 if so
 * and 0 otherwise.
 */
static inline int lfoxfs_block_in_group(struct super_block *sb,
				      lfoxfs_fsblk_t block,
				      lfoxfs_group_t block_group)
{
	lfoxfs_group_t actual_group;

	actual_group = lfoxfs_get_group_number(sb, block);
	return (actual_group == block_group) ? 1 : 0;
}

/*
 * Return the number of clusters used for file system metadata; this
 * represents the overhead needed by the file system.
 */
static unsigned lfoxfs_num_overhead_clusters(struct super_block *sb,
					   lfoxfs_group_t block_group,
					   struct lfoxfs_group_desc *gdp)
{
	unsigned base_clusters, num_clusters;
	int block_cluster = -1, inode_cluster;
	int itbl_cluster_start = -1, itbl_cluster_end = -1;
	lfoxfs_fsblk_t start = lfoxfs_group_first_block_no(sb, block_group);
	lfoxfs_fsblk_t end = start + LFOXFS_BLOCKS_PER_GROUP(sb) - 1;
	lfoxfs_fsblk_t itbl_blk_start, itbl_blk_end;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);

	/* This is the number of clusters used by the superblock,
	 * block group descriptors, and reserved block group
	 * descriptor blocks */
	base_clusters = lfoxfs_num_base_meta_clusters(sb, block_group);
	num_clusters = base_clusters;

	/*
	 * Account and record inode table clusters if any cluster
	 * is in the block group, or inode table cluster range is
	 * [-1, -1] and won't overlap with block/inode bitmap cluster
	 * accounted below.
	 */
	itbl_blk_start = lfoxfs_inode_table(sb, gdp);
	itbl_blk_end = itbl_blk_start + sbi->s_itb_per_group - 1;
	if (itbl_blk_start <= end && itbl_blk_end >= start) {
		itbl_blk_start = max(itbl_blk_start, start);
		itbl_blk_end = min(itbl_blk_end, end);

		itbl_cluster_start = LFOXFS_B2C(sbi, itbl_blk_start - start);
		itbl_cluster_end = LFOXFS_B2C(sbi, itbl_blk_end - start);

		num_clusters += itbl_cluster_end - itbl_cluster_start + 1;
		/* check if border cluster is overlapped */
		if (itbl_cluster_start == base_clusters - 1)
			num_clusters--;
	}

	/*
	 * For the allocation bitmaps, we first need to check to see
	 * if the block is in the block group.  If it is, then check
	 * to see if the cluster is already accounted for in the clusters
	 * used for the base metadata cluster and inode tables cluster.
	 * Normally all of these blocks are contiguous, so the special
	 * case handling shouldn't be necessary except for *very*
	 * unusual file system layouts.
	 */
	if (lfoxfs_block_in_group(sb, lfoxfs_block_bitmap(sb, gdp), block_group)) {
		block_cluster = LFOXFS_B2C(sbi,
					 lfoxfs_block_bitmap(sb, gdp) - start);
		if (block_cluster >= base_clusters &&
		    (block_cluster < itbl_cluster_start ||
		    block_cluster > itbl_cluster_end))
			num_clusters++;
	}

	if (lfoxfs_block_in_group(sb, lfoxfs_inode_bitmap(sb, gdp), block_group)) {
		inode_cluster = LFOXFS_B2C(sbi,
					 lfoxfs_inode_bitmap(sb, gdp) - start);
		/*
		 * Additional check if inode bitmap is in just accounted
		 * block_cluster
		 */
		if (inode_cluster != block_cluster &&
		    inode_cluster >= base_clusters &&
		    (inode_cluster < itbl_cluster_start ||
		    inode_cluster > itbl_cluster_end))
			num_clusters++;
	}

	return num_clusters;
}

static unsigned int num_clusters_in_group(struct super_block *sb,
					  lfoxfs_group_t block_group)
{
	unsigned int blocks;

	if (block_group == lfoxfs_get_groups_count(sb) - 1) {
		/*
		 * Even though mke2fs always initializes the first and
		 * last group, just in case some other tool was used,
		 * we need to make sure we calculate the right free
		 * blocks.
		 */
		blocks = lfoxfs_blocks_count(LFOXFS_SB(sb)->s_es) -
			lfoxfs_group_first_block_no(sb, block_group);
	} else
		blocks = LFOXFS_BLOCKS_PER_GROUP(sb);
	return LFOXFS_NUM_B2C(LFOXFS_SB(sb), blocks);
}

/* Initializes an uninitialized block bitmap */
static int lfoxfs_init_block_bitmap(struct super_block *sb,
				   struct buffer_head *bh,
				   lfoxfs_group_t block_group,
				   struct lfoxfs_group_desc *gdp)
{
	unsigned int bit, bit_max;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	lfoxfs_fsblk_t start, tmp;

	ASSERT(buffer_locked(bh));

	if (!lfoxfs_group_desc_csum_verify(sb, block_group, gdp)) {
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
					LFOXFS_GROUP_INFO_BBITMAP_CORRUPT |
					LFOXFS_GROUP_INFO_IBITMAP_CORRUPT);
		return -EFSBADCRC;
	}
	memset(bh->b_data, 0, sb->s_blocksize);

	bit_max = lfoxfs_num_base_meta_clusters(sb, block_group);
	if ((bit_max >> 3) >= bh->b_size)
		return -EFSCORRUPTED;

	for (bit = 0; bit < bit_max; bit++)
		lfoxfs_set_bit(bit, bh->b_data);

	start = lfoxfs_group_first_block_no(sb, block_group);

	/* Set bits for block and inode bitmaps, and inode table */
	tmp = lfoxfs_block_bitmap(sb, gdp);
	if (lfoxfs_block_in_group(sb, tmp, block_group))
		lfoxfs_set_bit(LFOXFS_B2C(sbi, tmp - start), bh->b_data);

	tmp = lfoxfs_inode_bitmap(sb, gdp);
	if (lfoxfs_block_in_group(sb, tmp, block_group))
		lfoxfs_set_bit(LFOXFS_B2C(sbi, tmp - start), bh->b_data);

	tmp = lfoxfs_inode_table(sb, gdp);
	for (; tmp < lfoxfs_inode_table(sb, gdp) +
		     sbi->s_itb_per_group; tmp++) {
		if (lfoxfs_block_in_group(sb, tmp, block_group))
			lfoxfs_set_bit(LFOXFS_B2C(sbi, tmp - start), bh->b_data);
	}

	/*
	 * Also if the number of blocks within the group is less than
	 * the blocksize * 8 ( which is the size of bitmap ), set rest
	 * of the block bitmap to 1
	 */
	lfoxfs_mark_bitmap_end(num_clusters_in_group(sb, block_group),
			     sb->s_blocksize * 8, bh->b_data);
	return 0;
}

/* Return the number of free blocks in a block group.  It is used when
 * the block bitmap is uninitialized, so we can't just count the bits
 * in the bitmap. */
unsigned lfoxfs_free_clusters_after_init(struct super_block *sb,
				       lfoxfs_group_t block_group,
				       struct lfoxfs_group_desc *gdp)
{
	return num_clusters_in_group(sb, block_group) -
		lfoxfs_num_overhead_clusters(sb, block_group, gdp);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_free_clusters_after_init);

/*
 * The free blocks are managed by bitmaps.  A file system contains several
 * blocks groups.  Each group contains 1 bitmap block for blocks, 1 bitmap
 * block for inodes, N blocks for the inode table and data blocks.
 *
 * The file system contains group descriptors which are located after the
 * super block.  Each descriptor contains the number of the bitmap block and
 * the free blocks count in the block.  The descriptors are loaded in memory
 * when a file system is mounted (see lfoxfs_fill_super).
 */

/**
 * lfoxfs_get_group_desc() -- load group descriptor from disk
 * @sb:			super block
 * @block_group:	given block group
 * @bh:			pointer to the buffer head to store the block
 *			group descriptor
 */
struct lfoxfs_group_desc * lfoxfs_get_group_desc(struct super_block *sb,
					     lfoxfs_group_t block_group,
					     struct buffer_head **bh)
{
	unsigned int group_desc;
	unsigned int offset;
	lfoxfs_group_t ngroups = lfoxfs_get_groups_count(sb);
	struct lfoxfs_group_desc *desc;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct buffer_head *bh_p;

	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_get_group_desc,
				   sb, block_group, bh);

	if (block_group >= ngroups) {
		lfoxfs_error(sb, "block_group >= groups_count - block_group = %u,"
			   " groups_count = %u", block_group, ngroups);

		return NULL;
	}

	group_desc = block_group >> LFOXFS_DESC_PER_BLOCK_BITS(sb);
	offset = block_group & (LFOXFS_DESC_PER_BLOCK(sb) - 1);
	bh_p = sbi_array_rcu_deref(sbi, s_group_desc, group_desc);
	/*
	 * sbi_array_rcu_deref returns with rcu unlocked, this is ok since
	 * the pointer being dereferenced won't be dereferenced again. By
	 * looking at the usage in add_new_gdb() the value isn't modified,
	 * just the pointer, and so it remains valid.
	 */
	if (!bh_p) {
		lfoxfs_error(sb, "Group descriptor not loaded - "
			   "block_group = %u, group_desc = %u, desc = %u",
			   block_group, group_desc, offset);
		return NULL;
	}

	desc = (struct lfoxfs_group_desc *)(
		(__u8 *)bh_p->b_data +
		offset * LFOXFS_DESC_SIZE(sb));
	if (bh)
		*bh = bh_p;
	return desc;
}

static lfoxfs_fsblk_t lfoxfs_valid_block_bitmap_padding(struct super_block *sb,
						    lfoxfs_group_t block_group,
						    struct buffer_head *bh)
{
	lfoxfs_grpblk_t next_zero_bit;
	unsigned long bitmap_size = sb->s_blocksize * 8;
	unsigned int offset = num_clusters_in_group(sb, block_group);

	if (bitmap_size <= offset)
		return 0;

	next_zero_bit = lfoxfs_find_next_zero_bit(bh->b_data, bitmap_size, offset);

	return (next_zero_bit < bitmap_size ? next_zero_bit : 0);
}

struct lfoxfs_group_info *lfoxfs_get_group_info(struct super_block *sb,
					    lfoxfs_group_t group)
{
	struct lfoxfs_group_info **grp_info;
	long indexv, indexh;

	if (unlikely(group >= lfoxfs_get_groups_count(sb)))
		return NULL;
	if (unlikely(!LFOXFS_SB(sb)->s_group_info))
		return NULL;
	indexv = group >> (LFOXFS_DESC_PER_BLOCK_BITS(sb));
	indexh = group & ((LFOXFS_DESC_PER_BLOCK(sb)) - 1);
	grp_info = sbi_array_rcu_deref(LFOXFS_SB(sb), s_group_info, indexv);
	if (unlikely(!grp_info))
		return NULL;
	return grp_info[indexh];
}

/*
 * Return the block number which was discovered to be invalid, or 0 if
 * the block bitmap is valid.
 */
static lfoxfs_fsblk_t lfoxfs_valid_block_bitmap(struct super_block *sb,
					    struct lfoxfs_group_desc *desc,
					    lfoxfs_group_t block_group,
					    struct buffer_head *bh)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	lfoxfs_grpblk_t offset;
	lfoxfs_grpblk_t next_zero_bit;
	lfoxfs_grpblk_t max_bit = LFOXFS_CLUSTERS_PER_GROUP(sb);
	lfoxfs_fsblk_t blk;
	lfoxfs_fsblk_t group_first_block;

	if (lfoxfs_has_feature_flex_bg(sb)) {
		/* with FLEX_BG, the inode/block bitmaps and itable
		 * blocks may not be in the group at all
		 * so the bitmap validation will be skipped for those groups
		 * or it has to also read the block group where the bitmaps
		 * are located to verify they are set.
		 */
		return 0;
	}
	group_first_block = lfoxfs_group_first_block_no(sb, block_group);

	/* check whether block bitmap block number is set */
	blk = lfoxfs_block_bitmap(sb, desc);
	offset = blk - group_first_block;
	if (offset < 0 || LFOXFS_B2C(sbi, offset) >= max_bit ||
	    !lfoxfs_test_bit(LFOXFS_B2C(sbi, offset), bh->b_data))
		/* bad block bitmap */
		return blk;

	/* check whether the inode bitmap block number is set */
	blk = lfoxfs_inode_bitmap(sb, desc);
	offset = blk - group_first_block;
	if (offset < 0 || LFOXFS_B2C(sbi, offset) >= max_bit ||
	    !lfoxfs_test_bit(LFOXFS_B2C(sbi, offset), bh->b_data))
		/* bad block bitmap */
		return blk;

	/* check whether the inode table block number is set */
	blk = lfoxfs_inode_table(sb, desc);
	offset = blk - group_first_block;
	if (offset < 0 || LFOXFS_B2C(sbi, offset) >= max_bit ||
	    LFOXFS_B2C(sbi, offset + sbi->s_itb_per_group - 1) >= max_bit)
		return blk;
	next_zero_bit = lfoxfs_find_next_zero_bit(bh->b_data,
			LFOXFS_B2C(sbi, offset + sbi->s_itb_per_group - 1) + 1,
			LFOXFS_B2C(sbi, offset));
	if (next_zero_bit <
	    LFOXFS_B2C(sbi, offset + sbi->s_itb_per_group - 1) + 1)
		/* bad bitmap for inode tables */
		return blk;
	return 0;
}

static int lfoxfs_validate_block_bitmap(struct super_block *sb,
				      struct lfoxfs_group_desc *desc,
				      lfoxfs_group_t block_group,
				      struct buffer_head *bh)
{
	lfoxfs_fsblk_t	blk;
	struct lfoxfs_group_info *grp;

	if (LFOXFS_SB(sb)->s_mount_state & LFOXFS_FC_REPLAY)
		return 0;

	grp = lfoxfs_get_group_info(sb, block_group);

	if (buffer_verified(bh))
		return 0;
	if (!grp || LFOXFS_MB_GRP_BBITMAP_CORRUPT(grp))
		return -EFSCORRUPTED;

	lfoxfs_lock_group(sb, block_group);
	if (buffer_verified(bh))
		goto verified;
	if (unlikely(!lfoxfs_block_bitmap_csum_verify(sb, desc, bh) ||
		     lfoxfs_simulate_fail(sb, LFOXFS_SIM_BBITMAP_CRC))) {
		lfoxfs_unlock_group(sb, block_group);
		lfoxfs_error(sb, "bg %u: bad block bitmap checksum", block_group);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
					LFOXFS_GROUP_INFO_BBITMAP_CORRUPT);
		return -EFSBADCRC;
	}
	blk = lfoxfs_valid_block_bitmap(sb, desc, block_group, bh);
	if (unlikely(blk != 0)) {
		lfoxfs_unlock_group(sb, block_group);
		lfoxfs_error(sb, "bg %u: block %llu: invalid block bitmap",
			   block_group, blk);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
					LFOXFS_GROUP_INFO_BBITMAP_CORRUPT);
		return -EFSCORRUPTED;
	}
	blk = lfoxfs_valid_block_bitmap_padding(sb, block_group, bh);
	if (unlikely(blk != 0)) {
		lfoxfs_unlock_group(sb, block_group);
		lfoxfs_error(sb, "bg %u: block %llu: padding at end of block bitmap is not set",
			   block_group, blk);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
						 LFOXFS_GROUP_INFO_BBITMAP_CORRUPT);
		return -EFSCORRUPTED;
	}
	set_buffer_verified(bh);
verified:
	lfoxfs_unlock_group(sb, block_group);
	return 0;
}

/**
 * lfoxfs_read_block_bitmap_nowait()
 * @sb:			super block
 * @block_group:	given block group
 * @ignore_locked:	ignore locked buffers
 *
 * Read the bitmap for a given block_group,and validate the
 * bits for block/inode/inode tables are set in the bitmaps
 *
 * Return buffer_head on success or an ERR_PTR in case of failure.
 */
struct buffer_head *
lfoxfs_read_block_bitmap_nowait(struct super_block *sb, lfoxfs_group_t block_group,
			      bool ignore_locked)
{
	struct lfoxfs_group_desc *desc;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct buffer_head *bh;
	lfoxfs_fsblk_t bitmap_blk;
	int err;

	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_read_block_bitmap_nowait,
				   sb, block_group, ignore_locked);

	desc = lfoxfs_get_group_desc(sb, block_group, NULL);
	if (!desc)
		return ERR_PTR(-EFSCORRUPTED);
	bitmap_blk = lfoxfs_block_bitmap(sb, desc);
	if ((bitmap_blk <= le32_to_cpu(sbi->s_es->s_first_data_block)) ||
	    (bitmap_blk >= lfoxfs_blocks_count(sbi->s_es))) {
		lfoxfs_error(sb, "Invalid block bitmap block %llu in "
			   "block_group %u", bitmap_blk, block_group);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
					LFOXFS_GROUP_INFO_BBITMAP_CORRUPT);
		return ERR_PTR(-EFSCORRUPTED);
	}
	bh = lfoxfs_sb_getblk(sb, bitmap_blk);
	if (unlikely(!bh)) {
		lfoxfs_warning(sb, "Cannot get buffer for block bitmap - "
			     "block_group = %u, block_bitmap = %llu",
			     block_group, bitmap_blk);
		return ERR_PTR(-ENOMEM);
	}

	if (ignore_locked && buffer_locked(bh)) {
		/* buffer under IO already, return if called for prefetching */
		put_bh(bh);
		return NULL;
	}

	if (bitmap_uptodate(bh))
		goto verify;

	lock_buffer(bh);
	if (bitmap_uptodate(bh)) {
		unlock_buffer(bh);
		goto verify;
	}
	lfoxfs_lock_group(sb, block_group);
	if (lfoxfs_has_group_desc_csum(sb) &&
	    (desc->bg_flags & cpu_to_le16(LFOXFS_BG_BLOCK_UNINIT))) {
		if (block_group == 0) {
			lfoxfs_unlock_group(sb, block_group);
			unlock_buffer(bh);
			lfoxfs_error(sb, "Block bitmap for bg 0 marked "
				   "uninitialized");
			err = -EFSCORRUPTED;
			goto out;
		}
		err = lfoxfs_init_block_bitmap(sb, bh, block_group, desc);
		if (err) {
			lfoxfs_unlock_group(sb, block_group);
			unlock_buffer(bh);
			lfoxfs_error(sb, "Failed to init block bitmap for group "
				   "%u: %d", block_group, err);
			goto out;
		}
		set_bitmap_uptodate(bh);
		set_buffer_uptodate(bh);
		set_buffer_verified(bh);
		lfoxfs_unlock_group(sb, block_group);
		unlock_buffer(bh);
		return bh;
	}
	lfoxfs_unlock_group(sb, block_group);
	if (buffer_uptodate(bh)) {
		/*
		 * if not uninit if bh is uptodate,
		 * bitmap is also uptodate
		 */
		set_bitmap_uptodate(bh);
		unlock_buffer(bh);
		goto verify;
	}
	/*
	 * submit the buffer_head for reading
	 */
	set_buffer_new(bh);
	trace_lfoxfs_read_block_bitmap_load(sb, block_group, ignore_locked);
	lfoxfs_read_bh_nowait(bh, REQ_META | REQ_PRIO |
			    (ignore_locked ? REQ_RAHEAD : 0),
			    lfoxfs_end_bitmap_read,
			    lfoxfs_simulate_fail(sb, LFOXFS_SIM_BBITMAP_EIO));
	return bh;
verify:
	err = lfoxfs_validate_block_bitmap(sb, desc, block_group, bh);
	if (err)
		goto out;
	return bh;
out:
	put_bh(bh);
	return ERR_PTR(err);
}

/* Returns 0 on success, -errno on error */
int lfoxfs_wait_block_bitmap(struct super_block *sb, lfoxfs_group_t block_group,
			   struct buffer_head *bh)
{
	struct lfoxfs_group_desc *desc;

	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_wait_block_bitmap,
				   sb, block_group, bh);

	if (!buffer_new(bh))
		return 0;
	desc = lfoxfs_get_group_desc(sb, block_group, NULL);
	if (!desc)
		return -EFSCORRUPTED;
	wait_on_buffer(bh);
	if (!buffer_uptodate(bh)) {
		lfoxfs_error_err(sb, EIO, "Cannot read block bitmap - "
			       "block_group = %u, block_bitmap = %llu",
			       block_group, (unsigned long long) bh->b_blocknr);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
					LFOXFS_GROUP_INFO_BBITMAP_CORRUPT);
		return -EIO;
	}
	clear_buffer_new(bh);
	/* Panic or remount fs read-only if block bitmap is invalid */
	return lfoxfs_validate_block_bitmap(sb, desc, block_group, bh);
}

struct buffer_head *
lfoxfs_read_block_bitmap(struct super_block *sb, lfoxfs_group_t block_group)
{
	struct buffer_head *bh;
	int err;

	bh = lfoxfs_read_block_bitmap_nowait(sb, block_group, false);
	if (IS_ERR(bh))
		return bh;
	err = lfoxfs_wait_block_bitmap(sb, block_group, bh);
	if (err) {
		put_bh(bh);
		return ERR_PTR(err);
	}
	return bh;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_read_block_bitmap);

/**
 * lfoxfs_has_free_clusters()
 * @sbi:	in-core super block structure.
 * @nclusters:	number of needed blocks
 * @flags:	flags from lfoxfs_mb_new_blocks()
 *
 * Check if filesystem has nclusters free & available for allocation.
 * On success return 1, return 0 on failure.
 */
static int lfoxfs_has_free_clusters(struct lfoxfs_sb_info *sbi,
				  s64 nclusters, unsigned int flags)
{
	s64 free_clusters, dirty_clusters, rsv, resv_clusters;
	struct percpu_counter *fcc = &sbi->s_freeclusters_counter;
	struct percpu_counter *dcc = &sbi->s_dirtyclusters_counter;

	free_clusters  = percpu_counter_read_positive(fcc);
	dirty_clusters = percpu_counter_read_positive(dcc);
	resv_clusters = atomic64_read(&sbi->s_resv_clusters);

	/*
	 * r_blocks_count should always be multiple of the cluster ratio so
	 * we are safe to do a plane bit shift only.
	 */
	rsv = (lfoxfs_r_blocks_count(sbi->s_es) >> sbi->s_cluster_bits) +
	      resv_clusters;

	if (free_clusters - (nclusters + rsv + dirty_clusters) <
					LFOXFS_FREECLUSTERS_WATERMARK) {
		free_clusters  = percpu_counter_sum_positive(fcc);
		dirty_clusters = percpu_counter_sum_positive(dcc);
	}
	/* Check whether we have space after accounting for current
	 * dirty clusters & root reserved clusters.
	 */
	if (free_clusters >= (rsv + nclusters + dirty_clusters))
		return 1;

	/* Hm, nope.  Are (enough) root reserved clusters available? */
	if (uid_eq(sbi->s_resuid, current_fsuid()) ||
	    (!gid_eq(sbi->s_resgid, GLOBAL_ROOT_GID) && in_group_p(sbi->s_resgid)) ||
	    (flags & LFOXFS_MB_USE_ROOT_BLOCKS) ||
	    capable(CAP_SYS_RESOURCE)) {

		if (free_clusters >= (nclusters + dirty_clusters +
				      resv_clusters))
			return 1;
	}
	/* No free blocks. Let's see if we can dip into reserved pool */
	if (flags & LFOXFS_MB_USE_RESERVED) {
		if (free_clusters >= (nclusters + dirty_clusters))
			return 1;
	}

	return 0;
}

int lfoxfs_claim_free_clusters(struct lfoxfs_sb_info *sbi,
			     s64 nclusters, unsigned int flags)
{
	if (lfoxfs_has_free_clusters(sbi, nclusters, flags)) {
		percpu_counter_add(&sbi->s_dirtyclusters_counter, nclusters);
		return 0;
	} else
		return -ENOSPC;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_claim_free_clusters);

/**
 * lfoxfs_should_retry_alloc() - check if a block allocation should be retried
 * @sb:			superblock
 * @retries:		number of retry attempts made so far
 *
 * lfoxfs_should_retry_alloc() is called when ENOSPC is returned while
 * attempting to allocate blocks.  If there's an indication that a pending
 * journal transaction might free some space and allow another attempt to
 * succeed, this function will wait for the current or committing transaction
 * to complete and then return TRUE.
 */
int lfoxfs_should_retry_alloc(struct super_block *sb, int *retries)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);

	if (!sbi->s_journal)
		return 0;

	if (++(*retries) > 3) {
		percpu_counter_inc(&sbi->s_sra_exceeded_retry_limit);
		return 0;
	}

	/*
	 * if there's no indication that blocks are about to be freed it's
	 * possible we just missed a transaction commit that did so
	 */
	smp_mb();
	if (atomic_read(&sbi->s_mb_free_pending) == 0) {
		if (test_opt(sb, DISCARD)) {
			atomic_inc(&sbi->s_retry_alloc_pending);
			flush_work(&sbi->s_discard_work);
			atomic_dec(&sbi->s_retry_alloc_pending);
		}
		return lfoxfs_has_free_clusters(sbi, 1, 0);
	}

	/*
	 * it's possible we've just missed a transaction commit here,
	 * so ignore the returned status
	 */
	lfoxfs_debug("%s: retrying operation after ENOSPC\n", sb->s_id);
	(void) jbd2_journal_force_commit_nested(sbi->s_journal);
	return 1;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_should_retry_alloc);

/*
 * lfoxfs_new_meta_blocks() -- allocate block for meta data (indexing) blocks
 *
 * @handle:             handle to this transaction
 * @inode:              file inode
 * @goal:               given target block(filesystem wide)
 * @count:		pointer to total number of clusters needed
 * @errp:               error code
 *
 * Return 1st allocated block number on success, *count stores total account
 * error stores in errp pointer
 */
lfoxfs_fsblk_t lfoxfs_new_meta_blocks(handle_t *handle, struct inode *inode,
				  lfoxfs_fsblk_t goal, unsigned int flags,
				  unsigned long *count, int *errp)
{
	struct lfoxfs_allocation_request ar;
	lfoxfs_fsblk_t ret;

	memset(&ar, 0, sizeof(ar));
	/* Fill with neighbour allocated blocks */
	ar.inode = inode;
	ar.goal = goal;
	ar.len = count ? *count : 1;
	ar.flags = flags;

	ret = lfoxfs_mb_new_blocks(handle, &ar, errp);
	if (count)
		*count = ar.len;
	/*
	 * Account for the allocated meta blocks.  We will never
	 * fail EDQUOT for metadata, but we do account for it.
	 */
	if (!(*errp) && (flags & LFOXFS_MB_DELALLOC_RESERVED)) {
		dquot_alloc_block_nofail(inode,
				LFOXFS_C2B(LFOXFS_SB(inode->i_sb), ar.len));
	}
	return ret;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_new_meta_blocks);

/**
 * lfoxfs_count_free_clusters() -- count filesystem free clusters
 * @sb:		superblock
 *
 * Adds up the number of free clusters from each block group.
 */
lfoxfs_fsblk_t lfoxfs_count_free_clusters(struct super_block *sb)
{
	lfoxfs_fsblk_t desc_count;
	struct lfoxfs_group_desc *gdp;
	lfoxfs_group_t i;
	lfoxfs_group_t ngroups = lfoxfs_get_groups_count(sb);
	struct lfoxfs_group_info *grp;
#ifdef LFOXFSFS_DEBUG
	struct lfoxfs_super_block *es;
	lfoxfs_fsblk_t bitmap_count;
	unsigned int x;
	struct buffer_head *bitmap_bh = NULL;

	es = LFOXFS_SB(sb)->s_es;
	desc_count = 0;
	bitmap_count = 0;
	gdp = NULL;

	for (i = 0; i < ngroups; i++) {
		gdp = lfoxfs_get_group_desc(sb, i, NULL);
		if (!gdp)
			continue;
		grp = NULL;
		if (LFOXFS_SB(sb)->s_group_info)
			grp = lfoxfs_get_group_info(sb, i);
		if (!grp || !LFOXFS_MB_GRP_BBITMAP_CORRUPT(grp))
			desc_count += lfoxfs_free_group_clusters(sb, gdp);
		brelse(bitmap_bh);
		bitmap_bh = lfoxfs_read_block_bitmap(sb, i);
		if (IS_ERR(bitmap_bh)) {
			bitmap_bh = NULL;
			continue;
		}

		x = lfoxfs_count_free(bitmap_bh->b_data,
				    LFOXFS_CLUSTERS_PER_GROUP(sb) / 8);
		printk(KERN_DEBUG "group %u: stored = %d, counted = %u\n",
			i, lfoxfs_free_group_clusters(sb, gdp), x);
		bitmap_count += x;
	}
	brelse(bitmap_bh);
	printk(KERN_DEBUG "lfoxfs_count_free_clusters: stored = %llu"
	       ", computed = %llu, %llu\n",
	       LFOXFS_NUM_B2C(LFOXFS_SB(sb), lfoxfs_free_blocks_count(es)),
	       desc_count, bitmap_count);
	return bitmap_count;
#else
	desc_count = 0;
	for (i = 0; i < ngroups; i++) {
		gdp = lfoxfs_get_group_desc(sb, i, NULL);
		if (!gdp)
			continue;
		grp = NULL;
		if (LFOXFS_SB(sb)->s_group_info)
			grp = lfoxfs_get_group_info(sb, i);
		if (!grp || !LFOXFS_MB_GRP_BBITMAP_CORRUPT(grp))
			desc_count += lfoxfs_free_group_clusters(sb, gdp);
	}

	return desc_count;
#endif
}

static inline int test_root(lfoxfs_group_t a, int b)
{
	while (1) {
		if (a < b)
			return 0;
		if (a == b)
			return 1;
		if ((a % b) != 0)
			return 0;
		a = a / b;
	}
}

/**
 *	lfoxfs_bg_has_super - number of blocks used by the superblock in group
 *	@sb: superblock for filesystem
 *	@group: group number to check
 *
 *	Return the number of blocks used by the superblock (primary or backup)
 *	in this group.  Currently this will be only 0 or 1.
 */
int lfoxfs_bg_has_super(struct super_block *sb, lfoxfs_group_t group)
{
	struct lfoxfs_super_block *es = LFOXFS_SB(sb)->s_es;

	if (group == 0)
		return 1;
	if (lfoxfs_has_feature_sparse_super2(sb)) {
		if (group == le32_to_cpu(es->s_backup_bgs[0]) ||
		    group == le32_to_cpu(es->s_backup_bgs[1]))
			return 1;
		return 0;
	}
	if ((group <= 1) || !lfoxfs_has_feature_sparse_super(sb))
		return 1;
	if (!(group & 1))
		return 0;
	if (test_root(group, 3) || (test_root(group, 5)) ||
	    test_root(group, 7))
		return 1;

	return 0;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_bg_has_super);

static unsigned long lfoxfs_bg_num_gdb_meta(struct super_block *sb,
					lfoxfs_group_t group)
{
	unsigned long metagroup = group / LFOXFS_DESC_PER_BLOCK(sb);
	lfoxfs_group_t first = metagroup * LFOXFS_DESC_PER_BLOCK(sb);
	lfoxfs_group_t last = first + LFOXFS_DESC_PER_BLOCK(sb) - 1;

	if (group == first || group == first + 1 || group == last)
		return 1;
	return 0;
}

static unsigned long lfoxfs_bg_num_gdb_nometa(struct super_block *sb,
					lfoxfs_group_t group)
{
	if (!lfoxfs_bg_has_super(sb, group))
		return 0;

	if (lfoxfs_has_feature_meta_bg(sb))
		return le32_to_cpu(LFOXFS_SB(sb)->s_es->s_first_meta_bg);
	else
		return LFOXFS_SB(sb)->s_gdb_count;
}

/**
 *	lfoxfs_bg_num_gdb - number of blocks used by the group table in group
 *	@sb: superblock for filesystem
 *	@group: group number to check
 *
 *	Return the number of blocks used by the group descriptor table
 *	(primary or backup) in this group.  In the future there may be a
 *	different number of descriptor blocks in each group.
 */
unsigned long lfoxfs_bg_num_gdb(struct super_block *sb, lfoxfs_group_t group)
{
	unsigned long first_meta_bg =
			le32_to_cpu(LFOXFS_SB(sb)->s_es->s_first_meta_bg);
	unsigned long metagroup = group / LFOXFS_DESC_PER_BLOCK(sb);

	if (!lfoxfs_has_feature_meta_bg(sb) || metagroup < first_meta_bg)
		return lfoxfs_bg_num_gdb_nometa(sb, group);

	return lfoxfs_bg_num_gdb_meta(sb,group);

}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_bg_num_gdb);

/*
 * This function returns the number of file system metadata blocks at
 * the beginning of a block group, including the reserved gdt blocks.
 */
unsigned int lfoxfs_num_base_meta_blocks(struct super_block *sb,
				       lfoxfs_group_t block_group)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	unsigned num;

	/* Check for superblock and gdt backups in this group */
	num = lfoxfs_bg_has_super(sb, block_group);

	if (!lfoxfs_has_feature_meta_bg(sb) ||
	    block_group < le32_to_cpu(sbi->s_es->s_first_meta_bg) *
			  sbi->s_desc_per_block) {
		if (num) {
			num += lfoxfs_bg_num_gdb_nometa(sb, block_group);
			num += le16_to_cpu(sbi->s_es->s_reserved_gdt_blocks);
		}
	} else { /* For META_BG_BLOCK_GROUPS */
		num += lfoxfs_bg_num_gdb_meta(sb, block_group);
	}
	return num;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_num_base_meta_blocks);

static unsigned int lfoxfs_num_base_meta_clusters(struct super_block *sb,
						lfoxfs_group_t block_group)
{
	return LFOXFS_NUM_B2C(LFOXFS_SB(sb), lfoxfs_num_base_meta_blocks(sb, block_group));
}

/**
 *	lfoxfs_inode_to_goal_block - return a hint for block allocation
 *	@inode: inode for block allocation
 *
 *	Return the ideal location to start allocating blocks for a
 *	newly created inode.
 */
lfoxfs_fsblk_t lfoxfs_inode_to_goal_block(struct inode *inode)
{
	struct lfoxfs_inode_info *ei = LFOXFS_I(inode);
	lfoxfs_group_t block_group;
	lfoxfs_grpblk_t colour;
	int flex_size = lfoxfs_flex_bg_size(LFOXFS_SB(inode->i_sb));
	lfoxfs_fsblk_t bg_start;
	lfoxfs_fsblk_t last_block;

	block_group = ei->i_block_group;
	if (flex_size >= LFOXFS_FLEX_SIZE_DIR_ALLOC_SCHEME) {
		/*
		 * If there are at least LFOXFS_FLEX_SIZE_DIR_ALLOC_SCHEME
		 * block groups per flexgroup, reserve the first block
		 * group for directories and special files.  Regular
		 * files will start at the second block group.  This
		 * tends to speed up directory access and improves
		 * fsck times.
		 */
		block_group &= ~(flex_size-1);
		if (S_ISREG(inode->i_mode))
			block_group++;
	}
	bg_start = lfoxfs_group_first_block_no(inode->i_sb, block_group);
	last_block = lfoxfs_blocks_count(LFOXFS_SB(inode->i_sb)->s_es) - 1;

	/*
	 * If we are doing delayed allocation, we don't need take
	 * colour into account.
	 */
	if (test_opt(inode->i_sb, DELALLOC))
		return bg_start;

	if (bg_start + LFOXFS_BLOCKS_PER_GROUP(inode->i_sb) <= last_block)
		colour = (task_pid_nr(current) % 16) *
			(LFOXFS_BLOCKS_PER_GROUP(inode->i_sb) / 16);
	else
		colour = (task_pid_nr(current) % 16) *
			((last_block - bg_start) / 16);
	return bg_start + colour;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_inode_to_goal_block);
