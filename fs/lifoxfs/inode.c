// SPDX-License-Identifier: GPL-2.0-only
/* Extent mapping for Lifox payload blocks. Callers serialize per-inode access. */
#include <linux/lifox_math.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include "lifoxfs.h"

static int valid_phys(struct lfx_sb_info *sbi, u64 start, u64 count)
{
	u64 data_start = sbi->itab_start + sbi->itab_blocks;

	return count && start >= data_start && start < sbi->total_blocks &&
	       count <= sbi->total_blocks - start;
}

static int chain_get(struct lfx_inode_info *info, u64 lb,
		     struct lfx_extent_cpu *out)
{
	int i;

	for (i = 0; i < LFX_EX_INLINE; i++) {
		struct lfx_extent_cpu *ex = &info->di.ex[i];

		if (!ex->count)
			continue;
		if (ex->logical > U64_MAX - ex->count)
			return -EUCLEAN;
		if (lb >= ex->logical && lb - ex->logical < ex->count) {
			*out = *ex;
			return 0;
		}
	}
	return -ENOENT;
}

static int chain_read(struct super_block *sb, u64 block, u8 *buf)
{
	if (!valid_phys(LFX_SB(sb), block, 1))
		return -EUCLEAN;
	return lfx_read_payload(sb, block, 0, buf);
}

static int chain_write(struct super_block *sb, u64 block, const u8 *buf)
{
	if (!valid_phys(LFX_SB(sb), block, 1))
		return -EUCLEAN;
	return lfx_write_payload(sb, block, 0, buf);
}

static int chain_walk(struct inode *inode, u64 lb, struct lfx_extent_cpu *out)
{
	struct super_block *sb = inode->i_sb;
	struct lfx_sb_info *sbi = LFX_SB(sb);
	u64 chain = LFX_I(inode)->di.ex_chain;
	u64 visited = 0;
	u8 *buf;
	int err = -ENOENT;

	if (!chain)
		return -ENOENT;
	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	while (chain) {
		u64 next;
		u32 k;

		if (++visited > sbi->total_blocks) {
			err = -EUCLEAN;
			break;
		}
		err = chain_read(sb, chain, buf);
		if (err)
			break;
		/* A successfully read block without a match is still not found. */
		err = -ENOENT;
		next = get_unaligned_le64(buf);
		for (k = 0; k < sbi->ex_per_block; k++) {
			const u8 *p = buf + 8 + k * 24;
			u64 logical = get_unaligned_le64(p);
			u64 start = get_unaligned_le64(p + 8);
			u64 count = get_unaligned_le64(p + 16);

			if (!count)
				continue;
			if (logical > U64_MAX - count) {
				err = -EUCLEAN;
				goto out;
			}
			if (lb >= logical && lb - logical < count) {
				out->logical = logical;
				out->start = start;
				out->count = count;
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

	if (!logical || !start || !count)
		return -EINVAL;
	err = chain_get(LFX_I(inode), lb, &ex);
	if (err == -ENOENT)
		err = chain_walk(inode, lb, &ex);
	if (err)
		return err;
	if (!valid_phys(LFX_SB(inode->i_sb), ex.start, ex.count))
		return -EUCLEAN;
	*logical = ex.logical;
	*start = ex.start;
	*count = ex.count;
	return 0;
}

int lfs_extent_append(struct inode *inode, u64 logical, u64 start, u64 count)
{
	struct super_block *sb = inode->i_sb;
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct lfx_inode_info *info = LFX_I(inode);
	struct lfx_extent_cpu *ex;
	u64 chain, prev = 0, blk = 0, visited = 0;
	u8 *buf = NULL;
	int i, err;
	u32 k;

	if (!count || !valid_phys(sbi, start, count) ||
	    logical > U64_MAX - count)
		return -EINVAL;
	for (i = 0; i < LFX_EX_INLINE; i++) {
		ex = &info->di.ex[i];
		if (!ex->count)
			continue;
		if (ex->logical > U64_MAX - ex->count ||
		    ex->start > U64_MAX - ex->count)
			return -EUCLEAN;
		if (ex->logical + ex->count == logical &&
		    ex->start + ex->count == start) {
			if (ex->count > U64_MAX - count)
				return -EOVERFLOW;
			ex->count += count;
			return 0;
		}
	}
	for (i = 0; i < LFX_EX_INLINE; i++) {
		ex = &info->di.ex[i];
		if (!ex->count) {
			ex->logical = logical;
			ex->start = start;
			ex->count = count;
			return 0;
		}
	}

	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	chain = info->di.ex_chain;
	while (chain) {
		u64 next;

		if (++visited > sbi->total_blocks) {
			err = -EUCLEAN;
			goto out;
		}
		err = chain_read(sb, chain, buf);
		if (err)
			goto out;
		next = get_unaligned_le64(buf);
		for (k = 0; k < sbi->ex_per_block; k++) {
			u8 *p = buf + 8 + k * 24;

			if (get_unaligned_le64(p + 16))
				continue;
			put_unaligned_le64(logical, p);
			put_unaligned_le64(start, p + 8);
			put_unaligned_le64(count, p + 16);
			err = chain_write(sb, chain, buf);
			goto out;
		}
		prev = chain;
		chain = next;
	}

	/* The new block is complete before any persistent link points to it. */
	err = lfx_alloc_block(sb, &blk);
	if (err)
		goto out;
	memset(buf, 0, LFX_BSIZE);
	put_unaligned_le64(logical, buf + 8);
	put_unaligned_le64(start, buf + 16);
	put_unaligned_le64(count, buf + 24);
	err = chain_write(sb, blk, buf);
	if (err)
		goto out_free_new;
	if (prev) {
		u8 *prevbuf = kmalloc(LFX_BSIZE, GFP_KERNEL);

		if (!prevbuf) {
			err = -ENOMEM;
			goto out_free_new;
		}
		err = chain_read(sb, prev, prevbuf);
		if (!err) {
			put_unaligned_le64(blk, prevbuf);
			err = chain_write(sb, prev, prevbuf);
		}
		kfree(prevbuf);
		/* After a link-write error the link may exist: never free blk. */
		if (err)
			goto out;
	} else {
		info->di.ex_chain = blk;
		err = lfx_write_dinode(sb, inode->i_ino, &info->di);
		if (err)
			goto out;
	}
	inode->i_blocks += LFX_SECTORS_PER_BLOCK;
	err = 0;
	goto out;
out_free_new:
	{
		int free_err = lfx_free_block(sb, blk);

		if (!err)
			err = free_err;
	}
out:
	kfree(buf);
	return err;
}

int lfs_map_block(struct inode *inode, u64 lb, u64 *phys, int alloc)
{
	u64 logical, start, count;
	int err;

	if (!phys)
		return -EINVAL;
	err = lfs_extent_lookup(inode, lb, &logical, &start, &count);
	if (!err) {
		*phys = start + (lb - logical);
		return 0;
	}
	if (err != -ENOENT)
		return err;
	if (!alloc) {
		*phys = 0;
		return 0;
	}
	err = lfx_alloc_block(inode->i_sb, phys);
	if (err)
		return err;
	err = lfs_extent_append(inode, lb, *phys, 1);
	if (err) {
		/* I/O errors can make allocation state uncertain: leak, do not alias. */
		*phys = 0;
		return err;
	}
	inode->i_blocks += LFX_SECTORS_PER_BLOCK;
	return 0;
}

int lfs_get_block(struct inode *inode, u64 lb, void *buf)
{
	u64 phys = 0;
	int err;

	if (!buf)
		return -EINVAL;
	err = lfs_map_block(inode, lb, &phys, 0);
	if (err)
		return err;
	if (!phys) {
		memset(buf, 0, LFX_SB(inode->i_sb)->payload);
		return 0;
	}
	return lfx_read_payload(inode->i_sb, phys, inode->i_ino, buf);
}

int lfs_put_block(struct inode *inode, u64 lb, const void *buf)
{
	u64 phys = 0;
	int err;

	if (!buf)
		return -EINVAL;
	if (inode->i_sb->s_flags & SB_RDONLY)
		return -EROFS;
	err = lfs_map_block(inode, lb, &phys, 1);
	if (err)
		return err;
	return lfx_write_payload(inode->i_sb, phys, inode->i_ino, buf);
}
