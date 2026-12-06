/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifoxfs/inode.c - extent list and payload block mapping
 *
 * Extents are kept in order of creation, not of logical offset: a sequential
 * writer therefore grows exactly one extent, while random writers append new
 * ones.  Lookups scan the list, which stays short for the intended workloads
 * (very large sequential files and very large sparse files).
 */
#include <linux/lifox_math.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "lifoxfs.h"

static int chain_read(struct super_block *sb, u64 block, u8 *buf)
{
	return lfx_read_payload(sb, block, 0, buf);
}

static int chain_write(struct super_block *sb, u64 block, const u8 *buf)
{
	return lfx_write_payload(sb, block, 0, buf);
}

static int chain_get(struct lfx_inode_info *info, u64 lb,
		     struct lfx_extent_cpu *out)
{
	struct lfx_extent_cpu *ex;
	int i;

	for (i = 0; i < LFX_EX_INLINE; i++) {
		ex = &info->di.ex[i];
		if (ex->count && lb >= ex->logical && lb < ex->logical + ex->count) {
			*out = *ex;
			return 0;
		}
	}
	return -ENOENT;
}

static int chain_walk(struct inode *inode, u64 lb, struct lfx_extent_cpu *out)
{
	struct super_block *sb = inode->i_sb;
	struct lfx_inode_info *info = LFX_I(inode);
	u64 chain = info->di.ex_chain;
	u8 *buf;
	int k;
	int err = -ENOENT;

	if (!chain)
		return -ENOENT;

	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	while (chain) {
		u64 next;

		if (chain_read(sb, chain, buf)) {
			err = -EIO;
			break;
		}
		next = get_unaligned_le64(buf);
		for (k = 0; k < LFX_EX_PER_BLOCK; k++) {
			const u8 *p = buf + 8 + k * 24;
			struct lfx_extent_cpu ex;

			ex.logical = get_unaligned_le64(p);
			ex.start = get_unaligned_le64(p + 8);
			ex.count = get_unaligned_le64(p + 16);
			if (!ex.count)
				continue;
			if (lb >= ex.logical && lb < ex.logical + ex.count) {
				*out = ex;
				err = 0;
				goto out;
			}
		}
		chain = next;
	}
out:
	kfree(buf);
	return err;
}

int lfs_extent_lookup(struct inode *inode, u64 lb, u64 *logical,
		      u64 *start, u64 *count)
{
	struct lfx_extent_cpu ex;
	int err;

	err = chain_get(LFX_I(inode), lb, &ex);
	if (err == -ENOENT)
		err = chain_walk(inode, lb, &ex);
	if (err)
		return err;
	*logical = ex.logical;
	*start = ex.start;
	*count = ex.count;
	return 0;
}

/* append one extent, growing the last one when the mapping is contiguous */
int lfs_extent_append(struct inode *inode, u64 logical, u64 start, u64 count)
{
	struct super_block *sb = inode->i_sb;
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct lfx_inode_info *info = LFX_I(inode);
	struct lfx_extent_cpu *ex;
	u64 chain, prev = 0, blk = 0;
	u8 *buf;
	int i, k, err;

	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	mutex_lock(&sbi->lock);
	for (i = 0; i < LFX_EX_INLINE; i++) {
		ex = &info->di.ex[i];
		if (ex->count && ex->logical + ex->count == logical &&
		    ex->start + ex->count == start) {
			ex->count += count;
			mutex_unlock(&sbi->lock);
			kfree(buf);
			return 0;
		}
	}
	for (i = 0; i < LFX_EX_INLINE; i++) {
		ex = &info->di.ex[i];
		if (!ex->count) {
			ex->logical = logical;
			ex->start = start;
			ex->count = count;
			mutex_unlock(&sbi->lock);
			kfree(buf);
			return 0;
		}
	}

	/* reuse a free slot in an existing chain block */
	chain = info->di.ex_chain;
	while (chain) {
		if (chain_read(sb, chain, buf)) {
			mutex_unlock(&sbi->lock);
			kfree(buf);
			return -EIO;
		}
		for (k = 0; k < LFX_EX_PER_BLOCK; k++) {
			u8 *p = buf + 8 + k * 24;

			if (!get_unaligned_le64(p + 16)) {
				put_unaligned_le64(logical, p);
				put_unaligned_le64(start, p + 8);
				put_unaligned_le64(count, p + 16);
				err = chain_write(sb, chain, buf);
				mutex_unlock(&sbi->lock);
				kfree(buf);
				return err;
			}
		}
		prev = chain;
		chain = get_unaligned_le64(buf);
	}
	mutex_unlock(&sbi->lock);

	/* no room anywhere: allocate a new chain block */
	err = lfx_alloc_block(sb, &blk);
	if (err) {
		kfree(buf);
		return err;
	}

	memset(buf, 0, LFX_BSIZE);
	put_unaligned_le64(0, buf);
	put_unaligned_le64(logical, buf + 8);
	put_unaligned_le64(start, buf + 16);
	put_unaligned_le64(count, buf + 24);

	mutex_lock(&sbi->lock);
	if (prev) {
		u8 *prevbuf = kmalloc(LFX_BSIZE, GFP_KERNEL);

		if (!prevbuf) {
			mutex_unlock(&sbi->lock);
			lfx_free_block(sb, blk);
			kfree(buf);
			return -ENOMEM;
		}
		if (!chain_read(sb, prev, prevbuf)) {
			put_unaligned_le64(blk, prevbuf);
			chain_write(sb, prev, prevbuf);
		}
		kfree(prevbuf);
	} else {
		info->di.ex_chain = blk;
	}
	mutex_unlock(&sbi->lock);

	err = chain_write(sb, blk, buf);
	kfree(buf);
	return err;
}

int lfs_map_block(struct inode *inode, u64 lb, u64 *phys, int alloc)
{
	struct super_block *sb = inode->i_sb;
	u64 logical, start, count;
	int err;

	err = lfs_extent_lookup(inode, lb, &logical, &start, &count);
	if (!err) {
		*phys = start + (lb - logical);
		return 0;
	}
	if (!alloc) {
		*phys = 0;
		return 0;
	}
	err = lfx_alloc_block(sb, phys);
	if (err)
		return err;
	err = lfs_extent_append(inode, lb, *phys, 1);
	if (err) {
		lfx_free_block(sb, *phys);
		*phys = 0;
		return err;
	}
	inode->i_blocks++;
	return 0;
}

int lfs_get_block(struct inode *inode, u64 lb, void *buf)
{
	u64 phys = 0;
	int err;

	err = lfs_map_block(inode, lb, &phys, 0);
	if (err)
		return err;
	if (!phys) {
		memset(buf, 0, LFX_PAYLOAD);
		return 0;
	}
	return lfx_read_payload(inode->i_sb, phys, inode->i_ino, buf);
}

int lfs_put_block(struct inode *inode, u64 lb, const void *buf)
{
	u64 phys = 0;
	int err;

	err = lfs_map_block(inode, lb, &phys, 1);
	if (err)
		return err;
	return lfx_write_payload(inode->i_sb, phys, inode->i_ino, buf);
}
