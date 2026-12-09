// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/lfoxfs/resize.c
 *
 * Support for resizing an lfoxfs filesystem while it is mounted.
 *
 * Copyright (C) 2001, 2002 Andreas Dilger <adilger@clusterfs.com>
 *
 * This could probably be made into a module, because it is not often in use.
 */


#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/jiffies.h>
#include <kunit/static_stub.h>

#include "lfoxfs_jbd2.h"

struct lfoxfs_rcu_ptr {
	struct rcu_head rcu;
	void *ptr;
};

static void lfoxfs_rcu_ptr_callback(struct rcu_head *head)
{
	struct lfoxfs_rcu_ptr *ptr;

	ptr = container_of(head, struct lfoxfs_rcu_ptr, rcu);
	kvfree(ptr->ptr);
	kfree(ptr);
}

void lfoxfs_kvfree_array_rcu(void *to_free)
{
	struct lfoxfs_rcu_ptr *ptr = kzalloc_obj(*ptr);

	if (ptr) {
		ptr->ptr = to_free;
		call_rcu(&ptr->rcu, lfoxfs_rcu_ptr_callback);
		return;
	}
	synchronize_rcu();
	kvfree(to_free);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_kvfree_array_rcu);

int lfoxfs_resize_issue_zeroout(struct super_block *sb, sector_t blk,
			      sector_t nr_blks, gfp_t gfp_mask)
{
	KUNIT_STATIC_STUB_REDIRECT(lfoxfs_resize_issue_zeroout, sb, blk,
				   nr_blks, gfp_mask);
	return sb_issue_zeroout(sb, blk, nr_blks, gfp_mask);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_resize_issue_zeroout);

int lfoxfs_resize_begin(struct super_block *sb)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	int ret = 0;

	if (!capable(CAP_SYS_RESOURCE))
		return -EPERM;

	/*
	 * If the reserved GDT blocks is non-zero, the resize_inode feature
	 * should always be set.
	 */
	if (sbi->s_es->s_reserved_gdt_blocks &&
	    !lfoxfs_has_feature_resize_inode(sb)) {
		lfoxfs_error(sb, "resize_inode disabled but reserved GDT blocks non-zero");
		return -EFSCORRUPTED;
	}

	/*
	 * If we are not using the primary superblock/GDT copy don't resize,
         * because the user tools have no way of handling this.  Probably a
         * bad time to do it anyways.
         */
	if (LFOXFS_B2C(sbi, sbi->s_sbh->b_blocknr) !=
	    le32_to_cpu(sbi->s_es->s_first_data_block)) {
		lfoxfs_warning(sb, "won't resize using backup superblock at %llu",
			(unsigned long long)sbi->s_sbh->b_blocknr);
		return -EPERM;
	}

	/*
	 * We are not allowed to do online-resizing on a filesystem mounted
	 * with error, because it can destroy the filesystem easily.
	 */
	if (sbi->s_mount_state & LFOXFS_ERROR_FS) {
		lfoxfs_warning(sb, "There are errors in the filesystem, "
			     "so online resizing is not allowed");
		return -EPERM;
	}

	if (lfoxfs_has_feature_sparse_super2(sb)) {
		lfoxfs_msg(sb, KERN_ERR, "Online resizing not supported with sparse_super2");
		return -EOPNOTSUPP;
	}

	if (test_and_set_bit_lock(LFOXFS_FLAGS_RESIZING,
				  &sbi->s_lfoxfs_flags))
		ret = -EBUSY;

	return ret;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_resize_begin);

int lfoxfs_resize_end(struct super_block *sb, bool update_backups)
{
	clear_bit_unlock(LFOXFS_FLAGS_RESIZING, &LFOXFS_SB(sb)->s_lfoxfs_flags);
	smp_mb__after_atomic();
	if (update_backups)
		return lfoxfs_update_overhead(sb, true);
	return 0;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_resize_end);

static lfoxfs_grpblk_t lfoxfs_group_overhead_blocks(struct super_block *sb,
						lfoxfs_group_t group) {
	lfoxfs_grpblk_t overhead;
	overhead = lfoxfs_bg_num_gdb(sb, group);
	if (lfoxfs_bg_has_super(sb, group))
		overhead += 1 +
			  le16_to_cpu(LFOXFS_SB(sb)->s_es->s_reserved_gdt_blocks);
	return overhead;
}

#define outside(b, first, last)	((b) < (first) || (b) >= (last))
#define inside(b, first, last)	((b) >= (first) && (b) < (last))

static int verify_group_input(struct super_block *sb,
			      struct lfoxfs_new_group_data *input)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	lfoxfs_fsblk_t start = lfoxfs_blocks_count(es);
	lfoxfs_fsblk_t end = start + input->blocks_count;
	lfoxfs_group_t group = input->group;
	lfoxfs_fsblk_t itend = input->inode_table + sbi->s_itb_per_group;
	unsigned overhead;
	lfoxfs_fsblk_t metaend;
	struct buffer_head *bh = NULL;
	lfoxfs_grpblk_t free_blocks_count, offset;
	int err = -EINVAL;

	if (group != sbi->s_groups_count) {
		lfoxfs_warning(sb, "Cannot add at group %u (only %u groups)",
			     input->group, sbi->s_groups_count);
		return -EINVAL;
	}

	overhead = lfoxfs_group_overhead_blocks(sb, group);
	metaend = start + overhead;
	free_blocks_count = input->blocks_count - 2 - overhead -
			    sbi->s_itb_per_group;
	input->free_clusters_count = LFOXFS_B2C(sbi, free_blocks_count);

	if (test_opt(sb, DEBUG))
		printk(KERN_DEBUG "LFOXFS-fs: adding %s group %u: %u blocks "
		       "(%d free, %u reserved)\n",
		       lfoxfs_bg_has_super(sb, input->group) ? "normal" :
		       "no-super", input->group, input->blocks_count,
		       free_blocks_count, input->reserved_blocks);

	lfoxfs_get_group_no_and_offset(sb, start, NULL, &offset);
	if (offset != 0)
			lfoxfs_warning(sb, "Last group not full");
	else if (input->reserved_blocks > input->blocks_count / 5)
		lfoxfs_warning(sb, "Reserved blocks too high (%u)",
			     input->reserved_blocks);
	else if (free_blocks_count < 0)
		lfoxfs_warning(sb, "Bad blocks count %u",
			     input->blocks_count);
	else if (IS_ERR(bh = lfoxfs_sb_bread(sb, end - 1, 0))) {
		err = PTR_ERR(bh);
		bh = NULL;
		lfoxfs_warning(sb, "Cannot read last block (%llu)",
			     end - 1);
	} else if (outside(input->block_bitmap, start, end))
		lfoxfs_warning(sb, "Block bitmap not in group (block %llu)",
			     (unsigned long long)input->block_bitmap);
	else if (outside(input->inode_bitmap, start, end))
		lfoxfs_warning(sb, "Inode bitmap not in group (block %llu)",
			     (unsigned long long)input->inode_bitmap);
	else if (outside(input->inode_table, start, end) ||
		 outside(itend - 1, start, end))
		lfoxfs_warning(sb, "Inode table not in group (blocks %llu-%llu)",
			     (unsigned long long)input->inode_table, itend - 1);
	else if (input->inode_bitmap == input->block_bitmap)
		lfoxfs_warning(sb, "Block bitmap same as inode bitmap (%llu)",
			     (unsigned long long)input->block_bitmap);
	else if (inside(input->block_bitmap, input->inode_table, itend))
		lfoxfs_warning(sb, "Block bitmap (%llu) in inode table "
			     "(%llu-%llu)",
			     (unsigned long long)input->block_bitmap,
			     (unsigned long long)input->inode_table, itend - 1);
	else if (inside(input->inode_bitmap, input->inode_table, itend))
		lfoxfs_warning(sb, "Inode bitmap (%llu) in inode table "
			     "(%llu-%llu)",
			     (unsigned long long)input->inode_bitmap,
			     (unsigned long long)input->inode_table, itend - 1);
	else if (inside(input->block_bitmap, start, metaend))
		lfoxfs_warning(sb, "Block bitmap (%llu) in GDT table (%llu-%llu)",
			     (unsigned long long)input->block_bitmap,
			     start, metaend - 1);
	else if (inside(input->inode_bitmap, start, metaend))
		lfoxfs_warning(sb, "Inode bitmap (%llu) in GDT table (%llu-%llu)",
			     (unsigned long long)input->inode_bitmap,
			     start, metaend - 1);
	else if (inside(input->inode_table, start, metaend) ||
		 inside(itend - 1, start, metaend))
		lfoxfs_warning(sb, "Inode table (%llu-%llu) overlaps GDT table "
			     "(%llu-%llu)",
			     (unsigned long long)input->inode_table,
			     itend - 1, start, metaend - 1);
	else
		err = 0;
	brelse(bh);

	return err;
}

/*
 * Avoiding memory allocation failures due to too many groups added each time.
 */
#define MAX_RESIZE_BG				16384

/*
 * alloc_flex_gd() allocates an lfoxfs_new_flex_group_data that satisfies the
 * resizing from @o_group to @n_group, its size is typically @flexbg_size.
 *
 * Returns NULL on failure otherwise address of the allocated structure.
 */
static struct lfoxfs_new_flex_group_data *alloc_flex_gd(unsigned int flexbg_size,
				lfoxfs_group_t o_group, lfoxfs_group_t n_group)
{
	lfoxfs_group_t last_group;
	unsigned int max_resize_bg;
	struct lfoxfs_new_flex_group_data *flex_gd;

	flex_gd = kmalloc_obj(*flex_gd, GFP_NOFS);
	if (flex_gd == NULL)
		goto out3;

	max_resize_bg = umin(flexbg_size, MAX_RESIZE_BG);
	flex_gd->resize_bg = max_resize_bg;

	/* Avoid allocating large 'groups' array if not needed */
	last_group = o_group | (flex_gd->resize_bg - 1);
	if (n_group <= last_group)
		flex_gd->resize_bg = 1 << fls(n_group - o_group);
	else if (n_group - last_group < flex_gd->resize_bg)
		flex_gd->resize_bg = 1 << max(fls(last_group - o_group),
					      fls(n_group - last_group));

	if (WARN_ON_ONCE(flex_gd->resize_bg > max_resize_bg))
		flex_gd->resize_bg = max_resize_bg;

	flex_gd->groups = kmalloc_objs(struct lfoxfs_new_group_data,
				       flex_gd->resize_bg, GFP_NOFS);
	if (flex_gd->groups == NULL)
		goto out2;

	flex_gd->bg_flags = kmalloc_objs(__u16, flex_gd->resize_bg, GFP_NOFS);
	if (flex_gd->bg_flags == NULL)
		goto out1;

	return flex_gd;

out1:
	kfree(flex_gd->groups);
out2:
	kfree(flex_gd);
out3:
	return NULL;
}

static void free_flex_gd(struct lfoxfs_new_flex_group_data *flex_gd)
{
	kfree(flex_gd->bg_flags);
	kfree(flex_gd->groups);
	kfree(flex_gd);
}

/*
 * lfoxfs_alloc_group_tables() allocates block bitmaps, inode bitmaps
 * and inode tables for a flex group.
 *
 * This function is used by 64bit-resize.  Note that this function allocates
 * group tables from the 1st group of groups contained by @flexgd, which may
 * be a partial of a flex group.
 *
 * @sb: super block of fs to which the groups belongs
 *
 * Returns 0 on a successful allocation of the metadata blocks in the
 * block group.
 */
static int lfoxfs_alloc_group_tables(struct super_block *sb,
				struct lfoxfs_new_flex_group_data *flex_gd,
				unsigned int flexbg_size)
{
	struct lfoxfs_new_group_data *group_data = flex_gd->groups;
	lfoxfs_fsblk_t start_blk;
	lfoxfs_fsblk_t last_blk;
	lfoxfs_group_t src_group;
	lfoxfs_group_t bb_index = 0;
	lfoxfs_group_t ib_index = 0;
	lfoxfs_group_t it_index = 0;
	lfoxfs_group_t group;
	lfoxfs_group_t last_group;
	unsigned overhead;
	__u16 uninit_mask = (flexbg_size > 1) ? ~LFOXFS_BG_BLOCK_UNINIT : ~0;
	int i;

	BUG_ON(flex_gd->count == 0 || group_data == NULL);

	src_group = group_data[0].group;
	last_group  = src_group + flex_gd->count - 1;

	BUG_ON((flexbg_size > 1) && ((src_group & ~(flexbg_size - 1)) !=
	       (last_group & ~(flexbg_size - 1))));
next_group:
	group = group_data[0].group;
	if (src_group >= group_data[0].group + flex_gd->count)
		return -ENOSPC;
	start_blk = lfoxfs_group_first_block_no(sb, src_group);
	last_blk = start_blk + group_data[src_group - group].blocks_count;

	overhead = lfoxfs_group_overhead_blocks(sb, src_group);

	start_blk += overhead;

	/* We collect contiguous blocks as much as possible. */
	src_group++;
	for (; src_group <= last_group; src_group++) {
		overhead = lfoxfs_group_overhead_blocks(sb, src_group);
		if (overhead == 0)
			last_blk += group_data[src_group - group].blocks_count;
		else
			break;
	}

	/* Allocate block bitmaps */
	for (; bb_index < flex_gd->count; bb_index++) {
		if (start_blk >= last_blk)
			goto next_group;
		group_data[bb_index].block_bitmap = start_blk++;
		group = lfoxfs_get_group_number(sb, start_blk - 1);
		group -= group_data[0].group;
		group_data[group].mdata_blocks++;
		flex_gd->bg_flags[group] &= uninit_mask;
	}

	/* Allocate inode bitmaps */
	for (; ib_index < flex_gd->count; ib_index++) {
		if (start_blk >= last_blk)
			goto next_group;
		group_data[ib_index].inode_bitmap = start_blk++;
		group = lfoxfs_get_group_number(sb, start_blk - 1);
		group -= group_data[0].group;
		group_data[group].mdata_blocks++;
		flex_gd->bg_flags[group] &= uninit_mask;
	}

	/* Allocate inode tables */
	for (; it_index < flex_gd->count; it_index++) {
		unsigned int itb = LFOXFS_SB(sb)->s_itb_per_group;
		lfoxfs_fsblk_t next_group_start;

		if (start_blk + itb > last_blk)
			goto next_group;
		group_data[it_index].inode_table = start_blk;
		group = lfoxfs_get_group_number(sb, start_blk);
		next_group_start = lfoxfs_group_first_block_no(sb, group + 1);
		group -= group_data[0].group;

		if (start_blk + itb > next_group_start) {
			flex_gd->bg_flags[group + 1] &= uninit_mask;
			overhead = start_blk + itb - next_group_start;
			group_data[group + 1].mdata_blocks += overhead;
			itb -= overhead;
		}

		group_data[group].mdata_blocks += itb;
		flex_gd->bg_flags[group] &= uninit_mask;
		start_blk += LFOXFS_SB(sb)->s_itb_per_group;
	}

	/* Update free clusters count to exclude metadata blocks */
	for (i = 0; i < flex_gd->count; i++) {
		group_data[i].free_clusters_count -=
				LFOXFS_NUM_B2C(LFOXFS_SB(sb),
					     group_data[i].mdata_blocks);
	}

	if (test_opt(sb, DEBUG)) {
		int i;
		group = group_data[0].group;

		printk(KERN_DEBUG "LFOXFS-fs: adding a flex group with "
		       "%u groups, flexbg size is %u:\n", flex_gd->count,
		       flexbg_size);

		for (i = 0; i < flex_gd->count; i++) {
			lfoxfs_debug(
			       "adding %s group %u: %u blocks (%u free, %u mdata blocks)\n",
			       lfoxfs_bg_has_super(sb, group + i) ? "normal" :
			       "no-super", group + i,
			       group_data[i].blocks_count,
			       group_data[i].free_clusters_count,
			       group_data[i].mdata_blocks);
		}
	}
	return 0;
}

static struct buffer_head *bclean(handle_t *handle, struct super_block *sb,
				  lfoxfs_fsblk_t blk)
{
	struct buffer_head *bh;
	int err;

	bh = lfoxfs_sb_getblk(sb, blk);
	if (unlikely(!bh))
		return ERR_PTR(-ENOMEM);
	BUFFER_TRACE(bh, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, bh, LFOXFS_JTR_NONE);
	if (err) {
		brelse(bh);
		bh = ERR_PTR(err);
	} else {
		memset(bh->b_data, 0, sb->s_blocksize);
		set_buffer_uptodate(bh);
	}

	return bh;
}

static int lfoxfs_resize_ensure_credits_batch(handle_t *handle, int credits)
{
	return lfoxfs_journal_ensure_credits_fn(handle, credits,
		LFOXFS_MAX_TRANS_DATA, 0, 0);
}

/*
 * set_flexbg_block_bitmap() mark clusters [@first_cluster, @last_cluster] used.
 *
 * Helper function for lfoxfs_setup_new_group_blocks() which set .
 *
 * @sb: super block
 * @handle: journal handle
 * @flex_gd: flex group data
 */
static int set_flexbg_block_bitmap(struct super_block *sb, handle_t *handle,
			struct lfoxfs_new_flex_group_data *flex_gd,
			lfoxfs_fsblk_t first_cluster, lfoxfs_fsblk_t last_cluster)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	lfoxfs_group_t count = last_cluster - first_cluster + 1;
	lfoxfs_group_t count2;

	lfoxfs_debug("mark clusters [%llu-%llu] used\n", first_cluster,
		   last_cluster);
	for (; count > 0; count -= count2, first_cluster += count2) {
		lfoxfs_fsblk_t start;
		struct buffer_head *bh;
		lfoxfs_group_t group;
		int err;

		group = lfoxfs_get_group_number(sb, LFOXFS_C2B(sbi, first_cluster));
		start = LFOXFS_B2C(sbi, lfoxfs_group_first_block_no(sb, group));
		group -= flex_gd->groups[0].group;

		count2 = LFOXFS_CLUSTERS_PER_GROUP(sb) - (first_cluster - start);
		if (count2 > count)
			count2 = count;

		if (flex_gd->bg_flags[group] & LFOXFS_BG_BLOCK_UNINIT) {
			BUG_ON(flex_gd->count > 1);
			continue;
		}

		err = lfoxfs_resize_ensure_credits_batch(handle, 1);
		if (err < 0)
			return err;

		bh = lfoxfs_sb_getblk(sb, flex_gd->groups[group].block_bitmap);
		if (unlikely(!bh))
			return -ENOMEM;

		BUFFER_TRACE(bh, "get_write_access");
		err = lfoxfs_journal_get_write_access(handle, sb, bh,
						    LFOXFS_JTR_NONE);
		if (err) {
			brelse(bh);
			return err;
		}
		lfoxfs_debug("mark block bitmap %#04llx (+%llu/%u)\n",
			   first_cluster, first_cluster - start, count2);
		lfoxfs_mb_set_bits(bh->b_data, first_cluster - start, count2);

		err = lfoxfs_handle_dirty_metadata(handle, NULL, bh);
		brelse(bh);
		if (unlikely(err))
			return err;
	}

	return 0;
}

/*
 * Set up the block and inode bitmaps, and the inode table for the new groups.
 * This doesn't need to be part of the main transaction, since we are only
 * changing blocks outside the actual filesystem.  We still do journaling to
 * ensure the recovery is correct in case of a failure just after resize.
 * If any part of this fails, we simply abort the resize.
 *
 * setup_new_flex_group_blocks handles a flex group as follow:
 *  1. copy super block and GDT, and initialize group tables if necessary.
 *     In this step, we only set bits in blocks bitmaps for blocks taken by
 *     super block and GDT.
 *  2. allocate group tables in block bitmaps, that is, set bits in block
 *     bitmap for blocks taken by group tables.
 */
static int setup_new_flex_group_blocks(struct super_block *sb,
				struct lfoxfs_new_flex_group_data *flex_gd)
{
	int group_table_count[] = {1, 1, LFOXFS_SB(sb)->s_itb_per_group};
	lfoxfs_fsblk_t start;
	lfoxfs_fsblk_t block;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	struct lfoxfs_new_group_data *group_data = flex_gd->groups;
	__u16 *bg_flags = flex_gd->bg_flags;
	handle_t *handle;
	lfoxfs_group_t group, count;
	struct buffer_head *bh = NULL;
	int reserved_gdb, i, j, err = 0, err2;
	int meta_bg;

	BUG_ON(!flex_gd->count || !group_data ||
	       group_data[0].group != sbi->s_groups_count);

	reserved_gdb = le16_to_cpu(es->s_reserved_gdt_blocks);
	meta_bg = lfoxfs_has_feature_meta_bg(sb);

	/* This transaction may be extended/restarted along the way */
	handle = lfoxfs_journal_start_sb(sb, LFOXFS_HT_RESIZE, LFOXFS_MAX_TRANS_DATA);
	if (IS_ERR(handle))
		return PTR_ERR(handle);

	group = group_data[0].group;
	for (i = 0; i < flex_gd->count; i++, group++) {
		unsigned long gdblocks;
		lfoxfs_grpblk_t overhead;

		gdblocks = lfoxfs_bg_num_gdb(sb, group);
		start = lfoxfs_group_first_block_no(sb, group);

		if (meta_bg == 0 && !lfoxfs_bg_has_super(sb, group))
			goto handle_itb;

		if (meta_bg == 1)
			goto handle_itb;

		block = start + lfoxfs_bg_has_super(sb, group);
		/* Copy all of the GDT blocks into the backup in this group */
		for (j = 0; j < gdblocks; j++, block++) {
			struct buffer_head *gdb;

			lfoxfs_debug("update backup group %#04llx\n", block);
			err = lfoxfs_resize_ensure_credits_batch(handle, 1);
			if (err < 0)
				goto out;

			gdb = lfoxfs_sb_getblk(sb, block);
			if (unlikely(!gdb)) {
				err = -ENOMEM;
				goto out;
			}

			BUFFER_TRACE(gdb, "get_write_access");
			err = lfoxfs_journal_get_write_access(handle, sb, gdb,
							    LFOXFS_JTR_NONE);
			if (err) {
				brelse(gdb);
				goto out;
			}
			memcpy(gdb->b_data, sbi_array_rcu_deref(sbi,
				s_group_desc, j)->b_data, gdb->b_size);
			set_buffer_uptodate(gdb);

			err = lfoxfs_handle_dirty_metadata(handle, NULL, gdb);
			if (unlikely(err)) {
				brelse(gdb);
				goto out;
			}
			brelse(gdb);
		}

		/* Zero out all of the reserved backup group descriptor
		 * table blocks
		 */
		if (lfoxfs_bg_has_super(sb, group)) {
			err = lfoxfs_resize_issue_zeroout(sb, gdblocks + start + 1,
							reserved_gdb, GFP_NOFS);
			if (err)
				goto out;
		}

handle_itb:
		/* Initialize group tables of the group @group */
		if (!(bg_flags[i] & LFOXFS_BG_INODE_ZEROED))
			goto handle_bb;

		/* Zero out all of the inode table blocks */
		block = group_data[i].inode_table;
		lfoxfs_debug("clear inode table blocks %#04llx -> %#04lx\n",
			   block, sbi->s_itb_per_group);
		err = lfoxfs_resize_issue_zeroout(sb, block, sbi->s_itb_per_group,
						GFP_NOFS);
		if (err)
			goto out;

handle_bb:
		if (bg_flags[i] & LFOXFS_BG_BLOCK_UNINIT)
			goto handle_ib;

		/* Initialize block bitmap of the @group */
		block = group_data[i].block_bitmap;
		err = lfoxfs_resize_ensure_credits_batch(handle, 1);
		if (err < 0)
			goto out;

		bh = bclean(handle, sb, block);
		if (IS_ERR(bh)) {
			err = PTR_ERR(bh);
			goto out;
		}
		overhead = lfoxfs_group_overhead_blocks(sb, group);
		if (overhead != 0) {
			lfoxfs_debug("mark backup superblock %#04llx (+0)\n",
				   start);
			lfoxfs_mb_set_bits(bh->b_data, 0,
				      LFOXFS_NUM_B2C(sbi, overhead));
		}
		lfoxfs_mark_bitmap_end(LFOXFS_B2C(sbi, group_data[i].blocks_count),
				     sb->s_blocksize * 8, bh->b_data);
		err = lfoxfs_handle_dirty_metadata(handle, NULL, bh);
		brelse(bh);
		if (err)
			goto out;

handle_ib:
		if (bg_flags[i] & LFOXFS_BG_INODE_UNINIT)
			continue;

		/* Initialize inode bitmap of the @group */
		block = group_data[i].inode_bitmap;
		err = lfoxfs_resize_ensure_credits_batch(handle, 1);
		if (err < 0)
			goto out;
		/* Mark unused entries in inode bitmap used */
		bh = bclean(handle, sb, block);
		if (IS_ERR(bh)) {
			err = PTR_ERR(bh);
			goto out;
		}

		lfoxfs_mark_bitmap_end(LFOXFS_INODES_PER_GROUP(sb),
				     sb->s_blocksize * 8, bh->b_data);
		err = lfoxfs_handle_dirty_metadata(handle, NULL, bh);
		brelse(bh);
		if (err)
			goto out;
	}

	/* Mark group tables in block bitmap */
	for (j = 0; j < GROUP_TABLE_COUNT; j++) {
		count = group_table_count[j];
		start = (&group_data[0].block_bitmap)[j];
		block = start;
		for (i = 1; i < flex_gd->count; i++) {
			block += group_table_count[j];
			if (block == (&group_data[i].block_bitmap)[j]) {
				count += group_table_count[j];
				continue;
			}
			err = set_flexbg_block_bitmap(sb, handle,
						      flex_gd,
						      LFOXFS_B2C(sbi, start),
						      LFOXFS_B2C(sbi,
							       start + count
							       - 1));
			if (err)
				goto out;
			count = group_table_count[j];
			start = (&group_data[i].block_bitmap)[j];
			block = start;
		}

		err = set_flexbg_block_bitmap(sb, handle,
				flex_gd,
				LFOXFS_B2C(sbi, start),
				LFOXFS_B2C(sbi,
					start + count
					- 1));
		if (err)
			goto out;
	}

out:
	err2 = lfoxfs_journal_stop(handle);
	if (err2 && !err)
		err = err2;

	return err;
}

/*
 * Iterate through the groups which hold BACKUP superblock/GDT copies in an
 * lfoxfs filesystem.  The counters should be initialized to 1, 5, and 7 before
 * calling this for the first time.  In a sparse filesystem it will be the
 * sequence of powers of 3, 5, and 7: 1, 3, 5, 7, 9, 25, 27, 49, 81, ...
 * For a non-sparse filesystem it will be every group: 1, 2, 3, 4, ...
 */
unsigned int lfoxfs_list_backups(struct super_block *sb, unsigned int *three,
			       unsigned int *five, unsigned int *seven)
{
	struct lfoxfs_super_block *es = LFOXFS_SB(sb)->s_es;
	unsigned int *min = three;
	int mult = 3;
	unsigned int ret;

	if (lfoxfs_has_feature_sparse_super2(sb)) {
		do {
			if (*min > 2)
				return UINT_MAX;
			ret = le32_to_cpu(es->s_backup_bgs[*min - 1]);
			*min += 1;
		} while (!ret);
		return ret;
	}

	if (!lfoxfs_has_feature_sparse_super(sb)) {
		ret = *min;
		*min += 1;
		return ret;
	}

	if (*five < *min) {
		min = five;
		mult = 5;
	}
	if (*seven < *min) {
		min = seven;
		mult = 7;
	}

	ret = *min;
	*min *= mult;

	return ret;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_list_backups);

/*
 * Check that all of the backup GDT blocks are held in the primary GDT block.
 * It is assumed that they are stored in group order.  Returns the number of
 * groups in current filesystem that have BACKUPS, or -ve error code.
 */
static int verify_reserved_gdb(struct super_block *sb,
			       lfoxfs_group_t end,
			       struct buffer_head *primary)
{
	const lfoxfs_fsblk_t blk = primary->b_blocknr;
	unsigned three = 1;
	unsigned five = 5;
	unsigned seven = 7;
	unsigned grp;
	__le32 *p = (__le32 *)primary->b_data;
	int gdbackups = 0;

	while ((grp = lfoxfs_list_backups(sb, &three, &five, &seven)) < end) {
		if (le32_to_cpu(*p++) !=
		    grp * LFOXFS_BLOCKS_PER_GROUP(sb) + blk){
			lfoxfs_warning(sb, "reserved GDT %llu"
				     " missing grp %d (%llu)",
				     blk, grp,
				     grp *
				     (lfoxfs_fsblk_t)LFOXFS_BLOCKS_PER_GROUP(sb) +
				     blk);
			return -EINVAL;
		}
		if (++gdbackups >= LFOXFS_ADDR_PER_BLOCK(sb))
			return -EFBIG;
	}

	return gdbackups;
}

/*
 * Called when we need to bring a reserved group descriptor table block into
 * use from the resize inode.  The primary copy of the new GDT block currently
 * is an indirect block (under the double indirect block in the resize inode).
 * The new backup GDT blocks will be stored as leaf blocks in this indirect
 * block, in group order.  Even though we know all the block numbers we need,
 * we check to ensure that the resize inode has actually reserved these blocks.
 *
 * Don't need to update the block bitmaps because the blocks are still in use.
 *
 * We get all of the error cases out of the way, so that we are sure to not
 * fail once we start modifying the data on disk, because JBD has no rollback.
 */
static int add_new_gdb(handle_t *handle, struct inode *inode,
		       lfoxfs_group_t group)
{
	struct super_block *sb = inode->i_sb;
	struct lfoxfs_super_block *es = LFOXFS_SB(sb)->s_es;
	unsigned long gdb_num = group / LFOXFS_DESC_PER_BLOCK(sb);
	lfoxfs_fsblk_t gdblock = LFOXFS_SB(sb)->s_sbh->b_blocknr + 1 + gdb_num;
	struct buffer_head **o_group_desc, **n_group_desc = NULL;
	struct buffer_head *dind = NULL;
	struct buffer_head *gdb_bh = NULL;
	int gdbackups;
	struct lfoxfs_iloc iloc = { .bh = NULL };
	__le32 *data;
	int err;

	if (test_opt(sb, DEBUG))
		printk(KERN_DEBUG
		       "LFOXFS-fs: lfoxfs_add_new_gdb: adding group block %lu\n",
		       gdb_num);

	gdb_bh = lfoxfs_sb_bread(sb, gdblock, 0);
	if (IS_ERR(gdb_bh))
		return PTR_ERR(gdb_bh);

	gdbackups = verify_reserved_gdb(sb, group, gdb_bh);
	if (gdbackups < 0) {
		err = gdbackups;
		goto errout;
	}

	data = LFOXFS_I(inode)->i_data + LFOXFS_DIND_BLOCK;
	dind = lfoxfs_sb_bread(sb, le32_to_cpu(*data), 0);
	if (IS_ERR(dind)) {
		err = PTR_ERR(dind);
		dind = NULL;
		goto errout;
	}

	data = (__le32 *)dind->b_data;
	if (le32_to_cpu(data[gdb_num % LFOXFS_ADDR_PER_BLOCK(sb)]) != gdblock) {
		lfoxfs_warning(sb, "new group %u GDT block %llu not reserved",
			     group, gdblock);
		err = -EINVAL;
		goto errout;
	}

	BUFFER_TRACE(LFOXFS_SB(sb)->s_sbh, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, LFOXFS_SB(sb)->s_sbh,
					    LFOXFS_JTR_NONE);
	if (unlikely(err))
		goto errout;

	BUFFER_TRACE(gdb_bh, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, gdb_bh, LFOXFS_JTR_NONE);
	if (unlikely(err))
		goto errout;

	BUFFER_TRACE(dind, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, dind, LFOXFS_JTR_NONE);
	if (unlikely(err)) {
		lfoxfs_std_error(sb, err);
		goto errout;
	}

	/* lfoxfs_reserve_inode_write() gets a reference on the iloc */
	err = lfoxfs_reserve_inode_write(handle, inode, &iloc);
	if (unlikely(err))
		goto errout;

	n_group_desc = kvmalloc((gdb_num + 1) * sizeof(struct buffer_head *),
				GFP_KERNEL);
	if (!n_group_desc) {
		err = -ENOMEM;
		lfoxfs_warning(sb, "not enough memory for %lu groups",
			     gdb_num + 1);
		goto errout;
	}

	/*
	 * Finally, we have all of the possible failures behind us...
	 *
	 * Remove new GDT block from inode double-indirect block and clear out
	 * the new GDT block for use (which also "frees" the backup GDT blocks
	 * from the reserved inode).  We don't need to change the bitmaps for
	 * these blocks, because they are marked as in-use from being in the
	 * reserved inode, and will become GDT blocks (primary and backup).
	 */
	data[gdb_num % LFOXFS_ADDR_PER_BLOCK(sb)] = 0;
	err = lfoxfs_handle_dirty_metadata(handle, NULL, dind);
	if (unlikely(err)) {
		lfoxfs_std_error(sb, err);
		goto errout;
	}
	inode->i_blocks -= (gdbackups + 1) * sb->s_blocksize >>
			   (9 - LFOXFS_SB(sb)->s_cluster_bits);
	lfoxfs_mark_iloc_dirty(handle, inode, &iloc);
	memset(gdb_bh->b_data, 0, sb->s_blocksize);
	err = lfoxfs_handle_dirty_metadata(handle, NULL, gdb_bh);
	if (unlikely(err)) {
		lfoxfs_std_error(sb, err);
		iloc.bh = NULL;
		goto errout;
	}
	brelse(dind);

	rcu_read_lock();
	o_group_desc = rcu_dereference(LFOXFS_SB(sb)->s_group_desc);
	memcpy(n_group_desc, o_group_desc,
	       LFOXFS_SB(sb)->s_gdb_count * sizeof(struct buffer_head *));
	rcu_read_unlock();
	n_group_desc[gdb_num] = gdb_bh;
	rcu_assign_pointer(LFOXFS_SB(sb)->s_group_desc, n_group_desc);
	LFOXFS_SB(sb)->s_gdb_count++;
	lfoxfs_kvfree_array_rcu(o_group_desc);

	lock_buffer(LFOXFS_SB(sb)->s_sbh);
	le16_add_cpu(&es->s_reserved_gdt_blocks, -1);
	lfoxfs_superblock_csum_set(sb);
	unlock_buffer(LFOXFS_SB(sb)->s_sbh);
	err = lfoxfs_handle_dirty_metadata(handle, NULL, LFOXFS_SB(sb)->s_sbh);
	if (err)
		lfoxfs_std_error(sb, err);
	return err;
errout:
	kvfree(n_group_desc);
	brelse(iloc.bh);
	brelse(dind);
	brelse(gdb_bh);

	lfoxfs_debug("leaving with error %d\n", err);
	return err;
}

/*
 * If there is no available space in the existing block group descriptors for
 * the new block group and there are no reserved block group descriptors, then
 * the meta_bg feature will get enabled, and es->s_first_meta_bg will get set
 * to the first block group that is managed using meta_bg and s_first_meta_bg
 * must be a multiple of LFOXFS_DESC_PER_BLOCK(sb).
 * This function will be called when first group of meta_bg is added to bring
 * new group descriptors block of new added meta_bg.
 */
static int add_new_gdb_meta_bg(struct super_block *sb,
			       handle_t *handle, lfoxfs_group_t group) {
	lfoxfs_fsblk_t gdblock;
	struct buffer_head *gdb_bh;
	struct buffer_head **o_group_desc, **n_group_desc;
	unsigned long gdb_num = group / LFOXFS_DESC_PER_BLOCK(sb);
	int err;

	gdblock = lfoxfs_group_first_block_no(sb, group) +
		  lfoxfs_bg_has_super(sb, group);
	gdb_bh = lfoxfs_sb_bread(sb, gdblock, 0);
	if (IS_ERR(gdb_bh))
		return PTR_ERR(gdb_bh);
	n_group_desc = kvmalloc((gdb_num + 1) * sizeof(struct buffer_head *),
				GFP_KERNEL);
	if (!n_group_desc) {
		brelse(gdb_bh);
		err = -ENOMEM;
		lfoxfs_warning(sb, "not enough memory for %lu groups",
			     gdb_num + 1);
		return err;
	}

	rcu_read_lock();
	o_group_desc = rcu_dereference(LFOXFS_SB(sb)->s_group_desc);
	memcpy(n_group_desc, o_group_desc,
	       LFOXFS_SB(sb)->s_gdb_count * sizeof(struct buffer_head *));
	rcu_read_unlock();
	n_group_desc[gdb_num] = gdb_bh;

	BUFFER_TRACE(gdb_bh, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, gdb_bh, LFOXFS_JTR_NONE);
	if (err) {
		kvfree(n_group_desc);
		brelse(gdb_bh);
		return err;
	}

	rcu_assign_pointer(LFOXFS_SB(sb)->s_group_desc, n_group_desc);
	LFOXFS_SB(sb)->s_gdb_count++;
	lfoxfs_kvfree_array_rcu(o_group_desc);
	return err;
}

/*
 * Called when we are adding a new group which has a backup copy of each of
 * the GDT blocks (i.e. sparse group) and there are reserved GDT blocks.
 * We need to add these reserved backup GDT blocks to the resize inode, so
 * that they are kept for future resizing and not allocated to files.
 *
 * Each reserved backup GDT block will go into a different indirect block.
 * The indirect blocks are actually the primary reserved GDT blocks,
 * so we know in advance what their block numbers are.  We only get the
 * double-indirect block to verify it is pointing to the primary reserved
 * GDT blocks so we don't overwrite a data block by accident.  The reserved
 * backup GDT blocks are stored in their reserved primary GDT block.
 */
static int reserve_backup_gdb(handle_t *handle, struct inode *inode,
			      lfoxfs_group_t group)
{
	struct super_block *sb = inode->i_sb;
	int reserved_gdb =le16_to_cpu(LFOXFS_SB(sb)->s_es->s_reserved_gdt_blocks);
	int cluster_bits = LFOXFS_SB(sb)->s_cluster_bits;
	struct buffer_head **primary;
	struct buffer_head *dind;
	struct lfoxfs_iloc iloc;
	lfoxfs_fsblk_t blk;
	__le32 *data, *end;
	int gdbackups = 0;
	int res, i;
	int err;

	primary = kmalloc_objs(*primary, reserved_gdb, GFP_NOFS);
	if (!primary)
		return -ENOMEM;

	data = LFOXFS_I(inode)->i_data + LFOXFS_DIND_BLOCK;
	dind = lfoxfs_sb_bread(sb, le32_to_cpu(*data), 0);
	if (IS_ERR(dind)) {
		err = PTR_ERR(dind);
		dind = NULL;
		goto exit_free;
	}

	blk = LFOXFS_SB(sb)->s_sbh->b_blocknr + 1 + LFOXFS_SB(sb)->s_gdb_count;
	data = (__le32 *)dind->b_data + (LFOXFS_SB(sb)->s_gdb_count %
					 LFOXFS_ADDR_PER_BLOCK(sb));
	end = (__le32 *)dind->b_data + LFOXFS_ADDR_PER_BLOCK(sb);

	/* Get each reserved primary GDT block and verify it holds backups */
	for (res = 0; res < reserved_gdb; res++, blk++) {
		if (le32_to_cpu(*data) != blk) {
			lfoxfs_warning(sb, "reserved block %llu"
				     " not at offset %ld",
				     blk,
				     (long)(data - (__le32 *)dind->b_data));
			err = -EINVAL;
			goto exit_bh;
		}
		primary[res] = lfoxfs_sb_bread(sb, blk, 0);
		if (IS_ERR(primary[res])) {
			err = PTR_ERR(primary[res]);
			primary[res] = NULL;
			goto exit_bh;
		}
		gdbackups = verify_reserved_gdb(sb, group, primary[res]);
		if (gdbackups < 0) {
			brelse(primary[res]);
			err = gdbackups;
			goto exit_bh;
		}
		if (++data >= end)
			data = (__le32 *)dind->b_data;
	}

	for (i = 0; i < reserved_gdb; i++) {
		BUFFER_TRACE(primary[i], "get_write_access");
		if ((err = lfoxfs_journal_get_write_access(handle, sb, primary[i],
							 LFOXFS_JTR_NONE)))
			goto exit_bh;
	}

	if ((err = lfoxfs_reserve_inode_write(handle, inode, &iloc)))
		goto exit_bh;

	/*
	 * Finally we can add each of the reserved backup GDT blocks from
	 * the new group to its reserved primary GDT block.
	 */
	blk = group * LFOXFS_BLOCKS_PER_GROUP(sb);
	for (i = 0; i < reserved_gdb; i++) {
		int err2;
		data = (__le32 *)primary[i]->b_data;
		data[gdbackups] = cpu_to_le32(blk + primary[i]->b_blocknr);
		err2 = lfoxfs_handle_dirty_metadata(handle, NULL, primary[i]);
		if (!err)
			err = err2;
	}

	inode->i_blocks += reserved_gdb * sb->s_blocksize >> (9 - cluster_bits);
	lfoxfs_mark_iloc_dirty(handle, inode, &iloc);

exit_bh:
	while (--res >= 0)
		brelse(primary[res]);
	brelse(dind);

exit_free:
	kfree(primary);

	return err;
}

static inline void lfoxfs_set_block_group_nr(struct super_block *sb, char *data,
					   lfoxfs_group_t group)
{
	struct lfoxfs_super_block *es = (struct lfoxfs_super_block *) data;

	es->s_block_group_nr = cpu_to_le16(group);
	if (lfoxfs_has_feature_metadata_csum(sb))
		es->s_checksum = lfoxfs_superblock_csum(es);
}

/*
 * Update the backup copies of the lfoxfs metadata.  These don't need to be part
 * of the main resize transaction, because e2fsck will re-write them if there
 * is a problem (basically only OOM will cause a problem).  However, we
 * _should_ update the backups if possible, in case the primary gets trashed
 * for some reason and we need to run e2fsck from a backup superblock.  The
 * important part is that the new block and inode counts are in the backup
 * superblocks, and the location of the new group metadata in the GDT backups.
 *
 * We do not need take the s_resize_lock for this, because these
 * blocks are not otherwise touched by the filesystem code when it is
 * mounted.  We don't need to worry about last changing from
 * sbi->s_groups_count, because the worst that can happen is that we
 * do not copy the full number of backups at this time.  The resize
 * which changed s_groups_count will backup again.
 */
static void update_backups(struct super_block *sb, sector_t blk_off, char *data,
			   int size, int meta_bg)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	lfoxfs_group_t last;
	const int bpg = LFOXFS_BLOCKS_PER_GROUP(sb);
	unsigned three = 1;
	unsigned five = 5;
	unsigned seven = 7;
	lfoxfs_group_t group = 0;
	int rest = sb->s_blocksize - size;
	handle_t *handle;
	int err = 0, err2;

	handle = lfoxfs_journal_start_sb(sb, LFOXFS_HT_RESIZE, LFOXFS_MAX_TRANS_DATA);
	if (IS_ERR(handle)) {
		group = 1;
		err = PTR_ERR(handle);
		goto exit_err;
	}

	if (meta_bg == 0) {
		group = lfoxfs_list_backups(sb, &three, &five, &seven);
		last = sbi->s_groups_count;
	} else {
		group = lfoxfs_get_group_number(sb, blk_off) + 1;
		last = (lfoxfs_group_t)(group + LFOXFS_DESC_PER_BLOCK(sb) - 2);
	}

	while (group < sbi->s_groups_count) {
		struct buffer_head *bh;
		lfoxfs_fsblk_t backup_block;
		int has_super = lfoxfs_bg_has_super(sb, group);
		lfoxfs_fsblk_t first_block = lfoxfs_group_first_block_no(sb, group);

		/* Out of journal space, and can't get more - abort - so sad */
		err = lfoxfs_resize_ensure_credits_batch(handle, 1);
		if (err < 0)
			break;

		if (meta_bg == 0)
			backup_block = ((lfoxfs_fsblk_t)group) * bpg + blk_off;
		else
			backup_block = first_block + has_super;

		bh = lfoxfs_sb_getblk(sb, backup_block);
		if (unlikely(!bh)) {
			err = -ENOMEM;
			break;
		}
		lfoxfs_debug("update metadata backup %llu(+%llu)\n",
			   backup_block, backup_block -
			   lfoxfs_group_first_block_no(sb, group));
		BUFFER_TRACE(bh, "get_write_access");
		if ((err = lfoxfs_journal_get_write_access(handle, sb, bh,
							 LFOXFS_JTR_NONE))) {
			brelse(bh);
			break;
		}
		lock_buffer(bh);
		memcpy(bh->b_data, data, size);
		if (rest)
			memset(bh->b_data + size, 0, rest);
		if (has_super && (backup_block == first_block))
			lfoxfs_set_block_group_nr(sb, bh->b_data, group);
		set_buffer_uptodate(bh);
		unlock_buffer(bh);
		err = lfoxfs_handle_dirty_metadata(handle, NULL, bh);
		if (unlikely(err))
			lfoxfs_std_error(sb, err);
		brelse(bh);

		if (meta_bg == 0)
			group = lfoxfs_list_backups(sb, &three, &five, &seven);
		else if (group == last)
			break;
		else
			group = last;
	}
	if ((err2 = lfoxfs_journal_stop(handle)) && !err)
		err = err2;

	/*
	 * Ugh! Need to have e2fsck write the backup copies.  It is too
	 * late to revert the resize, we shouldn't fail just because of
	 * the backup copies (they are only needed in case of corruption).
	 *
	 * However, if we got here we have a journal problem too, so we
	 * can't really start a transaction to mark the superblock.
	 * Chicken out and just set the flag on the hope it will be written
	 * to disk, and if not - we will simply wait until next fsck.
	 */
exit_err:
	if (err) {
		lfoxfs_warning(sb, "can't update backup for group %u (err %d), "
			     "forcing fsck on next reboot", group, err);
		sbi->s_mount_state &= ~LFOXFS_VALID_FS;
		sbi->s_es->s_state &= cpu_to_le16(~LFOXFS_VALID_FS);
		mark_buffer_dirty(sbi->s_sbh);
	}
}

/*
 * lfoxfs_add_new_descs() adds @count group descriptor of groups
 * starting at @group
 *
 * @handle: journal handle
 * @sb: super block
 * @group: the group no. of the first group desc to be added
 * @resize_inode: the resize inode
 * @count: number of group descriptors to be added
 */
static int lfoxfs_add_new_descs(handle_t *handle, struct super_block *sb,
			      lfoxfs_group_t group, struct inode *resize_inode,
			      lfoxfs_group_t count)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	struct buffer_head *gdb_bh;
	int i, gdb_off, gdb_num, err = 0;
	int meta_bg;

	meta_bg = lfoxfs_has_feature_meta_bg(sb);
	for (i = 0; i < count; i++, group++) {
		int reserved_gdb = lfoxfs_bg_has_super(sb, group) ?
			le16_to_cpu(es->s_reserved_gdt_blocks) : 0;

		gdb_off = group % LFOXFS_DESC_PER_BLOCK(sb);
		gdb_num = group / LFOXFS_DESC_PER_BLOCK(sb);

		/*
		 * We will only either add reserved group blocks to a backup group
		 * or remove reserved blocks for the first group in a new group block.
		 * Doing both would be mean more complex code, and sane people don't
		 * use non-sparse filesystems anymore.  This is already checked above.
		 */
		if (gdb_off) {
			gdb_bh = sbi_array_rcu_deref(sbi, s_group_desc,
						     gdb_num);
			BUFFER_TRACE(gdb_bh, "get_write_access");
			err = lfoxfs_journal_get_write_access(handle, sb, gdb_bh,
							    LFOXFS_JTR_NONE);

			if (!err && reserved_gdb && lfoxfs_bg_num_gdb(sb, group))
				err = reserve_backup_gdb(handle, resize_inode, group);
		} else if (meta_bg != 0) {
			err = add_new_gdb_meta_bg(sb, handle, group);
		} else {
			err = add_new_gdb(handle, resize_inode, group);
		}
		if (err)
			break;
	}
	return err;
}

static struct buffer_head *lfoxfs_get_bitmap(struct super_block *sb, __u64 block)
{
	struct buffer_head *bh = lfoxfs_sb_getblk(sb, block);
	if (unlikely(!bh))
		return NULL;
	if (!bh_uptodate_or_lock(bh)) {
		if (lfoxfs_read_bh(bh, 0, NULL, false) < 0) {
			brelse(bh);
			return NULL;
		}
	}

	return bh;
}

static int lfoxfs_set_bitmap_checksums(struct super_block *sb,
				     struct lfoxfs_group_desc *gdp,
				     struct lfoxfs_new_group_data *group_data)
{
	struct buffer_head *bh;

	if (!lfoxfs_has_feature_metadata_csum(sb))
		return 0;

	bh = lfoxfs_get_bitmap(sb, group_data->inode_bitmap);
	if (!bh)
		return -EIO;
	lfoxfs_inode_bitmap_csum_set(sb, gdp, bh);
	brelse(bh);

	bh = lfoxfs_get_bitmap(sb, group_data->block_bitmap);
	if (!bh)
		return -EIO;
	lfoxfs_block_bitmap_csum_set(sb, gdp, bh);
	brelse(bh);

	return 0;
}

/*
 * lfoxfs_setup_new_descs() will set up the group descriptor descriptors of a flex bg
 */
static int lfoxfs_setup_new_descs(handle_t *handle, struct super_block *sb,
				struct lfoxfs_new_flex_group_data *flex_gd)
{
	struct lfoxfs_new_group_data	*group_data = flex_gd->groups;
	struct lfoxfs_group_desc		*gdp;
	struct lfoxfs_sb_info		*sbi = LFOXFS_SB(sb);
	struct buffer_head		*gdb_bh;
	lfoxfs_group_t			group;
	__u16				*bg_flags = flex_gd->bg_flags;
	int				i, gdb_off, gdb_num, err = 0;


	for (i = 0; i < flex_gd->count; i++, group_data++, bg_flags++) {
		group = group_data->group;

		gdb_off = group % LFOXFS_DESC_PER_BLOCK(sb);
		gdb_num = group / LFOXFS_DESC_PER_BLOCK(sb);

		/*
		 * get_write_access() has been called on gdb_bh by lfoxfs_add_new_desc().
		 */
		gdb_bh = sbi_array_rcu_deref(sbi, s_group_desc, gdb_num);
		/* Update group descriptor block for new group */
		gdp = (struct lfoxfs_group_desc *)(gdb_bh->b_data +
						 gdb_off * LFOXFS_DESC_SIZE(sb));

		memset(gdp, 0, LFOXFS_DESC_SIZE(sb));
		lfoxfs_block_bitmap_set(sb, gdp, group_data->block_bitmap);
		lfoxfs_inode_bitmap_set(sb, gdp, group_data->inode_bitmap);
		err = lfoxfs_set_bitmap_checksums(sb, gdp, group_data);
		if (err) {
			lfoxfs_std_error(sb, err);
			break;
		}

		lfoxfs_inode_table_set(sb, gdp, group_data->inode_table);
		lfoxfs_free_group_clusters_set(sb, gdp,
					     group_data->free_clusters_count);
		lfoxfs_free_inodes_set(sb, gdp, LFOXFS_INODES_PER_GROUP(sb));
		if (lfoxfs_has_group_desc_csum(sb))
			lfoxfs_itable_unused_set(sb, gdp,
					       LFOXFS_INODES_PER_GROUP(sb));
		gdp->bg_flags = cpu_to_le16(*bg_flags);
		lfoxfs_group_desc_csum_set(sb, group, gdp);

		err = lfoxfs_handle_dirty_metadata(handle, NULL, gdb_bh);
		if (unlikely(err)) {
			lfoxfs_std_error(sb, err);
			break;
		}

		/*
		 * We can allocate memory for mb_alloc based on the new group
		 * descriptor
		 */
		err = lfoxfs_mb_add_groupinfo(sb, group, gdp);
		if (err)
			break;
	}
	return err;
}

static void lfoxfs_add_overhead(struct super_block *sb,
                              const lfoxfs_fsblk_t overhead)
{
       struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
       struct lfoxfs_super_block *es = sbi->s_es;

       sbi->s_overhead += overhead;
       es->s_overhead_clusters = cpu_to_le32(sbi->s_overhead);
       smp_wmb();
}

/*
 * lfoxfs_update_super() updates the super block so that the newly added
 * groups can be seen by the filesystem.
 *
 * @sb: super block
 * @flex_gd: new added groups
 */
static void lfoxfs_update_super(struct super_block *sb,
			     struct lfoxfs_new_flex_group_data *flex_gd)
{
	lfoxfs_fsblk_t blocks_count = 0;
	lfoxfs_fsblk_t free_blocks = 0;
	lfoxfs_fsblk_t reserved_blocks = 0;
	struct lfoxfs_new_group_data *group_data = flex_gd->groups;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	int i;

	BUG_ON(flex_gd->count == 0 || group_data == NULL);
	/*
	 * Make the new blocks and inodes valid next.  We do this before
	 * increasing the group count so that once the group is enabled,
	 * all of its blocks and inodes are already valid.
	 *
	 * We always allocate group-by-group, then block-by-block or
	 * inode-by-inode within a group, so enabling these
	 * blocks/inodes before the group is live won't actually let us
	 * allocate the new space yet.
	 */
	for (i = 0; i < flex_gd->count; i++) {
		blocks_count += group_data[i].blocks_count;
		free_blocks += LFOXFS_C2B(sbi, group_data[i].free_clusters_count);
	}

	reserved_blocks = lfoxfs_r_blocks_count(es) * 100;
	reserved_blocks = div64_u64(reserved_blocks, lfoxfs_blocks_count(es));
	reserved_blocks *= blocks_count;
	do_div(reserved_blocks, 100);

	lock_buffer(sbi->s_sbh);
	lfoxfs_blocks_count_set(es, lfoxfs_blocks_count(es) + blocks_count);
	lfoxfs_free_blocks_count_set(es, lfoxfs_free_blocks_count(es) + free_blocks);
	le32_add_cpu(&es->s_inodes_count, LFOXFS_INODES_PER_GROUP(sb) *
		     flex_gd->count);
	le32_add_cpu(&es->s_free_inodes_count, LFOXFS_INODES_PER_GROUP(sb) *
		     flex_gd->count);

	lfoxfs_debug("free blocks count %llu", lfoxfs_free_blocks_count(es));
	/*
	 * We need to protect s_groups_count against other CPUs seeing
	 * inconsistent state in the superblock.
	 *
	 * The precise rules we use are:
	 *
	 * * Writers must use a release store when updating the groups count
	 *   after all dependent data has been updated
	 *
	 * * Readers must use an acquire load when reading the groups
	 *   count before reading any dependent data.
	 *
	 * NB. These rules can be relaxed when checking the group count
	 * while freeing data, as we can only allocate from a block
	 * group after serialising against the group count, and we can
	 * only then free after serialising in turn against that
	 * allocation.
	 */

	/* Update the global fs size fields */
	/* Pairs with smp_load_acquire() in lfoxfs_get_groups_count() */
	smp_store_release(&sbi->s_groups_count,
			  sbi->s_groups_count + flex_gd->count);
	/* Pairs with smp_load_acquire() in lfoxfs_get_allocation_groups_count() */
	smp_store_release(&sbi->s_blockfile_groups,
			  min(sbi->s_groups_count,
			      (LFOXFS_MAX_BLOCK_FILE_PHYS / LFOXFS_BLOCKS_PER_GROUP(sb))));

	/* Update the reserved block counts only once the new group is
	 * active. */
	lfoxfs_r_blocks_count_set(es, lfoxfs_r_blocks_count(es) +
				reserved_blocks);

	/* Update the free space counts */
	percpu_counter_add(&sbi->s_freeclusters_counter,
			   LFOXFS_NUM_B2C(sbi, free_blocks));
	percpu_counter_add(&sbi->s_freeinodes_counter,
			   LFOXFS_INODES_PER_GROUP(sb) * flex_gd->count);

	lfoxfs_debug("free blocks count %llu",
		   percpu_counter_read(&sbi->s_freeclusters_counter));
	if (lfoxfs_has_feature_flex_bg(sb) && sbi->s_log_groups_per_flex) {
		lfoxfs_group_t flex_group;
		struct flex_groups *fg;

		flex_group = lfoxfs_flex_group(sbi, group_data[0].group);
		fg = sbi_array_rcu_deref(sbi, s_flex_groups, flex_group);
		atomic64_add(LFOXFS_NUM_B2C(sbi, free_blocks),
			     &fg->free_clusters);
		atomic_add(LFOXFS_INODES_PER_GROUP(sb) * flex_gd->count,
			   &fg->free_inodes);
	}

	/*
	 * Update the fs overhead information.
	 *
	 * For bigalloc, if the superblock already has a properly calculated
	 * overhead, update it with a value based on numbers already computed
	 * above for the newly allocated capacity.
	 */
	if (lfoxfs_has_feature_bigalloc(sb) && (sbi->s_overhead != 0))
		lfoxfs_add_overhead(sb,
			LFOXFS_NUM_B2C(sbi, blocks_count - free_blocks));
	else
		lfoxfs_calculate_overhead(sb);
	es->s_overhead_clusters = cpu_to_le32(sbi->s_overhead);

	lfoxfs_superblock_csum_set(sb);
	unlock_buffer(sbi->s_sbh);
	if (test_opt(sb, DEBUG))
		printk(KERN_DEBUG "LFOXFS-fs: added group %u:"
		       "%llu blocks(%llu free %llu reserved)\n", flex_gd->count,
		       blocks_count, free_blocks, reserved_blocks);
}

/* Add a flex group to an fs. Ensure we handle all possible error conditions
 * _before_ we start modifying the filesystem, because we cannot abort the
 * transaction and not have it write the data to disk.
 */
static int lfoxfs_flex_group_add(struct super_block *sb,
			       struct inode *resize_inode,
			       struct lfoxfs_new_flex_group_data *flex_gd)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	lfoxfs_fsblk_t o_blocks_count;
	lfoxfs_grpblk_t last;
	lfoxfs_group_t group;
	handle_t *handle;
	unsigned reserved_gdb;
	int err = 0, err2 = 0, credit;

	BUG_ON(!flex_gd->count || !flex_gd->groups || !flex_gd->bg_flags);

	reserved_gdb = le16_to_cpu(es->s_reserved_gdt_blocks);
	o_blocks_count = lfoxfs_blocks_count(es);
	lfoxfs_get_group_no_and_offset(sb, o_blocks_count, &group, &last);
	BUG_ON(last);

	err = setup_new_flex_group_blocks(sb, flex_gd);
	if (err)
		goto exit;
	/*
	 * We will always be modifying at least the superblock and  GDT
	 * blocks.  If we are adding a group past the last current GDT block,
	 * we will also modify the inode and the dindirect block.  If we
	 * are adding a group with superblock/GDT backups  we will also
	 * modify each of the reserved GDT dindirect blocks.
	 */
	credit = 3;	/* sb, resize inode, resize inode dindirect */
	/* GDT blocks */
	credit += 1 + DIV_ROUND_UP(flex_gd->count, LFOXFS_DESC_PER_BLOCK(sb));
	credit += reserved_gdb;	/* Reserved GDT dindirect blocks */
	handle = lfoxfs_journal_start_sb(sb, LFOXFS_HT_RESIZE, credit);
	if (IS_ERR(handle)) {
		err = PTR_ERR(handle);
		goto exit;
	}

	BUFFER_TRACE(sbi->s_sbh, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, sbi->s_sbh,
					    LFOXFS_JTR_NONE);
	if (err)
		goto exit_journal;

	group = flex_gd->groups[0].group;
	BUG_ON(group != sbi->s_groups_count);
	err = lfoxfs_add_new_descs(handle, sb, group,
				resize_inode, flex_gd->count);
	if (err)
		goto exit_journal;

	err = lfoxfs_setup_new_descs(handle, sb, flex_gd);
	if (err)
		goto exit_journal;

	lfoxfs_update_super(sb, flex_gd);

	err = lfoxfs_handle_dirty_metadata(handle, NULL, sbi->s_sbh);

exit_journal:
	err2 = lfoxfs_journal_stop(handle);
	if (!err)
		err = err2;

	if (!err) {
		int gdb_num = group / LFOXFS_DESC_PER_BLOCK(sb);
		int gdb_num_end = ((group + flex_gd->count - 1) /
				   LFOXFS_DESC_PER_BLOCK(sb));
		int meta_bg = lfoxfs_has_feature_meta_bg(sb) &&
			      gdb_num >= le32_to_cpu(es->s_first_meta_bg);
		sector_t padding_blocks = meta_bg ? 0 : sbi->s_sbh->b_blocknr -
					 lfoxfs_group_first_block_no(sb, 0);

		update_backups(sb, lfoxfs_group_first_block_no(sb, 0),
			       (char *)es, sizeof(struct lfoxfs_super_block), 0);
		for (; gdb_num <= gdb_num_end; gdb_num++) {
			struct buffer_head *gdb_bh;

			gdb_bh = sbi_array_rcu_deref(sbi, s_group_desc,
						     gdb_num);
			update_backups(sb, gdb_bh->b_blocknr - padding_blocks,
				       gdb_bh->b_data, gdb_bh->b_size, meta_bg);
		}
	}
exit:
	return err;
}

static int lfoxfs_setup_next_flex_gd(struct super_block *sb,
				    struct lfoxfs_new_flex_group_data *flex_gd,
				    lfoxfs_fsblk_t n_blocks_count)
{
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	struct lfoxfs_new_group_data *group_data = flex_gd->groups;
	lfoxfs_fsblk_t o_blocks_count;
	lfoxfs_group_t n_group;
	lfoxfs_group_t group;
	lfoxfs_group_t last_group;
	lfoxfs_grpblk_t last;
	lfoxfs_grpblk_t clusters_per_group;
	unsigned long i;

	clusters_per_group = LFOXFS_CLUSTERS_PER_GROUP(sb);

	o_blocks_count = lfoxfs_blocks_count(es);

	if (o_blocks_count == n_blocks_count)
		return 0;

	lfoxfs_get_group_no_and_offset(sb, o_blocks_count, &group, &last);
	BUG_ON(last);
	lfoxfs_get_group_no_and_offset(sb, n_blocks_count - 1, &n_group, &last);

	last_group = group | (flex_gd->resize_bg - 1);
	if (last_group > n_group)
		last_group = n_group;

	flex_gd->count = last_group - group + 1;

	for (i = 0; i < flex_gd->count; i++) {
		int overhead;

		group_data[i].group = group + i;
		group_data[i].blocks_count = LFOXFS_BLOCKS_PER_GROUP(sb);
		overhead = lfoxfs_group_overhead_blocks(sb, group + i);
		group_data[i].mdata_blocks = overhead;
		group_data[i].free_clusters_count = LFOXFS_CLUSTERS_PER_GROUP(sb);
		if (lfoxfs_has_group_desc_csum(sb)) {
			flex_gd->bg_flags[i] = LFOXFS_BG_BLOCK_UNINIT |
					       LFOXFS_BG_INODE_UNINIT;
			if (!test_opt(sb, INIT_INODE_TABLE))
				flex_gd->bg_flags[i] |= LFOXFS_BG_INODE_ZEROED;
		} else
			flex_gd->bg_flags[i] = LFOXFS_BG_INODE_ZEROED;
	}

	if (last_group == n_group && lfoxfs_has_group_desc_csum(sb))
		/* We need to initialize block bitmap of last group. */
		flex_gd->bg_flags[i - 1] &= ~LFOXFS_BG_BLOCK_UNINIT;

	if ((last_group == n_group) && (last != clusters_per_group - 1)) {
		group_data[i - 1].blocks_count = LFOXFS_C2B(sbi, last + 1);
		group_data[i - 1].free_clusters_count -= clusters_per_group -
						       last - 1;
	}

	return 1;
}

/* Add group descriptor data to an existing or new group descriptor block.
 * Ensure we handle all possible error conditions _before_ we start modifying
 * the filesystem, because we cannot abort the transaction and not have it
 * write the data to disk.
 *
 * If we are on a GDT block boundary, we need to get the reserved GDT block.
 * Otherwise, we may need to add backup GDT blocks for a sparse group.
 *
 * We only need to hold the superblock lock while we are actually adding
 * in the new group's counts to the superblock.  Prior to that we have
 * not really "added" the group at all.  We re-check that we are still
 * adding in the last group in case things have changed since verifying.
 */
int lfoxfs_group_add(struct super_block *sb, struct lfoxfs_new_group_data *input)
{
	struct lfoxfs_new_flex_group_data flex_gd;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	int reserved_gdb = lfoxfs_bg_has_super(sb, input->group) ?
		le16_to_cpu(es->s_reserved_gdt_blocks) : 0;
	struct inode *inode = NULL;
	int gdb_off;
	int err;
	__u16 bg_flags = 0;

	gdb_off = input->group % LFOXFS_DESC_PER_BLOCK(sb);

	if (gdb_off == 0 && !lfoxfs_has_feature_sparse_super(sb)) {
		lfoxfs_warning(sb, "Can't resize non-sparse filesystem further");
		return -EPERM;
	}

	if (lfoxfs_blocks_count(es) + input->blocks_count <
	    lfoxfs_blocks_count(es)) {
		lfoxfs_warning(sb, "blocks_count overflow");
		return -EINVAL;
	}

	if (le32_to_cpu(es->s_inodes_count) + LFOXFS_INODES_PER_GROUP(sb) <
	    le32_to_cpu(es->s_inodes_count)) {
		lfoxfs_warning(sb, "inodes_count overflow");
		return -EINVAL;
	}

	if (reserved_gdb || gdb_off == 0) {
		if (!lfoxfs_has_feature_resize_inode(sb) ||
		    !le16_to_cpu(es->s_reserved_gdt_blocks)) {
			lfoxfs_warning(sb,
				     "No reserved GDT blocks, can't resize");
			return -EPERM;
		}
		inode = lfoxfs_iget(sb, LFOXFS_RESIZE_INO, LFOXFS_IGET_SPECIAL);
		if (IS_ERR(inode)) {
			lfoxfs_warning(sb, "Error opening resize inode");
			return PTR_ERR(inode);
		}
	}


	err = verify_group_input(sb, input);
	if (err)
		goto out;

	err = lfoxfs_alloc_flex_bg_array(sb, input->group + 1);
	if (err)
		goto out;

	err = lfoxfs_mb_alloc_groupinfo(sb, input->group + 1);
	if (err)
		goto out;

	flex_gd.count = 1;
	flex_gd.groups = input;
	flex_gd.bg_flags = &bg_flags;
	err = lfoxfs_flex_group_add(sb, inode, &flex_gd);
out:
	iput(inode);
	return err;
} /* lfoxfs_group_add */
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_group_add);

/*
 * extend a group without checking assuming that checking has been done.
 */
static int lfoxfs_group_extend_no_check(struct super_block *sb,
				      lfoxfs_fsblk_t o_blocks_count, lfoxfs_grpblk_t add)
{
	struct lfoxfs_super_block *es = LFOXFS_SB(sb)->s_es;
	handle_t *handle;
	int err = 0, err2;

	/* We will update the superblock, one block bitmap, and
	 * one group descriptor via lfoxfs_group_add_blocks().
	 */
	handle = lfoxfs_journal_start_sb(sb, LFOXFS_HT_RESIZE, 3);
	if (IS_ERR(handle)) {
		err = PTR_ERR(handle);
		lfoxfs_warning(sb, "error %d on journal start", err);
		return err;
	}

	BUFFER_TRACE(LFOXFS_SB(sb)->s_sbh, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, LFOXFS_SB(sb)->s_sbh,
					    LFOXFS_JTR_NONE);
	if (err) {
		lfoxfs_warning(sb, "error %d on journal write access", err);
		goto errout;
	}

	lock_buffer(LFOXFS_SB(sb)->s_sbh);
	lfoxfs_blocks_count_set(es, o_blocks_count + add);
	lfoxfs_free_blocks_count_set(es, lfoxfs_free_blocks_count(es) + add);
	lfoxfs_superblock_csum_set(sb);
	unlock_buffer(LFOXFS_SB(sb)->s_sbh);
	lfoxfs_debug("freeing blocks %llu through %llu\n", o_blocks_count,
		   o_blocks_count + add);
	/* We add the blocks to the bitmap and set the group need init bit */
	err = lfoxfs_group_add_blocks(handle, sb, o_blocks_count, add);
	if (err)
		goto errout;
	lfoxfs_handle_dirty_metadata(handle, NULL, LFOXFS_SB(sb)->s_sbh);
	lfoxfs_debug("freed blocks %llu through %llu\n", o_blocks_count,
		   o_blocks_count + add);
errout:
	err2 = lfoxfs_journal_stop(handle);
	if (err2 && !err)
		err = err2;

	if (!err) {
		if (test_opt(sb, DEBUG))
			printk(KERN_DEBUG "LFOXFS-fs: extended group to %llu "
			       "blocks\n", lfoxfs_blocks_count(es));
		update_backups(sb, lfoxfs_group_first_block_no(sb, 0),
			       (char *)es, sizeof(struct lfoxfs_super_block), 0);
	}
	return err;
}

/*
 * Extend the filesystem to the new number of blocks specified.  This entry
 * point is only used to extend the current filesystem to the end of the last
 * existing group.  It can be accessed via ioctl, or by "remount,resize=<size>"
 * for emergencies (because it has no dependencies on reserved blocks).
 *
 * If we _really_ wanted, we could use default values to call lfoxfs_group_add()
 * allow the "remount" trick to work for arbitrary resizing, assuming enough
 * GDT blocks are reserved to grow to the desired size.
 */
int lfoxfs_group_extend(struct super_block *sb, struct lfoxfs_super_block *es,
		      lfoxfs_fsblk_t n_blocks_count)
{
	lfoxfs_fsblk_t o_blocks_count;
	lfoxfs_grpblk_t last;
	lfoxfs_grpblk_t add;
	struct buffer_head *bh;
	lfoxfs_group_t group;

	o_blocks_count = lfoxfs_blocks_count(es);

	if (test_opt(sb, DEBUG))
		lfoxfs_msg(sb, KERN_DEBUG,
			 "extending last group from %llu to %llu blocks",
			 o_blocks_count, n_blocks_count);

	if (n_blocks_count == 0 || n_blocks_count == o_blocks_count)
		return 0;

	if (n_blocks_count > (sector_t)(~0ULL) >> (sb->s_blocksize_bits - 9)) {
		lfoxfs_msg(sb, KERN_ERR,
			 "filesystem too large to resize to %llu blocks safely",
			 n_blocks_count);
		return -EINVAL;
	}

	if (n_blocks_count < o_blocks_count) {
		lfoxfs_warning(sb, "can't shrink FS - resize aborted");
		return -EINVAL;
	}

	/* Handle the remaining blocks in the last group only. */
	lfoxfs_get_group_no_and_offset(sb, o_blocks_count, &group, &last);

	if (last == 0) {
		lfoxfs_warning(sb, "need to use ext2online to resize further");
		return -EPERM;
	}

	add = LFOXFS_BLOCKS_PER_GROUP(sb) - last;

	if (o_blocks_count + add < o_blocks_count) {
		lfoxfs_warning(sb, "blocks_count overflow");
		return -EINVAL;
	}

	if (o_blocks_count + add > n_blocks_count)
		add = n_blocks_count - o_blocks_count;

	if (o_blocks_count + add < n_blocks_count)
		lfoxfs_warning(sb, "will only finish group (%llu blocks, %u new)",
			     o_blocks_count + add, add);

	/* See if the device is actually as big as what was requested */
	bh = lfoxfs_sb_bread(sb, o_blocks_count + add - 1, 0);
	if (IS_ERR(bh)) {
		lfoxfs_warning(sb, "can't read last block, resize aborted");
		return -ENOSPC;
	}
	brelse(bh);

	return lfoxfs_group_extend_no_check(sb, o_blocks_count, add);
} /* lfoxfs_group_extend */
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_group_extend);


static int num_desc_blocks(struct super_block *sb, lfoxfs_group_t groups)
{
	return (groups + LFOXFS_DESC_PER_BLOCK(sb) - 1) / LFOXFS_DESC_PER_BLOCK(sb);
}

/*
 * Release the resize inode and drop the resize_inode feature if there
 * are no more reserved gdt blocks, and then convert the file system
 * to enable meta_bg
 */
static int lfoxfs_convert_meta_bg(struct super_block *sb, struct inode *inode)
{
	handle_t *handle;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	struct lfoxfs_inode_info *ei = LFOXFS_I(inode);
	lfoxfs_fsblk_t nr;
	int i, ret, err = 0;
	int credits = 1;

	lfoxfs_msg(sb, KERN_INFO, "Converting file system to meta_bg");
	if (inode) {
		if (es->s_reserved_gdt_blocks) {
			lfoxfs_error(sb, "Unexpected non-zero "
				   "s_reserved_gdt_blocks");
			return -EPERM;
		}

		/* Do a quick sanity check of the resize inode */
		if (inode->i_blocks != 1 << (inode->i_blkbits -
					     (9 - sbi->s_cluster_bits)))
			goto invalid_resize_inode;
		for (i = 0; i < LFOXFS_N_BLOCKS; i++) {
			if (i == LFOXFS_DIND_BLOCK) {
				if (ei->i_data[i])
					continue;
				else
					goto invalid_resize_inode;
			}
			if (ei->i_data[i])
				goto invalid_resize_inode;
		}
		credits += 3;	/* block bitmap, bg descriptor, resize inode */
	}

	handle = lfoxfs_journal_start_sb(sb, LFOXFS_HT_RESIZE, credits);
	if (IS_ERR(handle))
		return PTR_ERR(handle);

	BUFFER_TRACE(sbi->s_sbh, "get_write_access");
	err = lfoxfs_journal_get_write_access(handle, sb, sbi->s_sbh,
					    LFOXFS_JTR_NONE);
	if (err)
		goto errout;

	lock_buffer(sbi->s_sbh);
	lfoxfs_clear_feature_resize_inode(sb);
	lfoxfs_set_feature_meta_bg(sb);
	sbi->s_es->s_first_meta_bg =
		cpu_to_le32(num_desc_blocks(sb, sbi->s_groups_count));
	lfoxfs_superblock_csum_set(sb);
	unlock_buffer(sbi->s_sbh);

	err = lfoxfs_handle_dirty_metadata(handle, NULL, sbi->s_sbh);
	if (err) {
		lfoxfs_std_error(sb, err);
		goto errout;
	}

	if (inode) {
		nr = le32_to_cpu(ei->i_data[LFOXFS_DIND_BLOCK]);
		lfoxfs_free_blocks(handle, inode, NULL, nr, 1,
				 LFOXFS_FREE_BLOCKS_METADATA |
				 LFOXFS_FREE_BLOCKS_FORGET);
		ei->i_data[LFOXFS_DIND_BLOCK] = 0;
		inode->i_blocks = 0;

		err = lfoxfs_mark_inode_dirty(handle, inode);
		if (err)
			lfoxfs_std_error(sb, err);
	}

errout:
	ret = lfoxfs_journal_stop(handle);
	return err ? err : ret;

invalid_resize_inode:
	lfoxfs_error(sb, "corrupted/inconsistent resize inode");
	return -EINVAL;
}

/*
 * lfoxfs_resize_fs() resizes a fs to new size specified by @n_blocks_count
 *
 * @sb: super block of the fs to be resized
 * @n_blocks_count: the number of blocks resides in the resized fs
 */
int lfoxfs_resize_fs(struct super_block *sb, lfoxfs_fsblk_t n_blocks_count)
{
	struct lfoxfs_new_flex_group_data *flex_gd = NULL;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	struct lfoxfs_super_block *es = sbi->s_es;
	struct buffer_head *bh;
	struct inode *resize_inode = NULL;
	lfoxfs_grpblk_t add, offset;
	unsigned long n_desc_blocks;
	unsigned long o_desc_blocks;
	lfoxfs_group_t o_group;
	lfoxfs_group_t n_group;
	lfoxfs_fsblk_t o_blocks_count;
	lfoxfs_fsblk_t n_blocks_count_retry = 0;
	unsigned long last_update_time = 0;
	int err = 0;
	int meta_bg;
	unsigned int flexbg_size = lfoxfs_flex_bg_size(sbi);

	/* See if the device is actually as big as what was requested */
	bh = lfoxfs_sb_bread(sb, n_blocks_count - 1, 0);
	if (IS_ERR(bh)) {
		lfoxfs_warning(sb, "can't read last block, resize aborted");
		return -ENOSPC;
	}
	brelse(bh);

	/*
	 * For bigalloc, trim the requested size to the nearest cluster
	 * boundary to avoid creating an unusable filesystem. We do this
	 * silently, instead of returning an error, to avoid breaking
	 * callers that blindly resize the filesystem to the full size of
	 * the underlying block device.
	 */
	if (lfoxfs_has_feature_bigalloc(sb))
		n_blocks_count &= ~((1 << LFOXFS_CLUSTER_BITS(sb)) - 1);

retry:
	o_blocks_count = lfoxfs_blocks_count(es);

	lfoxfs_msg(sb, KERN_INFO, "resizing filesystem from %llu "
		 "to %llu blocks", o_blocks_count, n_blocks_count);

	if (n_blocks_count < o_blocks_count) {
		/* On-line shrinking not supported */
		lfoxfs_warning(sb, "can't shrink FS - resize aborted");
		return -EINVAL;
	}

	if (n_blocks_count == o_blocks_count)
		/* Nothing need to do */
		return 0;

	n_group = lfoxfs_get_group_number(sb, n_blocks_count - 1);
	if (n_group >= (0xFFFFFFFFUL / LFOXFS_INODES_PER_GROUP(sb))) {
		lfoxfs_warning(sb, "resize would cause inodes_count overflow");
		return -EINVAL;
	}
	lfoxfs_get_group_no_and_offset(sb, o_blocks_count - 1, &o_group, &offset);

	n_desc_blocks = num_desc_blocks(sb, n_group + 1);
	o_desc_blocks = num_desc_blocks(sb, sbi->s_groups_count);

	meta_bg = lfoxfs_has_feature_meta_bg(sb);

	if (lfoxfs_has_feature_resize_inode(sb)) {
		if (meta_bg) {
			lfoxfs_error(sb, "resize_inode and meta_bg enabled "
				   "simultaneously");
			return -EINVAL;
		}
		if (n_desc_blocks > o_desc_blocks +
		    le16_to_cpu(es->s_reserved_gdt_blocks)) {
			n_blocks_count_retry = n_blocks_count;
			n_desc_blocks = o_desc_blocks +
				le16_to_cpu(es->s_reserved_gdt_blocks);
			n_group = n_desc_blocks * LFOXFS_DESC_PER_BLOCK(sb);
			n_blocks_count = (lfoxfs_fsblk_t)n_group *
				LFOXFS_BLOCKS_PER_GROUP(sb) +
				le32_to_cpu(es->s_first_data_block);
			n_group--; /* set to last group number */
		}

		if (!resize_inode)
			resize_inode = lfoxfs_iget(sb, LFOXFS_RESIZE_INO,
						 LFOXFS_IGET_SPECIAL);
		if (IS_ERR(resize_inode)) {
			lfoxfs_warning(sb, "Error opening resize inode");
			return PTR_ERR(resize_inode);
		}
	}

	if ((!resize_inode && !meta_bg && n_desc_blocks > o_desc_blocks) || n_blocks_count == o_blocks_count) {
		err = lfoxfs_convert_meta_bg(sb, resize_inode);
		if (err)
			goto out;
		if (resize_inode) {
			iput(resize_inode);
			resize_inode = NULL;
		}
		if (n_blocks_count_retry) {
			n_blocks_count = n_blocks_count_retry;
			n_blocks_count_retry = 0;
			goto retry;
		}
	}

	/*
	 * Make sure the last group has enough space so that it's
	 * guaranteed to have enough space for all metadata blocks
	 * that it might need to hold.  (We might not need to store
	 * the inode table blocks in the last block group, but there
	 * will be cases where this might be needed.)
	 */
	if ((lfoxfs_group_first_block_no(sb, n_group) +
	     lfoxfs_group_overhead_blocks(sb, n_group) + 2 +
	     sbi->s_itb_per_group + sbi->s_cluster_ratio) >= n_blocks_count) {
		n_blocks_count = lfoxfs_group_first_block_no(sb, n_group);
		n_group--;
		n_blocks_count_retry = 0;
		if (resize_inode) {
			iput(resize_inode);
			resize_inode = NULL;
		}
		goto retry;
	}

	/* extend the last group */
	if (n_group == o_group)
		add = n_blocks_count - o_blocks_count;
	else
		add = LFOXFS_C2B(sbi, LFOXFS_CLUSTERS_PER_GROUP(sb) - (offset + 1));
	if (add > 0) {
		err = lfoxfs_group_extend_no_check(sb, o_blocks_count, add);
		if (err)
			goto out;
	}

	if (lfoxfs_blocks_count(es) == n_blocks_count && n_blocks_count_retry == 0)
		goto out;

	err = lfoxfs_alloc_flex_bg_array(sb, n_group + 1);
	if (err)
		goto out;

	err = lfoxfs_mb_alloc_groupinfo(sb, n_group + 1);
	if (err)
		goto out;

	flex_gd = alloc_flex_gd(flexbg_size, o_group, n_group);
	if (flex_gd == NULL) {
		err = -ENOMEM;
		goto out;
	}

	/* Add flex groups. Note that a regular group is a
	 * flex group with 1 group.
	 */
	while (lfoxfs_setup_next_flex_gd(sb, flex_gd, n_blocks_count)) {
		if (time_is_before_jiffies(last_update_time + HZ * 10)) {
			if (last_update_time)
				lfoxfs_msg(sb, KERN_INFO,
					 "resized to %llu blocks",
					 lfoxfs_blocks_count(es));
			last_update_time = jiffies;
		}
		if (lfoxfs_alloc_group_tables(sb, flex_gd, flexbg_size) != 0)
			break;
		err = lfoxfs_flex_group_add(sb, resize_inode, flex_gd);
		if (unlikely(err))
			break;
	}

	if (!err && n_blocks_count_retry) {
		n_blocks_count = n_blocks_count_retry;
		n_blocks_count_retry = 0;
		free_flex_gd(flex_gd);
		flex_gd = NULL;
		if (resize_inode) {
			iput(resize_inode);
			resize_inode = NULL;
		}
		goto retry;
	}

out:
	if (flex_gd)
		free_flex_gd(flex_gd);
	if (resize_inode != NULL)
		iput(resize_inode);
	if (err)
		lfoxfs_warning(sb, "error (%d) occurred during "
			     "file system resize", err);
	lfoxfs_msg(sb, KERN_INFO, "resized filesystem to %llu",
		 lfoxfs_blocks_count(es));
	return err;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_resize_fs);

#if IS_ENABLED(CONFIG_LFOXFS_KUNIT_TESTS)
int lfoxfs_verify_group_input_test(struct super_block *sb,
				 struct lfoxfs_new_group_data *input)
{
	return verify_group_input(sb, input);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_verify_group_input_test);

struct lfoxfs_new_flex_group_data *
lfoxfs_alloc_flex_gd_test(unsigned int flexbg_size, lfoxfs_group_t o_group,
			lfoxfs_group_t n_group)
{
	return alloc_flex_gd(flexbg_size, o_group, n_group);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_alloc_flex_gd_test);

void lfoxfs_free_flex_gd_test(struct lfoxfs_new_flex_group_data *flex_gd)
{
	free_flex_gd(flex_gd);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_free_flex_gd_test);

int lfoxfs_alloc_group_tables_test(struct super_block *sb,
				 struct lfoxfs_new_flex_group_data *flex_gd,
				 unsigned int flexbg_size)
{
	return lfoxfs_alloc_group_tables(sb, flex_gd, flexbg_size);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_alloc_group_tables_test);

int lfoxfs_verify_reserved_gdb_test(struct super_block *sb, lfoxfs_group_t end,
				  struct buffer_head *primary)
{
	return verify_reserved_gdb(sb, end, primary);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_verify_reserved_gdb_test);

int lfoxfs_setup_next_flex_gd_test(struct super_block *sb,
				 struct lfoxfs_new_flex_group_data *flex_gd,
				 lfoxfs_fsblk_t n_blocks_count)
{
	return lfoxfs_setup_next_flex_gd(sb, flex_gd, n_blocks_count);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_setup_next_flex_gd_test);

int lfoxfs_convert_meta_bg_test(struct super_block *sb, struct inode *inode)
{
	return lfoxfs_convert_meta_bg(sb, inode);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_convert_meta_bg_test);
#endif
