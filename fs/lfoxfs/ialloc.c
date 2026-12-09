// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/lfoxfs/ialloc.c
 *
 * Copyright (C) 1992, 1993, 1994, 1995
 * Remy Card (card@masi.ibp.fr)
 * Laboratoire MASI - Institut Blaise Pascal
 * Universite Pierre et Marie Curie (Paris VI)
 *
 *  BSD ufs-inspired inode and directory allocation by
 *  Stephen Tweedie (sct@redhat.com), 1993
 *  Big-endian to little-endian byte-swapping/bitmaps by
 *        David S. Miller (davem@caip.rutgers.edu), 1995
 */

#include <linux/time.h>
#include <linux/fs.h>
#include <linux/stat.h>
#include <linux/string.h>
#include <linux/quotaops.h>
#include <linux/buffer_head.h>
#include <linux/random.h>
#include <linux/bitops.h>
#include <linux/blkdev.h>
#include <linux/cred.h>
#include <kunit/static_stub.h>

#include <asm/byteorder.h>

#include "lfoxfs.h"
#include "lfoxfs_jbd2.h"
#include "xattr.h"
#include "acl.h"

#include <trace/events/lfoxfs.h>

/*
 * ialloc.c contains the inodes allocation and deallocation routines
 */

/*
 * The free inodes are managed by bitmaps.  A file system contains several
 * blocks groups.  Each group contains 1 bitmap block for blocks, 1 bitmap
 * block for inodes, N blocks for the inode table and data blocks.
 *
 * The file system contains group descriptors which are located after the
 * super block.  Each descriptor contains the number of the bitmap block and
 * the free blocks count in the block.
 */

/*
 * To avoid calling the atomic setbit hundreds or thousands of times, we only
 * need to use it within a single byte (to ensure we get endianness right).
 * We can use memset for the rest of the bitmap as there are no other users.
 */
void lfoxfs_mark_bitmap_end(int start_bit, int end_bit, char *bitmap)
{
	int i;

	if (start_bit >= end_bit)
		return;

	lfoxfs_debug("mark end bits +%d through +%d used\n", start_bit, end_bit);
	for (i = start_bit; i < ((start_bit + 7) & ~7UL); i++)
		lfoxfs_set_bit(i, bitmap);
	if (i < end_bit)
		memset(bitmap + (i >> 3), 0xff, (end_bit - i) >> 3);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_mark_bitmap_end);

void lfoxfs_end_bitmap_read(struct bio *bio)
{
	struct buffer_head *bh;
	bool uptodate = bio_endio_bh(bio, &bh);

	if (uptodate) {
		set_buffer_uptodate(bh);
		set_bitmap_uptodate(bh);
	}
	unlock_buffer(bh);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_end_bitmap_read);

static int lfoxfs_validate_inode_bitmap(struct super_block *sb,
				      struct lfoxfs_group_desc *desc,
				      lfoxfs_group_t block_group,
				      struct buffer_head *bh)
{
	lfoxfs_fsblk_t	blk;
	struct lfoxfs_group_info *grp;

	if (LFOXFS_SB(sb)->s_mount_state & LFOXFS_FC_REPLAY)
		return 0;

	if (buffer_verified(bh))
		return 0;

	grp = lfoxfs_get_group_info(sb, block_group);
	if (!grp || LFOXFS_MB_GRP_IBITMAP_CORRUPT(grp))
		return -EFSCORRUPTED;

	lfoxfs_lock_group(sb, block_group);
	if (buffer_verified(bh))
		goto verified;
	blk = lfoxfs_inode_bitmap(sb, desc);
	if (!lfoxfs_inode_bitmap_csum_verify(sb, desc, bh) ||
	    lfoxfs_simulate_fail(sb, LFOXFS_SIM_IBITMAP_CRC)) {
		lfoxfs_unlock_group(sb, block_group);
		lfoxfs_error(sb, "Corrupt inode bitmap - block_group = %u, "
			   "inode_bitmap = %llu", block_group, blk);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
					LFOXFS_GROUP_INFO_IBITMAP_CORRUPT);
		return -EFSBADCRC;
	}
	set_buffer_verified(bh);
verified:
	lfoxfs_unlock_group(sb, block_group);
	return 0;
}

/*
 * Read the inode allocation bitmap for a given block_group, reading
 * into the specified slot in the superblock's bitmap cache.
 *
 * Return buffer_head of bitmap on success, or an ERR_PTR on error.
 */
static struct buffer_head *
lfoxfs_read_inode_bitmap(struct super_block *sb, lfoxfs_group_t block_group)
{
	struct lfoxfs_group_desc *desc;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct buffer_head *bh = NULL;
	lfoxfs_fsblk_t bitmap_blk;
	int err;

	desc = lfoxfs_get_group_desc(sb, block_group, NULL);
	if (!desc)
		return ERR_PTR(-EFSCORRUPTED);

	bitmap_blk = lfoxfs_inode_bitmap(sb, desc);
	if ((bitmap_blk <= le32_to_cpu(sbi->s_es->s_first_data_block)) ||
	    (bitmap_blk >= lfoxfs_blocks_count(sbi->s_es))) {
		lfoxfs_error(sb, "Invalid inode bitmap blk %llu in "
			   "block_group %u", bitmap_blk, block_group);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
					LFOXFS_GROUP_INFO_IBITMAP_CORRUPT);
		return ERR_PTR(-EFSCORRUPTED);
	}
	bh = lfoxfs_sb_getblk(sb, bitmap_blk);
	if (unlikely(!bh)) {
		lfoxfs_warning(sb, "Cannot read inode bitmap - "
			     "block_group = %u, inode_bitmap = %llu",
			     block_group, bitmap_blk);
		return ERR_PTR(-ENOMEM);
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
	    (desc->bg_flags & cpu_to_le16(LFOXFS_BG_INODE_UNINIT))) {
		if (block_group == 0) {
			lfoxfs_unlock_group(sb, block_group);
			unlock_buffer(bh);
			lfoxfs_error(sb, "Inode bitmap for bg 0 marked "
				   "uninitialized");
			err = -EFSCORRUPTED;
			goto out;
		}
		memset(bh->b_data, 0, (LFOXFS_INODES_PER_GROUP(sb) + 7) / 8);
		lfoxfs_mark_bitmap_end(LFOXFS_INODES_PER_GROUP(sb),
				     sb->s_blocksize * 8, bh->b_data);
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
	trace_lfoxfs_load_inode_bitmap(sb, block_group);
	lfoxfs_read_bh(bh, REQ_META | REQ_PRIO,
		     lfoxfs_end_bitmap_read,
		     lfoxfs_simulate_fail(sb, LFOXFS_SIM_IBITMAP_EIO));
	if (!buffer_uptodate(bh)) {
		put_bh(bh);
		lfoxfs_error_err(sb, EIO, "Cannot read inode bitmap - "
			       "block_group = %u, inode_bitmap = %llu",
			       block_group, bitmap_blk);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
				LFOXFS_GROUP_INFO_IBITMAP_CORRUPT);
		return ERR_PTR(-EIO);
	}

verify:
	err = lfoxfs_validate_inode_bitmap(sb, desc, block_group, bh);
	if (err)
		goto out;
	return bh;
out:
	put_bh(bh);
	return ERR_PTR(err);
}

/*
 * NOTE! When we get the inode, we're the only people
 * that have access to it, and as such there are no
 * race conditions we have to worry about. The inode
 * is not on the hash-lists, and it cannot be reached
 * through the filesystem because the directory entry
 * has been deleted earlier.
 *
 * HOWEVER: we must make sure that we get no aliases,
 * which means that we have to call "clear_inode()"
 * _before_ we mark the inode not in use in the inode
 * bitmaps. Otherwise a newly created file might use
 * the same inode number (not actually the same pointer
 * though), and then we'd have two inodes sharing the
 * same inode number and space on the harddisk.
 */
void lfoxfs_free_inode(handle_t *handle, struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	int is_directory;
	unsigned long ino;
	struct buffer_head *bitmap_bh = NULL;
	struct buffer_head *bh2;
	lfoxfs_group_t block_group;
	unsigned long bit;
	struct lfoxfs_group_desc *gdp;
	struct lfoxfs_super_block *es;
	struct lfoxfs_sb_info *sbi;
	int fatal = 0, err, count, cleared;
	struct lfoxfs_group_info *grp;

	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_free_inode, handle, inode);

	if (!sb) {
		printk(KERN_ERR "LFOXFS-fs: %s:%d: inode on "
		       "nonexistent device\n", __func__, __LINE__);
		return;
	}
	if (icount_read_once(inode) > 1) {
		lfoxfs_msg(sb, KERN_ERR, "%s:%d: inode #%llu: count=%d",
			 __func__, __LINE__, inode->i_ino,
			 icount_read_once(inode));
		return;
	}
	if (inode->i_nlink) {
		lfoxfs_msg(sb, KERN_ERR, "%s:%d: inode #%llu: nlink=%d\n",
			 __func__, __LINE__, inode->i_ino, inode->i_nlink);
		return;
	}
	sbi = LFOXFS_SB(sb);

	ino = inode->i_ino;
	lfoxfs_debug("freeing inode %lu\n", ino);
	trace_lfoxfs_free_inode(inode);

	dquot_initialize(inode);
	dquot_free_inode(inode);

	is_directory = S_ISDIR(inode->i_mode);

	/* Do this BEFORE marking the inode not in use or returning an error */
	lfoxfs_clear_inode(inode);

	es = sbi->s_es;
	if (ino < LFOXFS_FIRST_INO(sb) || ino > le32_to_cpu(es->s_inodes_count)) {
		lfoxfs_error(sb, "reserved or nonexistent inode %lu", ino);
		goto error_return;
	}
	block_group = (ino - 1) / LFOXFS_INODES_PER_GROUP(sb);
	bit = (ino - 1) % LFOXFS_INODES_PER_GROUP(sb);
	bitmap_bh = lfoxfs_read_inode_bitmap(sb, block_group);
	/* Don't bother if the inode bitmap is corrupt. */
	if (IS_ERR(bitmap_bh)) {
		fatal = PTR_ERR(bitmap_bh);
		bitmap_bh = NULL;
		goto error_return;
	}
	if (!(sbi->s_mount_state & LFOXFS_FC_REPLAY)) {
		grp = lfoxfs_get_group_info(sb, block_group);
		if (!grp || unlikely(LFOXFS_MB_GRP_IBITMAP_CORRUPT(grp))) {
			fatal = -EFSCORRUPTED;
			goto error_return;
		}
	}

	BUFFER_TRACE(bitmap_bh, "get_write_access");
	fatal = lfoxfs_journal_get_write_access(handle, sb, bitmap_bh,
					      LFOXFS_JTR_NONE);
	if (fatal)
		goto error_return;

	fatal = -ESRCH;
	gdp = lfoxfs_get_group_desc(sb, block_group, &bh2);
	if (gdp) {
		BUFFER_TRACE(bh2, "get_write_access");
		fatal = lfoxfs_journal_get_write_access(handle, sb, bh2,
						      LFOXFS_JTR_NONE);
	}
	lfoxfs_lock_group(sb, block_group);
	cleared = lfoxfs_test_and_clear_bit(bit, bitmap_bh->b_data);
	if (fatal || !cleared) {
		lfoxfs_unlock_group(sb, block_group);
		goto out;
	}

	count = lfoxfs_free_inodes_count(sb, gdp) + 1;
	lfoxfs_free_inodes_set(sb, gdp, count);
	if (is_directory) {
		count = lfoxfs_used_dirs_count(sb, gdp) - 1;
		lfoxfs_used_dirs_set(sb, gdp, count);
		if (percpu_counter_initialized(&sbi->s_dirs_counter))
			percpu_counter_dec(&sbi->s_dirs_counter);
	}
	lfoxfs_inode_bitmap_csum_set(sb, gdp, bitmap_bh);
	lfoxfs_group_desc_csum_set(sb, block_group, gdp);
	lfoxfs_unlock_group(sb, block_group);

	if (percpu_counter_initialized(&sbi->s_freeinodes_counter))
		percpu_counter_inc(&sbi->s_freeinodes_counter);
	if (sbi->s_log_groups_per_flex) {
		struct flex_groups *fg;

		fg = sbi_array_rcu_deref(sbi, s_flex_groups,
					 lfoxfs_flex_group(sbi, block_group));
		atomic_inc(&fg->free_inodes);
		if (is_directory)
			atomic_dec(&fg->used_dirs);
	}
	BUFFER_TRACE(bh2, "call lfoxfs_handle_dirty_metadata");
	fatal = lfoxfs_handle_dirty_metadata(handle, NULL, bh2);
out:
	if (cleared) {
		BUFFER_TRACE(bitmap_bh, "call lfoxfs_handle_dirty_metadata");
		err = lfoxfs_handle_dirty_metadata(handle, NULL, bitmap_bh);
		if (!fatal)
			fatal = err;
	} else {
		lfoxfs_error(sb, "bit already cleared for inode %lu", ino);
		lfoxfs_mark_group_bitmap_corrupted(sb, block_group,
					LFOXFS_GROUP_INFO_IBITMAP_CORRUPT);
	}

error_return:
	brelse(bitmap_bh);
	lfoxfs_std_error(sb, fatal);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_free_inode);

struct orlov_stats {
	__u64 free_clusters;
	__u32 free_inodes;
	__u32 used_dirs;
};

/*
 * Helper function for Orlov's allocator; returns critical information
 * for a particular block group or flex_bg.  If flex_size is 1, then g
 * is a block group number; otherwise it is flex_bg number.
 */
static void get_orlov_stats(struct super_block *sb, lfoxfs_group_t g,
			    int flex_size, struct orlov_stats *stats)
{
	struct lfoxfs_group_desc *desc;

	if (flex_size > 1) {
		struct flex_groups *fg = sbi_array_rcu_deref(LFOXFS_SB(sb),
							     s_flex_groups, g);
		stats->free_inodes = atomic_read(&fg->free_inodes);
		stats->free_clusters = atomic64_read(&fg->free_clusters);
		stats->used_dirs = atomic_read(&fg->used_dirs);
		return;
	}

	desc = lfoxfs_get_group_desc(sb, g, NULL);
	if (desc) {
		stats->free_inodes = lfoxfs_free_inodes_count(sb, desc);
		stats->free_clusters = lfoxfs_free_group_clusters(sb, desc);
		stats->used_dirs = lfoxfs_used_dirs_count(sb, desc);
	} else {
		stats->free_inodes = 0;
		stats->free_clusters = 0;
		stats->used_dirs = 0;
	}
}

/*
 * Orlov's allocator for directories.
 *
 * We always try to spread first-level directories.
 *
 * If there are blockgroups with both free inodes and free clusters counts
 * not worse than average we return one with smallest directory count.
 * Otherwise we simply return a random group.
 *
 * For the rest rules look so:
 *
 * It's OK to put directory into a group unless
 * it has too many directories already (max_dirs) or
 * it has too few free inodes left (min_inodes) or
 * it has too few free clusters left (min_clusters) or
 * Parent's group is preferred, if it doesn't satisfy these
 * conditions we search cyclically through the rest. If none
 * of the groups look good we just look for a group with more
 * free inodes than average (starting at parent's group).
 */

static int find_group_orlov(struct super_block *sb, struct inode *parent,
			    lfoxfs_group_t *group, umode_t mode,
			    const struct qstr *qstr)
{
	lfoxfs_group_t parent_group = LFOXFS_I(parent)->i_block_group;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	lfoxfs_group_t real_ngroups = lfoxfs_get_groups_count(sb);
	int inodes_per_group = LFOXFS_INODES_PER_GROUP(sb);
	unsigned int freei, avefreei, grp_free;
	lfoxfs_fsblk_t freec, avefreec;
	unsigned int ndirs;
	int max_dirs, min_inodes;
	lfoxfs_grpblk_t min_clusters;
	lfoxfs_group_t i, grp, g, ngroups;
	struct lfoxfs_group_desc *desc;
	struct orlov_stats stats;
	int flex_size = lfoxfs_flex_bg_size(sbi);
	struct dx_hash_info hinfo;

	ngroups = real_ngroups;
	if (flex_size > 1) {
		ngroups = (real_ngroups + flex_size - 1) >>
			sbi->s_log_groups_per_flex;
		parent_group >>= sbi->s_log_groups_per_flex;
	}

	freei = percpu_counter_read_positive(&sbi->s_freeinodes_counter);
	avefreei = freei / ngroups;
	freec = percpu_counter_read_positive(&sbi->s_freeclusters_counter);
	avefreec = freec;
	do_div(avefreec, ngroups);
	ndirs = percpu_counter_read_positive(&sbi->s_dirs_counter);

	if (S_ISDIR(mode) &&
	    ((parent == d_inode(sb->s_root)) ||
	     (lfoxfs_test_inode_flag(parent, LFOXFS_INODE_TOPDIR)))) {
		int best_ndir = inodes_per_group;
		int ret = -1;

		if (qstr) {
			hinfo.hash_version = DX_HASH_HALF_MD4;
			hinfo.seed = sbi->s_hash_seed;
			lfoxfsfs_dirhash(parent, qstr->name, qstr->len, &hinfo);
			parent_group = hinfo.hash % ngroups;
		} else
			parent_group = get_random_u32_below(ngroups);
		for (i = 0; i < ngroups; i++) {
			g = (parent_group + i) % ngroups;
			get_orlov_stats(sb, g, flex_size, &stats);
			if (!stats.free_inodes)
				continue;
			if (stats.used_dirs >= best_ndir)
				continue;
			if (stats.free_inodes < avefreei)
				continue;
			if (stats.free_clusters < avefreec)
				continue;
			grp = g;
			ret = 0;
			best_ndir = stats.used_dirs;
		}
		if (ret)
			goto fallback;
	found_flex_bg:
		if (flex_size == 1) {
			*group = grp;
			return 0;
		}

		/*
		 * We pack inodes at the beginning of the flexgroup's
		 * inode tables.  Block allocation decisions will do
		 * something similar, although regular files will
		 * start at 2nd block group of the flexgroup.  See
		 * lfoxfs_ext_find_goal() and lfoxfs_find_near().
		 */
		grp *= flex_size;
		for (i = 0; i < flex_size; i++) {
			if (grp+i >= real_ngroups)
				break;
			desc = lfoxfs_get_group_desc(sb, grp+i, NULL);
			if (desc && lfoxfs_free_inodes_count(sb, desc)) {
				*group = grp+i;
				return 0;
			}
		}
		goto fallback;
	}

	max_dirs = ndirs / ngroups + inodes_per_group*flex_size / 16;
	min_inodes = avefreei - inodes_per_group*flex_size / 4;
	if (min_inodes < 1)
		min_inodes = 1;
	min_clusters = avefreec - LFOXFS_CLUSTERS_PER_GROUP(sb)*flex_size / 4;
	if (min_clusters < 0)
		min_clusters = 0;

	/*
	 * Start looking in the flex group where we last allocated an
	 * inode for this parent directory
	 */
	if (LFOXFS_I(parent)->i_last_alloc_group != ~0) {
		parent_group = LFOXFS_I(parent)->i_last_alloc_group;
		if (flex_size > 1)
			parent_group >>= sbi->s_log_groups_per_flex;
	}

	for (i = 0; i < ngroups; i++) {
		grp = (parent_group + i) % ngroups;
		get_orlov_stats(sb, grp, flex_size, &stats);
		if (stats.used_dirs >= max_dirs)
			continue;
		if (stats.free_inodes < min_inodes)
			continue;
		if (stats.free_clusters < min_clusters)
			continue;
		goto found_flex_bg;
	}

fallback:
	ngroups = real_ngroups;
	avefreei = freei / ngroups;
fallback_retry:
	parent_group = LFOXFS_I(parent)->i_block_group;
	for (i = 0; i < ngroups; i++) {
		grp = (parent_group + i) % ngroups;
		desc = lfoxfs_get_group_desc(sb, grp, NULL);
		if (desc) {
			grp_free = lfoxfs_free_inodes_count(sb, desc);
			if (grp_free && grp_free >= avefreei) {
				*group = grp;
				return 0;
			}
		}
	}

	if (avefreei) {
		/*
		 * The free-inodes counter is approximate, and for really small
		 * filesystems the above test can fail to find any blockgroups
		 */
		avefreei = 0;
		goto fallback_retry;
	}

	return -1;
}

static bool lfoxfs_group_has_free_inode(struct super_block *sb, lfoxfs_group_t g)
{
	struct lfoxfs_group_desc *desc = lfoxfs_get_group_desc(sb, g, NULL);

	return desc && lfoxfs_free_inodes_count(sb, desc);
}

/*
 * Pick a group with a free inode in the flex group that starts at @first.
 * First try the group chosen by the parent's inode number, so that the
 * files of different directories in a flex group are less likely to share
 * an inode bitmap and inode table blocks. Once that group is full, keep
 * using @last, the group last picked for this directory, if it is in this
 * flex group, then prefer a group with no inode in use, which no other
 * directory uses yet, then take any group with a free inode. Return -1 if
 * no group in the flex group has a free inode.
 */
static int find_group_in_flex(struct super_block *sb, struct inode *parent,
			      lfoxfs_group_t first, lfoxfs_group_t last,
			      int flex_size, lfoxfs_group_t *group)
{
	lfoxfs_group_t ngroups = lfoxfs_get_groups_count(sb);
	lfoxfs_group_t n = min_t(lfoxfs_group_t, flex_size, ngroups - first);
	lfoxfs_group_t start = (unsigned int)parent->i_ino % n;
	lfoxfs_group_t i, g, avail = ngroups;

	if (lfoxfs_group_has_free_inode(sb, first + start)) {
		*group = first + start;
		return 0;
	}
	if (last >= first && last < first + n &&
	    lfoxfs_group_has_free_inode(sb, last)) {
		*group = last;
		return 0;
	}
	for (i = 1; i < n; i++) {
		struct lfoxfs_group_desc *desc;
		unsigned int nr_free;

		if (++start == n)
			start = 0;
		g = first + start;
		desc = lfoxfs_get_group_desc(sb, g, NULL);
		if (!desc)
			continue;
		nr_free = lfoxfs_free_inodes_count(sb, desc);
		if (nr_free == LFOXFS_INODES_PER_GROUP(sb)) {
			*group = g;
			return 0;
		}
		if (nr_free && avail == ngroups)
			avail = g;
	}
	if (avail == ngroups)
		return -1;
	*group = avail;
	return 0;
}

static int find_group_other(struct super_block *sb, struct inode *parent,
			    lfoxfs_group_t *group, umode_t mode)
{
	lfoxfs_group_t parent_group = LFOXFS_I(parent)->i_block_group;
	lfoxfs_group_t i, ngroups = lfoxfs_get_groups_count(sb);
	struct lfoxfs_group_desc *desc;
	int flex_size = lfoxfs_flex_bg_size(LFOXFS_SB(sb));

	/*
	 * Try to place the inode is the same flex group as its
	 * parent.  If we can't find space, use the Orlov algorithm to
	 * find another flex group, and store that information in the
	 * parent directory's inode information so that use that flex
	 * group for future allocations.
	 */
	if (flex_size > 1) {
		lfoxfs_group_t last_alloc = LFOXFS_I(parent)->i_last_alloc_group;
		int retry = 0;

	try_again:
		parent_group &= ~(flex_size-1);
		if (!find_group_in_flex(sb, parent, parent_group, last_alloc,
					flex_size, group))
			return 0;
		if (!retry && last_alloc < ngroups) {
			retry = 1;
			parent_group = last_alloc;
			goto try_again;
		}
		/*
		 * If this didn't work, use the Orlov search algorithm
		 * to find a new flex group; we pass in the mode to
		 * avoid the topdir algorithms. Then pick the group inside
		 * the flex group Orlov chose the same way as above.
		 */
		*group = parent_group + flex_size;
		if (*group >= ngroups)
			*group = 0;
		if (find_group_orlov(sb, parent, group, mode, NULL))
			return -1;
		/* Keep Orlov's group if its flex group has no free inode now */
		find_group_in_flex(sb, parent, *group & ~(flex_size - 1),
				   last_alloc, flex_size, group);
		return 0;
	}

	/*
	 * Try to place the inode in its parent directory
	 */
	*group = parent_group;
	desc = lfoxfs_get_group_desc(sb, *group, NULL);
	if (desc && lfoxfs_free_inodes_count(sb, desc) &&
	    lfoxfs_free_group_clusters(sb, desc))
		return 0;

	/*
	 * We're going to place this inode in a different blockgroup from its
	 * parent.  We want to cause files in a common directory to all land in
	 * the same blockgroup.  But we want files which are in a different
	 * directory which shares a blockgroup with our parent to land in a
	 * different blockgroup.
	 *
	 * So add our directory's i_ino into the starting point for the hash.
	 */
	*group = (*group + (unsigned int)parent->i_ino) % ngroups;

	/*
	 * Use a quadratic hash to find a group with a free inode and some free
	 * blocks.
	 */
	for (i = 1; i < ngroups; i <<= 1) {
		*group += i;
		if (*group >= ngroups)
			*group -= ngroups;
		desc = lfoxfs_get_group_desc(sb, *group, NULL);
		if (desc && lfoxfs_free_inodes_count(sb, desc) &&
		    lfoxfs_free_group_clusters(sb, desc))
			return 0;
	}

	/*
	 * That failed: try linear search for a free inode, even if that group
	 * has no free blocks.
	 */
	*group = parent_group;
	for (i = 0; i < ngroups; i++) {
		if (++*group >= ngroups)
			*group = 0;
		desc = lfoxfs_get_group_desc(sb, *group, NULL);
		if (desc && lfoxfs_free_inodes_count(sb, desc))
			return 0;
	}

	return -1;
}

/*
 * In no journal mode, if an inode has recently been deleted, we want
 * to avoid reusing it until we're reasonably sure the inode table
 * block has been written back to disk.  (Yes, these values are
 * somewhat arbitrary...)
 */
#define RECENTCY_MIN	60
#define RECENTCY_DIRTY	300

static int recently_deleted(struct super_block *sb, lfoxfs_group_t group, int ino)
{
	struct lfoxfs_group_desc	*gdp;
	struct lfoxfs_inode	*raw_inode;
	struct buffer_head	*bh;
	int inodes_per_block = LFOXFS_SB(sb)->s_inodes_per_block;
	int offset, ret = 0;
	int recentcy = RECENTCY_MIN;
	u32 dtime, now;

	gdp = lfoxfs_get_group_desc(sb, group, NULL);
	if (unlikely(!gdp))
		return 0;

	/* Inode was never used in this filesystem? */
	if (lfoxfs_has_group_desc_csum(sb) &&
	    (gdp->bg_flags & cpu_to_le16(LFOXFS_BG_INODE_UNINIT) ||
	     ino >= LFOXFS_INODES_PER_GROUP(sb) - lfoxfs_itable_unused_count(sb, gdp)))
		return 0;

	bh = lfoxfs_sb_find_get_block(sb, lfoxfs_inode_table(sb, gdp) +
		       (ino / inodes_per_block));
	if (!bh || !buffer_uptodate(bh))
		/*
		 * If the block is not in the buffer cache, then it
		 * must have been written out, or, most unlikely, is
		 * being migrated - false failure should be OK here.
		 */
		goto out;

	offset = (ino % inodes_per_block) * LFOXFS_INODE_SIZE(sb);
	raw_inode = (struct lfoxfs_inode *) (bh->b_data + offset);

	/* i_dtime is only 32 bits on disk, but we only care about relative
	 * times in the range of a few minutes (i.e. long enough to sync a
	 * recently-deleted inode to disk), so using the low 32 bits of the
	 * clock (a 68 year range) is enough, see time_before32() */
	dtime = le32_to_cpu(raw_inode->i_dtime);
	now = ktime_get_real_seconds();
	if (buffer_dirty(bh))
		recentcy += RECENTCY_DIRTY;

	if (dtime && time_before32(dtime, now) &&
	    time_before32(now, dtime + recentcy))
		ret = 1;
out:
	brelse(bh);
	return ret;
}

static int find_inode_bit(struct super_block *sb, lfoxfs_group_t group,
			  struct buffer_head *bitmap, unsigned long *ino)
{
	bool check_recently_deleted = LFOXFS_SB(sb)->s_journal == NULL;
	unsigned long recently_deleted_ino = LFOXFS_INODES_PER_GROUP(sb);

next:
	*ino = lfoxfs_find_next_zero_bit((unsigned long *)
				       bitmap->b_data,
				       LFOXFS_INODES_PER_GROUP(sb), *ino);
	if (*ino >= LFOXFS_INODES_PER_GROUP(sb))
		goto not_found;

	if (check_recently_deleted && recently_deleted(sb, group, *ino)) {
		recently_deleted_ino = *ino;
		*ino = *ino + 1;
		if (*ino < LFOXFS_INODES_PER_GROUP(sb))
			goto next;
		goto not_found;
	}
	return 1;
not_found:
	if (recently_deleted_ino >= LFOXFS_INODES_PER_GROUP(sb))
		return 0;
	/*
	 * Not reusing recently deleted inodes is mostly a preference. We don't
	 * want to report ENOSPC or skew allocation patterns because of that.
	 * So return even recently deleted inode if we could find better in the
	 * given range.
	 */
	*ino = recently_deleted_ino;
	return 1;
}

int lfoxfs_mark_inode_used(struct super_block *sb, int ino)
{
	unsigned long max_ino = le32_to_cpu(LFOXFS_SB(sb)->s_es->s_inodes_count);
	struct buffer_head *inode_bitmap_bh = NULL, *group_desc_bh = NULL;
	struct lfoxfs_group_desc *gdp;
	lfoxfs_group_t group;
	int bit;
	int err;

	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_mark_inode_used, sb, ino);

	if (ino < LFOXFS_FIRST_INO(sb) || ino > max_ino)
		return -EFSCORRUPTED;

	group = (ino - 1) / LFOXFS_INODES_PER_GROUP(sb);
	bit = (ino - 1) % LFOXFS_INODES_PER_GROUP(sb);
	inode_bitmap_bh = lfoxfs_read_inode_bitmap(sb, group);
	if (IS_ERR(inode_bitmap_bh))
		return PTR_ERR(inode_bitmap_bh);

	if (lfoxfs_test_bit(bit, inode_bitmap_bh->b_data)) {
		err = 0;
		goto out;
	}

	gdp = lfoxfs_get_group_desc(sb, group, &group_desc_bh);
	if (!gdp) {
		err = -EINVAL;
		goto out;
	}

	lfoxfs_set_bit(bit, inode_bitmap_bh->b_data);

	BUFFER_TRACE(inode_bitmap_bh, "call lfoxfs_handle_dirty_metadata");
	err = lfoxfs_handle_dirty_metadata(NULL, NULL, inode_bitmap_bh);
	if (err) {
		lfoxfs_std_error(sb, err);
		goto out;
	}
	err = sync_dirty_buffer(inode_bitmap_bh);
	if (err) {
		lfoxfs_std_error(sb, err);
		goto out;
	}

	/* We may have to initialize the block bitmap if it isn't already */
	if (lfoxfs_has_group_desc_csum(sb) &&
	    gdp->bg_flags & cpu_to_le16(LFOXFS_BG_BLOCK_UNINIT)) {
		struct buffer_head *block_bitmap_bh;

		block_bitmap_bh = lfoxfs_read_block_bitmap(sb, group);
		if (IS_ERR(block_bitmap_bh)) {
			err = PTR_ERR(block_bitmap_bh);
			goto out;
		}

		BUFFER_TRACE(block_bitmap_bh, "dirty block bitmap");
		err = lfoxfs_handle_dirty_metadata(NULL, NULL, block_bitmap_bh);
		sync_dirty_buffer(block_bitmap_bh);

		/* recheck and clear flag under lock if we still need to */
		lfoxfs_lock_group(sb, group);
		if (lfoxfs_has_group_desc_csum(sb) &&
		    (gdp->bg_flags & cpu_to_le16(LFOXFS_BG_BLOCK_UNINIT))) {
			gdp->bg_flags &= cpu_to_le16(~LFOXFS_BG_BLOCK_UNINIT);
			lfoxfs_free_group_clusters_set(sb, gdp,
				lfoxfs_free_clusters_after_init(sb, group, gdp));
			lfoxfs_block_bitmap_csum_set(sb, gdp, block_bitmap_bh);
			lfoxfs_group_desc_csum_set(sb, group, gdp);
		}
		lfoxfs_unlock_group(sb, group);
		brelse(block_bitmap_bh);

		if (err) {
			lfoxfs_std_error(sb, err);
			goto out;
		}
	}

	/* Update the relevant bg descriptor fields */
	if (lfoxfs_has_group_desc_csum(sb)) {
		int free;

		lfoxfs_lock_group(sb, group); /* while we modify the bg desc */
		free = LFOXFS_INODES_PER_GROUP(sb) -
			lfoxfs_itable_unused_count(sb, gdp);
		if (gdp->bg_flags & cpu_to_le16(LFOXFS_BG_INODE_UNINIT)) {
			gdp->bg_flags &= cpu_to_le16(~LFOXFS_BG_INODE_UNINIT);
			free = 0;
		}

		/*
		 * Check the relative inode number against the last used
		 * relative inode number in this group. if it is greater
		 * we need to update the bg_itable_unused count
		 */
		if (bit >= free)
			lfoxfs_itable_unused_set(sb, gdp,
					(LFOXFS_INODES_PER_GROUP(sb) - bit - 1));
	} else {
		lfoxfs_lock_group(sb, group);
	}

	lfoxfs_free_inodes_set(sb, gdp, lfoxfs_free_inodes_count(sb, gdp) - 1);
	if (lfoxfs_has_group_desc_csum(sb)) {
		lfoxfs_inode_bitmap_csum_set(sb, gdp, inode_bitmap_bh);
		lfoxfs_group_desc_csum_set(sb, group, gdp);
	}

	lfoxfs_unlock_group(sb, group);
	err = lfoxfs_handle_dirty_metadata(NULL, NULL, group_desc_bh);
	sync_dirty_buffer(group_desc_bh);
out:
	brelse(inode_bitmap_bh);
	return err;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_mark_inode_used);

static int lfoxfs_xattr_credits_for_new_inode(struct inode *dir, mode_t mode,
					    bool encrypt)
{
	struct super_block *sb = dir->i_sb;
	int nblocks = 0;
#ifdef CONFIG_LFOXFS_FS_POSIX_ACL
	struct posix_acl *p = get_inode_acl(dir, ACL_TYPE_DEFAULT);

	if (IS_ERR(p))
		return PTR_ERR(p);
	if (p) {
		int acl_size = p->a_count * sizeof(lfoxfs_acl_entry);

		nblocks += (S_ISDIR(mode) ? 2 : 1) *
			__lfoxfs_xattr_set_credits(sb, NULL /* inode */,
						 NULL /* block_bh */, acl_size,
						 true /* is_create */);
		posix_acl_release(p);
	}
#endif

#ifdef CONFIG_SECURITY
	{
		int num_security_xattrs = 1;

#ifdef CONFIG_INTEGRITY
		num_security_xattrs++;
#endif
		/*
		 * We assume that security xattrs are never more than 1k.
		 * In practice they are under 128 bytes.
		 */
		nblocks += num_security_xattrs *
			__lfoxfs_xattr_set_credits(sb, NULL /* inode */,
						 NULL /* block_bh */, 1024,
						 true /* is_create */);
	}
#endif
	if (encrypt)
		nblocks += __lfoxfs_xattr_set_credits(sb,
						    NULL /* inode */,
						    NULL /* block_bh */,
						    FSCRYPT_SET_CONTEXT_MAX_SIZE,
						    true /* is_create */);
	return nblocks;
}

/*
 * There are two policies for allocating an inode.  If the new inode is
 * a directory, then a forward search is made for a block group with both
 * free space and a low directory-to-inode ratio; if that fails, then of
 * the groups with above-average free space, that group with the fewest
 * directories already is chosen.
 *
 * For other inodes, search forward from the parent directory's block
 * group to find a free inode.
 */
struct inode *__lfoxfs_new_inode(const struct mnt_idmap *idmap,
			       handle_t *handle, struct inode *dir,
			       umode_t mode, const struct qstr *qstr,
			       __u32 goal, uid_t *owner, __u32 i_flags,
			       int handle_type, unsigned int line_no,
			       int nblocks)
{
	struct super_block *sb;
	struct buffer_head *inode_bitmap_bh = NULL;
	struct buffer_head *group_desc_bh;
	lfoxfs_group_t ngroups, group = 0;
	unsigned long ino = 0;
	struct inode *inode;
	struct lfoxfs_group_desc *gdp = NULL;
	struct lfoxfs_inode_info *ei;
	struct lfoxfs_sb_info *sbi;
	int ret2, err;
	struct inode *ret;
	lfoxfs_group_t i;
	lfoxfs_group_t flex_group;
	struct lfoxfs_group_info *grp = NULL;
	bool encrypt = false;

	KUNIT_STATIC_STUB_REDIRECT(__lfoxfs_new_inode, idmap, handle, dir, mode,
				   qstr, goal, owner, i_flags, handle_type,
				   line_no, nblocks);

	/* Cannot create files in a deleted directory */
	if (!dir || !dir->i_nlink)
		return ERR_PTR(-EPERM);

	sb = dir->i_sb;
	sbi = LFOXFS_SB(sb);

	ret2 = lfoxfs_emergency_state(sb);
	if (unlikely(ret2))
		return ERR_PTR(ret2);

	ngroups = lfoxfs_get_groups_count(sb);
	trace_lfoxfs_request_inode(dir, mode);
	inode = new_inode(sb);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	ei = LFOXFS_I(inode);

	/*
	 * Initialize owners and quota early so that we don't have to account
	 * for quota initialization worst case in standard inode creating
	 * transaction
	 */
	if (owner) {
		inode->i_mode = mode;
		i_uid_write(inode, owner[0]);
		i_gid_write(inode, owner[1]);
	} else if (test_opt(sb, GRPID)) {
		inode->i_mode = mode;
		inode_fsuid_set(inode, idmap);
		inode->i_gid = dir->i_gid;
	} else
		inode_init_owner(idmap, inode, dir, mode);

	if (lfoxfs_has_feature_project(sb) &&
	    lfoxfs_test_inode_flag(dir, LFOXFS_INODE_PROJINHERIT))
		ei->i_projid = LFOXFS_I(dir)->i_projid;
	else
		ei->i_projid = make_kprojid(&init_user_ns, LFOXFS_DEF_PROJID);

	if (!(i_flags & LFOXFS_EA_INODE_FL)) {
		err = fscrypt_prepare_new_inode(dir, inode, &encrypt);
		if (err)
			goto out;
		if (encrypt)
			i_flags |= LFOXFS_ENCRYPT_FL;
	}

	err = dquot_initialize(inode);
	if (err)
		goto out;

	if (!handle && sbi->s_journal && !(i_flags & LFOXFS_EA_INODE_FL)) {
		ret2 = lfoxfs_xattr_credits_for_new_inode(dir, mode, encrypt);
		if (ret2 < 0) {
			err = ret2;
			goto out;
		}
		nblocks += ret2;
	}

	if (!goal)
		goal = sbi->s_inode_goal;

	if (goal && goal <= le32_to_cpu(sbi->s_es->s_inodes_count)) {
		group = (goal - 1) / LFOXFS_INODES_PER_GROUP(sb);
		ino = (goal - 1) % LFOXFS_INODES_PER_GROUP(sb);
		ret2 = 0;
		goto got_group;
	}

	if (S_ISDIR(mode))
		ret2 = find_group_orlov(sb, dir, &group, mode, qstr);
	else
		ret2 = find_group_other(sb, dir, &group, mode);

got_group:
	LFOXFS_I(dir)->i_last_alloc_group = group;
	err = -ENOSPC;
	if (ret2 == -1)
		goto out;

	/*
	 * Normally we will only go through one pass of this loop,
	 * unless we get unlucky and it turns out the group we selected
	 * had its last inode grabbed by someone else.
	 */
	for (i = 0; i < ngroups; i++, ino = 0) {
		err = -EIO;

		gdp = lfoxfs_get_group_desc(sb, group, &group_desc_bh);
		if (!gdp)
			goto out;

		/*
		 * Check free inodes count before loading bitmap.
		 */
		if (lfoxfs_free_inodes_count(sb, gdp) == 0)
			goto next_group;

		if (!(sbi->s_mount_state & LFOXFS_FC_REPLAY)) {
			grp = lfoxfs_get_group_info(sb, group);
			/*
			 * Skip groups with already-known suspicious inode
			 * tables
			 */
			if (!grp || LFOXFS_MB_GRP_IBITMAP_CORRUPT(grp))
				goto next_group;
		}

		brelse(inode_bitmap_bh);
		inode_bitmap_bh = lfoxfs_read_inode_bitmap(sb, group);
		/* Skip groups with suspicious inode tables */
		if (IS_ERR(inode_bitmap_bh)) {
			inode_bitmap_bh = NULL;
			goto next_group;
		}
		if (!(sbi->s_mount_state & LFOXFS_FC_REPLAY) &&
		    LFOXFS_MB_GRP_IBITMAP_CORRUPT(grp))
			goto next_group;

		ret2 = find_inode_bit(sb, group, inode_bitmap_bh, &ino);
		if (!ret2)
			goto next_group;

		if (group == 0 && (ino + 1) < LFOXFS_FIRST_INO(sb)) {
			lfoxfs_error(sb, "reserved inode found cleared - "
				   "inode=%lu", ino + 1);
			lfoxfs_mark_group_bitmap_corrupted(sb, group,
					LFOXFS_GROUP_INFO_IBITMAP_CORRUPT);
			goto next_group;
		}

		if ((!(sbi->s_mount_state & LFOXFS_FC_REPLAY)) && !handle) {
			BUG_ON(nblocks <= 0);
			handle = __lfoxfs_journal_start_sb(NULL, dir->i_sb,
				 line_no, handle_type, nblocks, 0,
				 lfoxfs_trans_default_revoke_credits(sb));
			if (IS_ERR(handle)) {
				err = PTR_ERR(handle);
				lfoxfs_std_error(sb, err);
				goto out;
			}
		}
		BUFFER_TRACE(inode_bitmap_bh, "get_write_access");
		err = lfoxfs_journal_get_write_access(handle, sb, inode_bitmap_bh,
						    LFOXFS_JTR_NONE);
		if (err) {
			lfoxfs_std_error(sb, err);
			goto out;
		}
		lfoxfs_lock_group(sb, group);
		ret2 = lfoxfs_test_and_set_bit(ino, inode_bitmap_bh->b_data);
		if (ret2) {
			/* Someone already took the bit. Repeat the search
			 * with lock held.
			 */
			ret2 = find_inode_bit(sb, group, inode_bitmap_bh, &ino);
			if (ret2) {
				lfoxfs_set_bit(ino, inode_bitmap_bh->b_data);
				ret2 = 0;
			} else {
				ret2 = 1; /* we didn't grab the inode */
			}
		}
		lfoxfs_unlock_group(sb, group);
		ino++;		/* the inode bitmap is zero-based */
		if (!ret2)
			goto got; /* we grabbed the inode! */

next_group:
		if (++group == ngroups)
			group = 0;
	}
	err = -ENOSPC;
	goto out;

got:
	BUFFER_TRACE(inode_bitmap_bh, "call lfoxfs_handle_dirty_metadata");
	err = lfoxfs_handle_dirty_metadata(handle, NULL, inode_bitmap_bh);
	if (err) {
		lfoxfs_std_error(sb, err);
		goto out;
	}

	BUFFER_TRACE(group_desc_bh, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, group_desc_bh,
					    LFOXFS_JTR_NONE);
	if (err) {
		lfoxfs_std_error(sb, err);
		goto out;
	}

	/* We may have to initialize the block bitmap if it isn't already */
	if (lfoxfs_has_group_desc_csum(sb) &&
	    gdp->bg_flags & cpu_to_le16(LFOXFS_BG_BLOCK_UNINIT)) {
		struct buffer_head *block_bitmap_bh;

		block_bitmap_bh = lfoxfs_read_block_bitmap(sb, group);
		if (IS_ERR(block_bitmap_bh)) {
			err = PTR_ERR(block_bitmap_bh);
			goto out;
		}
		BUFFER_TRACE(block_bitmap_bh, "get block bitmap access");
		err = lfoxfs_journal_get_write_access(handle, sb, block_bitmap_bh,
						    LFOXFS_JTR_NONE);
		if (err) {
			brelse(block_bitmap_bh);
			lfoxfs_std_error(sb, err);
			goto out;
		}

		BUFFER_TRACE(block_bitmap_bh, "dirty block bitmap");
		err = lfoxfs_handle_dirty_metadata(handle, NULL, block_bitmap_bh);

		/* recheck and clear flag under lock if we still need to */
		lfoxfs_lock_group(sb, group);
		if (lfoxfs_has_group_desc_csum(sb) &&
		    (gdp->bg_flags & cpu_to_le16(LFOXFS_BG_BLOCK_UNINIT))) {
			gdp->bg_flags &= cpu_to_le16(~LFOXFS_BG_BLOCK_UNINIT);
			lfoxfs_free_group_clusters_set(sb, gdp,
				lfoxfs_free_clusters_after_init(sb, group, gdp));
			lfoxfs_block_bitmap_csum_set(sb, gdp, block_bitmap_bh);
			lfoxfs_group_desc_csum_set(sb, group, gdp);
		}
		lfoxfs_unlock_group(sb, group);
		brelse(block_bitmap_bh);

		if (err) {
			lfoxfs_std_error(sb, err);
			goto out;
		}
	}

	/* Update the relevant bg descriptor fields */
	if (lfoxfs_has_group_desc_csum(sb)) {
		int free;
		struct lfoxfs_group_info *grp = NULL;

		if (!(sbi->s_mount_state & LFOXFS_FC_REPLAY)) {
			grp = lfoxfs_get_group_info(sb, group);
			if (!grp) {
				err = -EFSCORRUPTED;
				goto out;
			}
			down_read(&grp->alloc_sem); /*
						     * protect vs itable
						     * lazyinit
						     */
		}
		lfoxfs_lock_group(sb, group); /* while we modify the bg desc */
		free = LFOXFS_INODES_PER_GROUP(sb) -
			lfoxfs_itable_unused_count(sb, gdp);
		if (gdp->bg_flags & cpu_to_le16(LFOXFS_BG_INODE_UNINIT)) {
			gdp->bg_flags &= cpu_to_le16(~LFOXFS_BG_INODE_UNINIT);
			free = 0;
		}
		/*
		 * Check the relative inode number against the last used
		 * relative inode number in this group. if it is greater
		 * we need to update the bg_itable_unused count
		 */
		if (ino > free)
			lfoxfs_itable_unused_set(sb, gdp,
					(LFOXFS_INODES_PER_GROUP(sb) - ino));
		if (!(sbi->s_mount_state & LFOXFS_FC_REPLAY))
			up_read(&grp->alloc_sem);
	} else {
		lfoxfs_lock_group(sb, group);
	}

	lfoxfs_free_inodes_set(sb, gdp, lfoxfs_free_inodes_count(sb, gdp) - 1);
	if (S_ISDIR(mode)) {
		lfoxfs_used_dirs_set(sb, gdp, lfoxfs_used_dirs_count(sb, gdp) + 1);
		if (sbi->s_log_groups_per_flex) {
			lfoxfs_group_t f = lfoxfs_flex_group(sbi, group);

			atomic_inc(&sbi_array_rcu_deref(sbi, s_flex_groups,
							f)->used_dirs);
		}
	}
	if (lfoxfs_has_group_desc_csum(sb)) {
		lfoxfs_inode_bitmap_csum_set(sb, gdp, inode_bitmap_bh);
		lfoxfs_group_desc_csum_set(sb, group, gdp);
	}
	lfoxfs_unlock_group(sb, group);

	BUFFER_TRACE(group_desc_bh, "call lfoxfs_handle_dirty_metadata");
	err = lfoxfs_handle_dirty_metadata(handle, NULL, group_desc_bh);
	if (err) {
		lfoxfs_std_error(sb, err);
		goto out;
	}

	percpu_counter_dec(&sbi->s_freeinodes_counter);
	if (S_ISDIR(mode))
		percpu_counter_inc(&sbi->s_dirs_counter);

	if (sbi->s_log_groups_per_flex) {
		flex_group = lfoxfs_flex_group(sbi, group);
		atomic_dec(&sbi_array_rcu_deref(sbi, s_flex_groups,
						flex_group)->free_inodes);
	}

	inode->i_ino = ino + group * LFOXFS_INODES_PER_GROUP(sb);
	/* This is the optimal IO size (for stat), not the fs block size */
	inode->i_blocks = 0;
	simple_inode_init_ts(inode);
	ei->i_crtime = inode_get_mtime(inode);

	memset(ei->i_data, 0, sizeof(ei->i_data));
	ei->i_dir_start_lookup = 0;
	ei->i_disksize = 0;

	/* Don't inherit extent flag from directory, amongst others. */
	ei->i_flags =
		lfoxfs_mask_flags(mode, LFOXFS_I(dir)->i_flags & LFOXFS_FL_INHERITED);
	ei->i_flags |= i_flags;
	ei->i_file_acl = 0;
	ei->i_dtime = 0;
	ei->i_block_group = group;
	ei->i_last_alloc_group = ~0;

	lfoxfs_set_inode_flags(inode, true);
	if (IS_DIRSYNC(inode))
		lfoxfs_handle_sync(handle);
	if (insert_inode_locked(inode) < 0) {
		/*
		 * Likely a bitmap corruption causing inode to be allocated
		 * twice.
		 */
		err = -EIO;
		lfoxfs_error(sb, "failed to insert inode %llu: doubly allocated?",
			   inode->i_ino);
		lfoxfs_mark_group_bitmap_corrupted(sb, group,
					LFOXFS_GROUP_INFO_IBITMAP_CORRUPT);
		goto out;
	}
	inode->i_generation = get_random_u32();

	/* Precompute checksum seed for inode metadata */
	if (lfoxfs_has_feature_metadata_csum(sb)) {
		__u32 csum;
		__le32 inum = cpu_to_le32(inode->i_ino);
		__le32 gen = cpu_to_le32(inode->i_generation);
		csum = lfoxfs_chksum(sbi->s_csum_seed, (__u8 *)&inum,
				   sizeof(inum));
		ei->i_csum_seed = lfoxfs_chksum(csum, (__u8 *)&gen, sizeof(gen));
	}

	lfoxfs_set_inode_state(inode, LFOXFS_STATE_NEW);

	ei->i_extra_isize = sbi->s_want_extra_isize;
	ei->i_inline_off = 0;
	if (lfoxfs_has_feature_inline_data(sb) &&
	    /* Encrypted inodes cannot have inline data */
	    !(ei->i_flags & LFOXFS_ENCRYPT_FL) &&
	    (!(ei->i_flags & (LFOXFS_DAX_FL|LFOXFS_EA_INODE_FL)) || S_ISDIR(mode)))
		lfoxfs_set_inode_state(inode, LFOXFS_STATE_MAY_INLINE_DATA);
	ret = inode;
	err = dquot_alloc_inode(inode);
	if (err)
		goto fail_drop;

	/*
	 * Since the encryption xattr will always be unique, create it first so
	 * that it's less likely to end up in an external xattr block and
	 * prevent its deduplication.
	 */
	if (encrypt) {
		err = fscrypt_set_context(inode, handle);
		if (err)
			goto fail_free_drop;
	}

	if (!(ei->i_flags & LFOXFS_EA_INODE_FL)) {
		err = lfoxfs_init_acl(handle, inode, dir);
		if (err)
			goto fail_free_drop;

		err = lfoxfs_init_security(handle, inode, dir, qstr);
		if (err)
			goto fail_free_drop;
	}

	if (lfoxfs_has_feature_extents(sb)) {
		/* set extent flag only for directory, file and normal symlink*/
		if (S_ISDIR(mode) || S_ISREG(mode) || S_ISLNK(mode)) {
			lfoxfs_set_inode_flag(inode, LFOXFS_INODE_EXTENTS);
			lfoxfs_ext_tree_init(handle, inode);
		}
	}

	lfoxfs_enable_buffered_iomap(inode);
	lfoxfs_set_inode_mapping_order(inode);

	lfoxfs_update_inode_fsync_trans(handle, inode, 1);

	err = lfoxfs_mark_inode_dirty(handle, inode);
	if (err) {
		lfoxfs_std_error(sb, err);
		goto fail_free_drop;
	}

	lfoxfs_debug("allocating inode %llu\n", inode->i_ino);
	trace_lfoxfs_allocate_inode(inode, dir, mode);
	brelse(inode_bitmap_bh);
	return ret;

fail_free_drop:
	dquot_free_inode(inode);
fail_drop:
	clear_nlink(inode);
	unlock_new_inode(inode);
out:
	dquot_drop(inode);
	inode->i_flags |= S_NOQUOTA;
	iput(inode);
	brelse(inode_bitmap_bh);
	return ERR_PTR(err);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(__lfoxfs_new_inode);

/* Verify that we are loading a valid orphan from disk */
struct inode *lfoxfs_orphan_get(struct super_block *sb, unsigned long ino)
{
	unsigned long max_ino = le32_to_cpu(LFOXFS_SB(sb)->s_es->s_inodes_count);
	lfoxfs_group_t block_group;
	int bit;
	struct buffer_head *bitmap_bh = NULL;
	struct inode *inode = NULL;
	int err = -EFSCORRUPTED;

	if (ino < LFOXFS_FIRST_INO(sb) || ino > max_ino)
		goto bad_orphan;

	block_group = (ino - 1) / LFOXFS_INODES_PER_GROUP(sb);
	bit = (ino - 1) % LFOXFS_INODES_PER_GROUP(sb);
	bitmap_bh = lfoxfs_read_inode_bitmap(sb, block_group);
	if (IS_ERR(bitmap_bh))
		return ERR_CAST(bitmap_bh);

	/* Having the inode bit set should be a 100% indicator that this
	 * is a valid orphan (no e2fsck run on fs).  Orphans also include
	 * inodes that were being truncated, so we can't check i_nlink==0.
	 */
	if (!lfoxfs_test_bit(bit, bitmap_bh->b_data))
		goto bad_orphan;

	inode = lfoxfs_iget(sb, ino, LFOXFS_IGET_NORMAL);
	if (IS_ERR(inode)) {
		err = PTR_ERR(inode);
		lfoxfs_error_err(sb, -err,
			       "couldn't read orphan inode %lu (err %d)",
			       ino, err);
		brelse(bitmap_bh);
		return inode;
	}

	/*
	 * If the orphans has i_nlinks > 0 then it should be able to
	 * be truncated, otherwise it won't be removed from the orphan
	 * list during processing and an infinite loop will result.
	 * Similarly, it must not be a bad inode.
	 */
	if ((inode->i_nlink && !lfoxfs_can_truncate(inode)) ||
	    is_bad_inode(inode))
		goto bad_orphan;

	if (NEXT_ORPHAN(inode) > max_ino)
		goto bad_orphan;
	brelse(bitmap_bh);
	return inode;

bad_orphan:
	lfoxfs_error(sb, "bad orphan inode %lu", ino);
	if (bitmap_bh)
		printk(KERN_ERR "lfoxfs_test_bit(bit=%d, block=%llu) = %d\n",
		       bit, (unsigned long long)bitmap_bh->b_blocknr,
		       lfoxfs_test_bit(bit, bitmap_bh->b_data));
	if (inode) {
		printk(KERN_ERR "is_bad_inode(inode)=%d\n",
		       is_bad_inode(inode));
		printk(KERN_ERR "NEXT_ORPHAN(inode)=%u\n",
		       NEXT_ORPHAN(inode));
		printk(KERN_ERR "max_ino=%lu\n", max_ino);
		printk(KERN_ERR "i_nlink=%u\n", inode->i_nlink);
		/* Avoid freeing blocks if we got a bad deleted inode */
		if (inode->i_nlink == 0)
			inode->i_blocks = 0;
		iput(inode);
	}
	brelse(bitmap_bh);
	return ERR_PTR(err);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_orphan_get);

unsigned long lfoxfs_count_free_inodes(struct super_block *sb)
{
	unsigned long desc_count;
	struct lfoxfs_group_desc *gdp;
	lfoxfs_group_t i, ngroups = lfoxfs_get_groups_count(sb);
#ifdef LFOXFSFS_DEBUG
	struct lfoxfs_super_block *es;
	unsigned long bitmap_count, x;
	struct buffer_head *bitmap_bh = NULL;

	es = LFOXFS_SB(sb)->s_es;
	desc_count = 0;
	bitmap_count = 0;
	gdp = NULL;
	for (i = 0; i < ngroups; i++) {
		gdp = lfoxfs_get_group_desc(sb, i, NULL);
		if (!gdp)
			continue;
		desc_count += lfoxfs_free_inodes_count(sb, gdp);
		brelse(bitmap_bh);
		bitmap_bh = lfoxfs_read_inode_bitmap(sb, i);
		if (IS_ERR(bitmap_bh)) {
			bitmap_bh = NULL;
			continue;
		}

		x = lfoxfs_count_free(bitmap_bh->b_data,
				    LFOXFS_INODES_PER_GROUP(sb) / 8);
		printk(KERN_DEBUG "group %lu: stored = %d, counted = %lu\n",
			(unsigned long) i, lfoxfs_free_inodes_count(sb, gdp), x);
		bitmap_count += x;
	}
	brelse(bitmap_bh);
	printk(KERN_DEBUG "lfoxfs_count_free_inodes: "
	       "stored = %u, computed = %lu, %lu\n",
	       le32_to_cpu(es->s_free_inodes_count), desc_count, bitmap_count);
	return desc_count;
#else
	desc_count = 0;
	for (i = 0; i < ngroups; i++) {
		gdp = lfoxfs_get_group_desc(sb, i, NULL);
		if (!gdp)
			continue;
		desc_count += lfoxfs_free_inodes_count(sb, gdp);
		cond_resched();
	}
	return desc_count;
#endif
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_count_free_inodes);

/* Called at mount-time, super-block is locked */
unsigned long lfoxfs_count_dirs(struct super_block * sb)
{
	unsigned long count = 0;
	lfoxfs_group_t i, ngroups = lfoxfs_get_groups_count(sb);

	for (i = 0; i < ngroups; i++) {
		struct lfoxfs_group_desc *gdp = lfoxfs_get_group_desc(sb, i, NULL);
		if (!gdp)
			continue;
		count += lfoxfs_used_dirs_count(sb, gdp);
	}
	return count;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_count_dirs);

int lfoxfs_itable_zeroout(struct super_block *sb, lfoxfs_fsblk_t blk, int num,
			int barrier)
{
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_itable_zeroout, sb, blk, num, barrier);

	ret = sb_issue_zeroout(sb, blk, num, GFP_NOFS);
	if (ret < 0)
		return ret;
	if (barrier) {
		ret = blkdev_issue_flush(sb->s_bdev);
		if (ret)
			return ret;
	}
	return 0;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_itable_zeroout);

/*
 * Zeroes not yet zeroed inode table - just write zeroes through the whole
 * inode table. Must be called without any spinlock held. The only place
 * where it is called from on active part of filesystem is lfoxfslazyinit
 * thread, so we do not need any special locks, however we have to prevent
 * inode allocation from the current group, so we take alloc_sem lock, to
 * block lfoxfs_new_inode() until we are finished.
 */
int lfoxfs_init_inode_table(struct super_block *sb, lfoxfs_group_t group,
				 int barrier)
{
	struct lfoxfs_group_info *grp = lfoxfs_get_group_info(sb, group);
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_group_desc *gdp = NULL;
	struct buffer_head *group_desc_bh;
	handle_t *handle;
	lfoxfs_fsblk_t blk;
	int num, ret = 0, used_blks = 0;
	unsigned long used_inos = 0;

	gdp = lfoxfs_get_group_desc(sb, group, &group_desc_bh);
	if (!gdp || !grp)
		goto out;

	/*
	 * We do not need to lock this, because we are the only one
	 * handling this flag.
	 */
	if (gdp->bg_flags & cpu_to_le16(LFOXFS_BG_INODE_ZEROED))
		goto out;

	handle = lfoxfs_journal_start_sb(sb, LFOXFS_HT_MISC, 1);
	if (IS_ERR(handle)) {
		ret = PTR_ERR(handle);
		goto out;
	}

	down_write(&grp->alloc_sem);
	/*
	 * If inode bitmap was already initialized there may be some
	 * used inodes so we need to skip blocks with used inodes in
	 * inode table.
	 */
	if (!(gdp->bg_flags & cpu_to_le16(LFOXFS_BG_INODE_UNINIT))) {
		used_inos = LFOXFS_INODES_PER_GROUP(sb) -
			    lfoxfs_itable_unused_count(sb, gdp);
		used_blks = DIV_ROUND_UP(used_inos, sbi->s_inodes_per_block);

		/* Bogus inode unused count? */
		if (used_blks < 0 || used_blks > sbi->s_itb_per_group) {
			lfoxfs_error(sb, "Something is wrong with group %u: "
				   "used itable blocks: %d; "
				   "itable unused count: %u",
				   group, used_blks,
				   lfoxfs_itable_unused_count(sb, gdp));
			ret = 1;
			goto err_out;
		}

		used_inos += group * LFOXFS_INODES_PER_GROUP(sb);
		/*
		 * Are there some uninitialized inodes in the inode table
		 * before the first normal inode?
		 */
		if ((used_blks != sbi->s_itb_per_group) &&
		     (used_inos < LFOXFS_FIRST_INO(sb))) {
			lfoxfs_error(sb, "Something is wrong with group %u: "
				   "itable unused count: %u; "
				   "itables initialized count: %ld",
				   group, lfoxfs_itable_unused_count(sb, gdp),
				   used_inos);
			ret = 1;
			goto err_out;
		}
	}

	blk = lfoxfs_inode_table(sb, gdp) + used_blks;
	num = sbi->s_itb_per_group - used_blks;

	BUFFER_TRACE(group_desc_bh, "get_write_access");
	ret = lfoxfs_journal_get_write_access(handle, sb, group_desc_bh,
					    LFOXFS_JTR_NONE);
	if (ret)
		goto err_out;

	/*
	 * Skip zeroout if the inode table is full. But we set the ZEROED
	 * flag anyway, because obviously, when it is full it does not need
	 * further zeroing.
	 */
	if (unlikely(num == 0))
		goto skip_zeroout;

	lfoxfs_debug("going to zero out inode table in group %d\n",
		   group);
	ret = lfoxfs_itable_zeroout(sb, blk, num, barrier);
	if (ret)
		goto err_out;

skip_zeroout:
	lfoxfs_lock_group(sb, group);
	gdp->bg_flags |= cpu_to_le16(LFOXFS_BG_INODE_ZEROED);
	lfoxfs_group_desc_csum_set(sb, group, gdp);
	lfoxfs_unlock_group(sb, group);

	BUFFER_TRACE(group_desc_bh,
		     "call lfoxfs_handle_dirty_metadata");
	ret = lfoxfs_handle_dirty_metadata(handle, NULL,
					 group_desc_bh);

err_out:
	up_write(&grp->alloc_sem);
	lfoxfs_journal_stop(handle);
out:
	return ret;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_init_inode_table);

#if IS_ENABLED(CONFIG_LFOXFS_KUNIT_TESTS)
int lfoxfs_validate_inode_bitmap_test(struct super_block *sb,
				    struct lfoxfs_group_desc *desc,
				    lfoxfs_group_t block_group,
				    struct buffer_head *bh)
{
	return lfoxfs_validate_inode_bitmap(sb, desc, block_group, bh);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_validate_inode_bitmap_test);

struct buffer_head *lfoxfs_read_inode_bitmap_test(struct super_block *sb,
						lfoxfs_group_t block_group)
{
	return lfoxfs_read_inode_bitmap(sb, block_group);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_read_inode_bitmap_test);

int lfoxfs_find_group_orlov_test(struct super_block *sb, struct inode *parent,
			       lfoxfs_group_t *group, umode_t mode,
			       const struct qstr *qstr)
{
	return find_group_orlov(sb, parent, group, mode, qstr);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_find_group_orlov_test);

int lfoxfs_find_group_other_test(struct super_block *sb, struct inode *parent,
			       lfoxfs_group_t *group, umode_t mode)
{
	return find_group_other(sb, parent, group, mode);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_find_group_other_test);

int lfoxfs_recently_deleted_test(struct super_block *sb, lfoxfs_group_t group,
			       int ino)
{
	return recently_deleted(sb, group, ino);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_recently_deleted_test);

int lfoxfs_find_inode_bit_test(struct super_block *sb, lfoxfs_group_t group,
			     struct buffer_head *bitmap, unsigned long *ino)
{
	return find_inode_bit(sb, group, bitmap, ino);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_find_inode_bit_test);

int lfoxfs_xattr_credits_for_new_inode_test(struct inode *dir, mode_t mode,
					  bool encrypt)
{
	return lfoxfs_xattr_credits_for_new_inode(dir, mode, encrypt);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_xattr_credits_for_new_inode_test);
#endif
