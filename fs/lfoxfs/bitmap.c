// SPDX-License-Identifier: GPL-2.0
/*
 *  linux/fs/lfoxfs/bitmap.c
 *
 * Copyright (C) 1992, 1993, 1994, 1995
 * Remy Card (card@masi.ibp.fr)
 * Laboratoire MASI - Institut Blaise Pascal
 * Universite Pierre et Marie Curie (Paris VI)
 */

#include <linux/buffer_head.h>
#include "lfoxfs.h"

unsigned int lfoxfs_count_free(char *bitmap, unsigned int numchars)
{
	return numchars * BITS_PER_BYTE - memweight(bitmap, numchars);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_count_free);

int lfoxfs_inode_bitmap_csum_verify(struct super_block *sb,
				  struct lfoxfs_group_desc *gdp,
				  struct buffer_head *bh)
{
	__u32 hi;
	__u32 provided, calculated;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	int sz;

	if (!lfoxfs_has_feature_metadata_csum(sb))
		return 1;

	sz = LFOXFS_INODES_PER_GROUP(sb) >> 3;
	provided = le16_to_cpu(gdp->bg_inode_bitmap_csum_lo);
	calculated = lfoxfs_chksum(sbi->s_csum_seed, (__u8 *)bh->b_data, sz);
	if (sbi->s_desc_size >= LFOXFS_BG_INODE_BITMAP_CSUM_HI_END) {
		hi = le16_to_cpu(gdp->bg_inode_bitmap_csum_hi);
		provided |= (hi << 16);
	} else
		calculated &= 0xFFFF;

	return provided == calculated;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_inode_bitmap_csum_verify);

void lfoxfs_inode_bitmap_csum_set(struct super_block *sb,
				struct lfoxfs_group_desc *gdp,
				struct buffer_head *bh)
{
	__u32 csum;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	int sz;

	if (!lfoxfs_has_feature_metadata_csum(sb))
		return;

	sz = LFOXFS_INODES_PER_GROUP(sb) >> 3;
	csum = lfoxfs_chksum(sbi->s_csum_seed, (__u8 *)bh->b_data, sz);
	gdp->bg_inode_bitmap_csum_lo = cpu_to_le16(csum & 0xFFFF);
	if (sbi->s_desc_size >= LFOXFS_BG_INODE_BITMAP_CSUM_HI_END)
		gdp->bg_inode_bitmap_csum_hi = cpu_to_le16(csum >> 16);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_inode_bitmap_csum_set);

int lfoxfs_block_bitmap_csum_verify(struct super_block *sb,
				  struct lfoxfs_group_desc *gdp,
				  struct buffer_head *bh)
{
	__u32 hi;
	__u32 provided, calculated;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);
	int sz = LFOXFS_CLUSTERS_PER_GROUP(sb) / 8;

	if (!lfoxfs_has_feature_metadata_csum(sb))
		return 1;

	provided = le16_to_cpu(gdp->bg_block_bitmap_csum_lo);
	calculated = lfoxfs_chksum(sbi->s_csum_seed, (__u8 *)bh->b_data, sz);
	if (sbi->s_desc_size >= LFOXFS_BG_BLOCK_BITMAP_CSUM_HI_END) {
		hi = le16_to_cpu(gdp->bg_block_bitmap_csum_hi);
		provided |= (hi << 16);
	} else
		calculated &= 0xFFFF;

	return provided == calculated;
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_block_bitmap_csum_verify);

void lfoxfs_block_bitmap_csum_set(struct super_block *sb,
				struct lfoxfs_group_desc *gdp,
				struct buffer_head *bh)
{
	int sz = LFOXFS_CLUSTERS_PER_GROUP(sb) / 8;
	__u32 csum;
	struct lfoxfs_sb_info *sbi = LFOXFS_SB(sb);

	if (!lfoxfs_has_feature_metadata_csum(sb))
		return;

	csum = lfoxfs_chksum(sbi->s_csum_seed, (__u8 *)bh->b_data, sz);
	gdp->bg_block_bitmap_csum_lo = cpu_to_le16(csum & 0xFFFF);
	if (sbi->s_desc_size >= LFOXFS_BG_BLOCK_BITMAP_CSUM_HI_END)
		gdp->bg_block_bitmap_csum_hi = cpu_to_le16(csum >> 16);
}
EXPORT_SYMBOL_FOR_LFOXFS_TEST(lfoxfs_block_bitmap_csum_set);
