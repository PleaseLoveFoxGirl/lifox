/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifoxfs/super.c - mount, superblock, block allocator and inode table
 */
#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/blkdev.h>
#include <linux/fs_context.h>
#include <linux/lifox_math.h>
#include <linux/lifox_param.h>
#include <linux/module.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "lifoxfs.h"

static const struct super_operations lfx_sops;
static int lfx_sync_fs(struct super_block *sb, int wait);
static_assert(sizeof(struct lfx_super_disk) == LFX_BSIZE);
static_assert(sizeof(struct lfx_dinode_disk) == LFX_INODE_SIZE);
static_assert(sizeof(struct lfx_dirent_disk) == LFX_DIRENT_SIZE);
static_assert(sizeof(struct lfx_extent) == 24);

/* ------------------------------------------------------------- block I/O */
static int lfx_aad(u8 aad[16], u64 owner, u64 block)
{
	if (!block)
		return -EINVAL;
	put_unaligned_le64(owner, aad);
	put_unaligned_le64(block, aad + 8);
	return 0;
}

int lfx_read_payload(struct super_block *sb, u64 block, u64 owner, void *dst)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct buffer_head *bh;
	int err = 0;

	if (!dst || block < sbi->itab_start + sbi->itab_blocks ||
	    block >= sbi->total_blocks)
		return -EINVAL;
	bh = sb_bread(sb, block);
	if (!bh)
		return -EIO;
	if (sbi->sealed) {
		u8 aad[16];

		lfx_aad(aad, owner, block);
		err = lifox_aead_decrypt(sbi->key, bh->b_data + sbi->payload,
					 aad, sizeof(aad), bh->b_data, sbi->payload,
					 bh->b_data + sbi->payload + LFX_XNONCE, dst);
		if (err)
			err = -EBADMSG;
	} else {
		memcpy(dst, bh->b_data, sbi->payload);
	}
	brelse(bh);
	return err;
}

int lfx_write_payload(struct super_block *sb, u64 block, u64 owner, const void *src)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct buffer_head *bh;
	u8 *buf;
	int err = 0;

	if (!src || block < sbi->itab_start + sbi->itab_blocks ||
	    block >= sbi->total_blocks)
		return -EINVAL;
	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	memset(buf, 0, LFX_BSIZE);
	memcpy(buf, src, sbi->payload);
	if (sbi->sealed) {
		u8 aad[16];
		u8 *nonce = buf + sbi->payload;

		lfx_aad(aad, owner, block);
		get_random_bytes(nonce, LFX_XNONCE);
		err = lifox_aead_encrypt(sbi->key, nonce, aad, sizeof(aad), src,
					 sbi->payload, buf, nonce + LFX_XNONCE);
		if (err)
			err = -EIO;
	}
	bh = err ? NULL : sb_getblk(sb, block);
	if (!bh) {
		if (!err)
			err = -EIO;
		goto out;
	}
	memcpy(bh->b_data, buf, LFX_BSIZE);
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	err = sync_dirty_buffer(bh);
	brelse(bh);
out:
	memzero_explicit(buf, LFX_BSIZE);
	kfree(buf);
	return err;
}

/* ----------------------------------------------------------------- bitmap */
int lfx_alloc_block(struct super_block *sb, u64 *out)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	u64 data_start = sbi->itab_start + sbi->itab_blocks;
	u64 from, span, b, found = 0;
	int err = 0;

	if (!out)
		return -EINVAL;
	mutex_lock(&sbi->lock);
	if (!sbi->free_blocks) {
		err = -ENOSPC;
		goto out_unlock;
	}
	from = max(sbi->alloc_hint, data_start);
	span = sbi->total_blocks - data_start;
	for (b = 0; b < span; b++) {
		u64 blk = data_start + (from - data_start + b) % span;
		u64 base = (blk / LFX_BITMAP_BITS) * LFX_BITMAP_BITS;
		u64 bblk = sbi->bitmap_start + blk / LFX_BITMAP_BITS;
		u32 off = blk % LFX_BITMAP_BITS;
		u32 limit = min_t(u64, LFX_BITMAP_BITS, sbi->total_blocks - base);
		struct buffer_head *bh = sb_bread(sb, bblk);
		u32 bit;

		if (!bh) {
			err = -EIO;
			break;
		}
		bit = find_next_zero_bit((unsigned long *)bh->b_data, limit, off);
		if (bit >= limit) {
			brelse(bh);
			continue;
		}
		found = base + bit;
		set_bit(bit, (unsigned long *)bh->b_data);
		mark_buffer_dirty(bh);
		err = sync_dirty_buffer(bh);
		brelse(bh);
		if (!err)
			sbi->free_blocks--;
		sbi->alloc_hint = found + 1 < sbi->total_blocks ? found + 1 : data_start;
		break;
	}
	if (!found && !err)
		err = -ENOSPC;
	if (!err) {
		err = lfx_sync_fs(sb, 1);
		if (!err)
			*out = found;
	}
out_unlock:
	mutex_unlock(&sbi->lock);
	return err;
}

int lfx_free_block(struct super_block *sb, u64 block)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	u64 data_start = sbi->itab_start + sbi->itab_blocks;
	u64 bblk = sbi->bitmap_start + block / LFX_BITMAP_BITS;
	u32 off = block % LFX_BITMAP_BITS;
	struct buffer_head *bh;
	int err = 0;

	if (block < data_start || block >= sbi->total_blocks)
		return -EINVAL;
	mutex_lock(&sbi->lock);
	bh = sb_bread(sb, bblk);
	if (!bh) {
		err = -EIO;
		goto out_unlock;
	}
	if (!test_bit(off, (unsigned long *)bh->b_data)) {
		err = -EUCLEAN;
		goto out_brelse;
	}
	clear_bit(off, (unsigned long *)bh->b_data);
	mark_buffer_dirty(bh);
	err = sync_dirty_buffer(bh);
	if (!err) {
		sbi->free_blocks++;
		if (sbi->free_blocks > sbi->total_blocks - data_start)
			err = -EUCLEAN;
	}
	if (block < sbi->alloc_hint)
		sbi->alloc_hint = block;
	{
		int sync_err = lfx_sync_fs(sb, 1);

		if (!err)
			err = sync_err;
	}
out_brelse:
	brelse(bh);
out_unlock:
	mutex_unlock(&sbi->lock);
	return err;
}

/* ------------------------------------------------------------- inode I/O */
static void lfx_inode_pos(struct lfx_sb_info *sbi, u64 ino, u64 *block, u32 *off)
{
	*block = sbi->itab_start + (ino * LFX_INODE_SIZE) / LFX_BSIZE;
	*off = (ino * LFX_INODE_SIZE) % LFX_BSIZE;
}

int lfx_read_dinode(struct super_block *sb, u64 ino, struct lfx_dinode *out)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct lfx_dinode_disk *d;
	struct buffer_head *bh;
	u64 block;
	u32 off;
	int i;

	if (!ino || ino >= sbi->itab_blocks * (LFX_BSIZE / LFX_INODE_SIZE))
		return -EINVAL;

	lfx_inode_pos(sbi, ino, &block, &off);
	bh = sb_bread(sb, block);
	if (!bh)
		return -EIO;
	d = (struct lfx_dinode_disk *)(bh->b_data + off);
	out->mode = le16_to_cpu(d->mode);
	out->flags = le16_to_cpu(d->flags);
	out->uid = le32_to_cpu(d->uid);
	out->gid = le32_to_cpu(d->gid);
	out->size = le64_to_cpu(d->size);
	out->blocks = le64_to_cpu(d->blocks);
	out->mtime = le64_to_cpu(d->mtime);
	out->nlink = le32_to_cpu(d->nlink);
	out->ex_chain = le32_to_cpu(d->ex_chain);
	for (i = 0; i < LFX_EX_INLINE; i++) {
		out->ex[i].logical = le64_to_cpu(d->ex[i].logical);
		out->ex[i].start = le64_to_cpu(d->ex[i].start);
		out->ex[i].count = le64_to_cpu(d->ex[i].count);
	}
	brelse(bh);
	return 0;
}

int lfx_write_dinode(struct super_block *sb, u64 ino, const struct lfx_dinode *in)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct lfx_dinode_disk *d;
	struct buffer_head *bh;
	u64 block;
	u32 off;
	int i, err = 0;

	if (!ino || ino >= sbi->itab_blocks * (LFX_BSIZE / LFX_INODE_SIZE))
		return -EINVAL;

	lfx_inode_pos(sbi, ino, &block, &off);
	bh = sb_bread(sb, block);
	if (!bh)
		return -EIO;
	d = (struct lfx_dinode_disk *)(bh->b_data + off);
	memset(d, 0, LFX_INODE_SIZE);
	d->mode = cpu_to_le16(in->mode);
	d->flags = cpu_to_le16(in->flags);
	d->uid = cpu_to_le32(in->uid);
	d->gid = cpu_to_le32(in->gid);
	d->size = cpu_to_le64(in->size);
	d->blocks = cpu_to_le64(in->blocks);
	d->mtime = cpu_to_le64(in->mtime);
	d->nlink = cpu_to_le32(in->nlink);
	d->ex_chain = cpu_to_le32(in->ex_chain);
	for (i = 0; i < LFX_EX_INLINE; i++) {
		d->ex[i].logical = cpu_to_le64(in->ex[i].logical);
		d->ex[i].start = cpu_to_le64(in->ex[i].start);
		d->ex[i].count = cpu_to_le64(in->ex[i].count);
	}
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	err = sync_dirty_buffer(bh);
	brelse(bh);
	return err;
}

int lfx_alloc_inode(struct super_block *sb, u16 mode, u64 *out)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	u64 max = sbi->itab_blocks * (LFX_BSIZE / LFX_INODE_SIZE);
	u64 ino, i;
	int err = -ENOSPC;

	if (!out || !mode)
		return -EINVAL;
	mutex_lock(&sbi->lock);
	if (!sbi->free_inodes)
		goto out;
	for (i = 1; i < max; i++) {
		struct lfx_dinode di;

		ino = (sbi->root_ino + i) % max;
		if (!ino)
			continue;
		err = lfx_read_dinode(sb, ino, &di);
		if (err)
			goto out;
		if (di.nlink || di.mode)
			continue;
		memset(&di, 0, sizeof(di));
		di.mode = mode;
		di.nlink = 1;
		di.mtime = ktime_get_real_seconds();
		err = lfx_write_dinode(sb, ino, &di);
		if (err)
			goto out;
		sbi->free_inodes--;
		err = lfx_sync_fs(sb, 1);
		if (err)
			goto out;
		*out = ino;
		err = 0;
		goto out;
	}
	err = -ENOSPC;
out:
	mutex_unlock(&sbi->lock);
	return err;
}

int lfx_release_inode(struct super_block *sb, u64 ino)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct lfx_dinode di;
	int err;

	if (!ino || ino == sbi->root_ino)
		return -EINVAL;
	memset(&di, 0, sizeof(di));
	mutex_lock(&sbi->lock);
	err = lfx_read_dinode(sb, ino, &di);
	if (err)
		goto out_release;
	if (!di.mode && !di.nlink) {
		err = -EUCLEAN;
		goto out_release;
	}
	memset(&di, 0, sizeof(di));
	err = lfx_write_dinode(sb, ino, &di);
	if (!err) {
		if (sbi->free_inodes >= sbi->itab_blocks *
		    (LFX_BSIZE / LFX_INODE_SIZE) - 1)
			err = -EUCLEAN;
		else
			sbi->free_inodes++;
		{
			int sync_err = lfx_sync_fs(sb, 1);

			if (!err)
				err = sync_err;
		}
	}
out_release:
	mutex_unlock(&sbi->lock);
	return err;
}

int lfx_sync_inode(struct inode *inode)
{
	struct lfx_inode_info *info = LFX_I(inode);
	struct lfx_dinode *di;

	if (!info)
		return -EINVAL;
	di = &info->di;
	di->mode = inode->i_mode;
	di->uid = from_kuid(&init_user_ns, inode->i_uid);
	di->gid = from_kgid(&init_user_ns, inode->i_gid);
	di->size = i_size_read(inode);
	if (inode->i_blocks % LFX_SECTORS_PER_BLOCK)
		return -EUCLEAN;
	di->blocks = inode->i_blocks / LFX_SECTORS_PER_BLOCK;
	di->nlink = inode->i_nlink;
	di->mtime = inode_get_mtime(inode).tv_sec;
	return lfx_write_dinode(inode->i_sb, inode->i_ino, di);
}

static int lfx_free_range(struct super_block *sb, u64 start, u64 count)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	u64 data_start = sbi->itab_start + sbi->itab_blocks;
	u64 i;
	int err;

	if (start < data_start || start >= sbi->total_blocks ||
	    count > sbi->total_blocks - start)
		return -EUCLEAN;
	for (i = 0; i < count; i++) {
		err = lfx_free_block(sb, start + i);
		if (err)
			return err;
	}
	return 0;
}

/* Remove references before freeing blocks: a crash may leak, never alias. */
int lfx_truncate(struct inode *inode, u64 newsize)
{
	struct super_block *sb = inode->i_sb;
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct lfx_inode_info *info = LFX_I(inode);
	struct lfx_dinode *di;
	u32 payload = sbi->payload;
	u64 newlb, chain, first_chain, freed = 0, chain_freed = 0, visited = 0;
	u64 data_start = sbi->itab_start + sbi->itab_blocks;
	u8 *buf;
	int i, err = 0;

	if (!info || newsize > LLONG_MAX || newsize > U64_MAX - payload + 1)
		return -EINVAL;
	if (inode->i_sb->s_flags & SB_RDONLY)
		return -EROFS;
	di = &info->di;
	newlb = (newsize + payload - 1) / payload;
	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (i = 0; i < LFX_EX_INLINE; i++) {
		struct lfx_extent_cpu *ex = &di->ex[i];
		u64 start, count;

		if (!ex->count)
			continue;
		if (ex->logical > U64_MAX - ex->count) {
			err = -EUCLEAN;
			goto out;
		}
		if (ex->logical >= newlb) {
			start = ex->start;
			count = ex->count;
			ex->logical = 0;
			ex->start = 0;
			ex->count = 0;
		} else if (ex->logical + ex->count > newlb) {
			u64 keep = newlb - ex->logical;

			start = ex->start + keep;
			count = ex->count - keep;
			ex->count = keep;
		} else {
			continue;
		}
		err = lfx_write_dinode(sb, inode->i_ino, di);
		if (err)
			goto out;
		err = lfx_free_range(sb, start, count);
		if (err)
			goto out;
		freed += count;
	}

	first_chain = di->ex_chain;
	chain = first_chain;
	while (chain) {
		u64 next;
		int k;
		bool changed = false;

		if (++visited > sbi->total_blocks ||
		    chain < data_start || chain >= sbi->total_blocks) {
			err = -EUCLEAN;
			goto out;
		}
		err = lfx_read_payload(sb, chain, 0, buf);
		if (err)
			goto out;
		next = get_unaligned_le64(buf);
		for (k = 0; k < sbi->ex_per_block; k++) {
			u8 *p = buf + 8 + k * 24;
			u64 logical = get_unaligned_le64(p);
			u64 start = get_unaligned_le64(p + 8);
			u64 count = get_unaligned_le64(p + 16);
			u64 free_start, free_count;

			if (!count)
				continue;
			if (logical > U64_MAX - count) {
				err = -EUCLEAN;
				goto out;
			}
			if (logical >= newlb) {
				free_start = start;
				free_count = count;
				memset(p, 0, 24);
			} else if (logical + count > newlb) {
				u64 keep = newlb - logical;

				free_start = start + keep;
				free_count = count - keep;
				put_unaligned_le64(keep, p + 16);
			} else {
				continue;
			}
			changed = true;
			err = lfx_write_payload(sb, chain, 0, buf);
			if (err)
				goto out;
			err = lfx_free_range(sb, free_start, free_count);
			if (err)
				goto out;
			freed += free_count;
		}
		if (changed && newsize) {
			/* Entries were persisted individually above. */
			changed = false;
		}
		chain = next;
	}

	if (!newsize && first_chain) {
		di->ex_chain = 0;
		err = lfx_write_dinode(sb, inode->i_ino, di);
		if (err)
			goto out;
		chain = first_chain;
		visited = 0;
		while (chain) {
			u64 next;

			if (++visited > sbi->total_blocks ||
			    chain < data_start || chain >= sbi->total_blocks) {
				err = -EUCLEAN;
				goto out;
			}
			err = lfx_read_payload(sb, chain, 0, buf);
			if (err)
				goto out;
			next = get_unaligned_le64(buf);
			err = lfx_free_block(sb, chain);
			if (err)
				goto out;
			chain_freed++;
			chain = next;
		}
	}

	if (!err && newsize && newsize % payload) {
		u64 last = newlb - 1;
		u64 phys = 0;

		err = lfs_map_block(inode, last, &phys, 0);
		if (err)
			goto out;
		if (phys) {
			err = lfs_get_block(inode, last, buf);
			if (err)
				goto out;
			memset(buf + newsize % payload, 0, payload - newsize % payload);
			err = lfs_put_block(inode, last, buf);
			if (err)
				goto out;
		}
	}
out:
	{
		u64 sector_freed = (freed + chain_freed) * LFX_SECTORS_PER_BLOCK;

		inode->i_blocks -= min_t(u64, sector_freed, inode->i_blocks);
		di->blocks = inode->i_blocks / LFX_SECTORS_PER_BLOCK;
	}
	if (!err) {
		i_size_write(inode, newsize);
		di->size = newsize;
	}
	{
		int sync_err = lfx_write_dinode(sb, inode->i_ino, di);

		if (!err)
			err = sync_err;
	}
	kfree(buf);
	return err;
}

/* ------------------------------------------------------------------ iget */
void lfx_init_inode_ops(struct inode *inode)
{
	switch (inode->i_mode & S_IFMT) {
	case S_IFDIR:
		inode->i_fop = &lfs_dir_operations;
		inode->i_op = &lfs_dir_inode_ops;
		break;
	case S_IFREG:
		inode->i_fop = &lfs_file_operations;
		inode->i_op = &lfs_file_inode_ops;
		inode->i_mapping->a_ops = &lfs_aops;
		break;
	default:
		init_special_inode(inode, inode->i_mode, 0);
		break;
	}
}

struct inode *lfx_iget(struct super_block *sb, u64 ino)
{
	struct lfx_inode_info *info;
	struct inode *inode;
	struct timespec64 ts;
	int err;

	inode = iget_locked(sb, ino);
	if (!inode)
		return ERR_PTR(-ENOMEM);
	if (!(inode_state_read(inode) & I_NEW))
		return inode;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info) {
		iget_failed(inode);
		return ERR_PTR(-ENOMEM);
	}
	err = lfx_read_dinode(sb, ino, &info->di);
	if (err) {
		kfree(info);
		iget_failed(inode);
		return ERR_PTR(err);
	}
	if (!info->di.mode || !info->di.nlink ||
	    (!S_ISREG(info->di.mode) && !S_ISDIR(info->di.mode)) ||
	    info->di.blocks > (u64)LLONG_MAX / LFX_SECTORS_PER_BLOCK) {
		kfree(info);
		iget_failed(inode);
		return ERR_PTR(-EUCLEAN);
	}
	inode->i_private = info;
	inode->i_mode = info->di.mode;
	i_uid_write(inode, info->di.uid);
	i_gid_write(inode, info->di.gid);
	set_nlink(inode, info->di.nlink);
	inode->i_size = info->di.size;
	inode->i_blocks = info->di.blocks * LFX_SECTORS_PER_BLOCK;
	ts.tv_sec = info->di.mtime;
	ts.tv_nsec = 0;
	inode_set_atime_to_ts(inode, ts);
	inode_set_mtime_to_ts(inode, ts);
	inode_set_ctime(inode, ts.tv_sec, ts.tv_nsec);
	lfx_init_inode_ops(inode);
	unlock_new_inode(inode);
	return inode;
}

/* ------------------------------------------------------------ super ops */
static void lfx_evict_inode(struct inode *inode)
{
	if (inode->i_private && !inode->i_nlink) {
		int err = lfx_truncate(inode, 0);

		if (!err)
			err = lfx_release_inode(inode->i_sb, inode->i_ino);
		if (err)
			pr_err("lifoxfs: inode %llu cleanup failed: %d\n",
			       (unsigned long long)inode->i_ino, err);
	}
	clear_inode(inode);
}

static void lfx_free_inode(struct inode *inode)
{
	kfree(inode->i_private);
}

static int lfx_write_inode(struct inode *inode, struct writeback_control *wbc)
{
	return lfx_sync_inode(inode);
}

static int lfx_sync_fs(struct super_block *sb, int wait)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct lfx_super_disk *d;
	struct buffer_head *bh;

	bh = sb_bread(sb, 0);
	if (!bh)
		return -EIO;
	d = (struct lfx_super_disk *)bh->b_data;
	d->free_blocks = cpu_to_le64(sbi->free_blocks);
	d->free_inodes = cpu_to_le64(sbi->free_inodes);
	mark_buffer_dirty(bh);
	{
		int err = sync_dirty_buffer(bh);

		brelse(bh);
		return err;
	}
}

static void lfx_put_super(struct super_block *sb)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);

	if (lfx_sync_fs(sb, 1))
		pr_err("lifoxfs: final superblock sync failed\n");
	sb->s_fs_info = NULL;
	if (sbi)
		memzero_explicit(sbi->key, sizeof(sbi->key));
	kfree(sbi);
}

static int lfx_statfs(struct dentry *dentry, struct kstatfs *buf)
{
	struct super_block *sb = dentry->d_sb;
	struct lfx_sb_info *sbi = LFX_SB(sb);

	buf->f_type = sb->s_magic;
	buf->f_bsize = LFX_BSIZE;
	buf->f_blocks = sbi->total_blocks;
	buf->f_bfree = sbi->free_blocks;
	buf->f_bavail = sbi->free_blocks;
	buf->f_files = sbi->itab_blocks * (LFX_BSIZE / LFX_INODE_SIZE);
	buf->f_ffree = sbi->free_inodes;
	buf->f_namelen = LFX_DIRENT_SIZE - 17;
	return 0;
}

static const struct super_operations lfx_sops = {
	.evict_inode	= lfx_evict_inode,
	.free_inode	= lfx_free_inode,
	.write_inode	= lfx_write_inode,
	.sync_fs	= lfx_sync_fs,
	.put_super	= lfx_put_super,
	.statfs		= lfx_statfs,
};

/* --------------------------------------------------------------- mount */
static int lfx_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct lfx_sb_info *sbi;
	struct buffer_head *bh;
	struct lfx_super_disk *d;
	struct inode *root;
	u8 verifier[16];
	const char *password = lifox_get_password();
	bool want_cipher = !strcmp(lifox_get_cipher(), "lifox");
	bool sealed;
	bool cipher_none = !strcmp(lifox_get_cipher(), "none");
	int err;

	if (!cipher_none && !want_cipher)
		return -EINVAL;
	sb_set_blocksize(sb, LFX_BSIZE);
	sbi = kzalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return -ENOMEM;
	mutex_init(&sbi->lock);
	sbi->sb = sb;
	sb->s_fs_info = sbi;

	bh = sb_bread(sb, 0);
	if (!bh) {
		err = -EIO;
		goto out;
	}
	d = (struct lfx_super_disk *)bh->b_data;
	if (memcmp(d->magic, LFX_MAGIC, LFX_MAGIC_LEN)) {
		brelse(bh);
		pr_err("lifoxfs: bad magic\n");
		err = -EINVAL;
		goto out;
	}
	{
		u32 version = le32_to_cpu(d->version);

		if ((version != LFX_VERSION_V1 && version != LFX_VERSION) ||
		    le32_to_cpu(d->block_size) != LFX_BSIZE ||
		    le32_to_cpu(d->inode_size) != LFX_INODE_SIZE) {
			brelse(bh);
			err = -EINVAL;
			goto out;
		}
		sbi->total_blocks = le64_to_cpu(d->total_blocks);
		sbi->bitmap_start = le64_to_cpu(d->bitmap_start);
		sbi->bitmap_blocks = le64_to_cpu(d->bitmap_blocks);
		sbi->itab_start = le64_to_cpu(d->itab_start);
		sbi->itab_blocks = le64_to_cpu(d->itab_blocks);
		sbi->free_blocks = le64_to_cpu(d->free_blocks);
		sbi->free_inodes = le64_to_cpu(d->free_inodes);
		sbi->root_ino = le64_to_cpu(d->root_ino);
		sbi->flags = le32_to_cpu(d->flags);
		if (version == LFX_VERSION_V1 && (sbi->flags & LFX_SB_SEALED)) {
			brelse(bh);
			pr_err("lifoxfs: legacy sealed v1 uses unsafe nonces; refusing mount\n");
			err = -EOPNOTSUPP;
			goto out;
		}
	}
	memcpy(sbi->salt, d->salt, sizeof(sbi->salt));
	memcpy(verifier, d->verifier, sizeof(verifier));
	brelse(bh);

	sealed = !!(sbi->flags & LFX_SB_SEALED);
	{
		u64 expected_bitmap, data_start, inode_count, device_blocks;

		if (!sbi->total_blocks || sbi->total_blocks > (u64)U32_MAX + 1 ||
		    (sbi->flags & ~LFX_KNOWN_FLAGS) || !sbi->itab_blocks) {
			err = -EINVAL;
			goto out;
		}
		expected_bitmap = (sbi->total_blocks - 1) / LFX_BITMAP_BITS + 1;
		if (sbi->bitmap_start != 1 || sbi->bitmap_blocks != expected_bitmap ||
		    sbi->itab_start != 1 + expected_bitmap ||
		    sbi->itab_start > U64_MAX - sbi->itab_blocks) {
			err = -EINVAL;
			goto out;
		}
		data_start = sbi->itab_start + sbi->itab_blocks;
		device_blocks = bdev_nr_bytes(sb->s_bdev) >> 12;
		if (data_start >= sbi->total_blocks ||
		    sbi->total_blocks > device_blocks) {
			err = -EINVAL;
			goto out;
		}
		inode_count = sbi->itab_blocks * (LFX_BSIZE / LFX_INODE_SIZE);
		if (inode_count <= LFX_ROOT_INO ||
		    sbi->root_ino != LFX_ROOT_INO ||
		    sbi->free_blocks > sbi->total_blocks - data_start ||
		    sbi->free_inodes > inode_count - 1) {
			err = -EINVAL;
			goto out;
		}
		sbi->payload = sealed ? LFX_SEALED_PAYLOAD : LFX_PAYLOAD_MAX;
		sbi->ex_per_block = (sbi->payload - 8) / 24;
		sbi->dirent_per_block = sbi->payload / LFX_DIRENT_SIZE;
		sbi->alloc_hint = data_start;
	}

	if (sealed) {
		u8 check[32];

		if (!password[0]) {
			pr_err("lifoxfs: sealed volume needs lifox.password=\n");
			err = -EACCES;
			goto out;
		}
		if (!want_cipher) {
			pr_err("lifoxfs: sealed volume cannot be mounted with cipher=none\n");
			err = -EINVAL;
			goto out;
		}
		err = lifox_kdf(password, strlen(password), sbi->salt, sbi->key);
		if (err)
			goto out;
		lifox_sha256(sbi->key, LIFOX_KEY_SIZE, check);
		if (!lifox_consttime_eq(check, verifier, sizeof(verifier))) {
			pr_err("lifoxfs: wrong password\n");
			memzero_explicit(sbi->key, sizeof(sbi->key));
			err = -EACCES;
			goto out;
		}
		sbi->sealed = true;
	} else if (want_cipher) {
		pr_err("lifoxfs: volume is not sealed but lifox.cipher=lifox\n");
		err = -EINVAL;
		goto out;
	}

	sb->s_magic = 0x4c465831;
	sb->s_op = &lfx_sops;
	sb->s_maxbytes = MAX_LFS_FILESIZE;
	sb->s_time_gran = 1;
	sb->s_blocksize = LFX_BSIZE;
	sb->s_blocksize_bits = 12;

	root = lfx_iget(sb, sbi->root_ino);
	if (IS_ERR(root)) {
		err = PTR_ERR(root);
		goto out;
	}
	if (!S_ISDIR(root->i_mode) || root->i_nlink < 2) {
		iput(root);
		err = -EUCLEAN;
		goto out;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		err = -ENOMEM;
		goto out;
	}

	pr_info("lifoxfs: mounted %llu blocks, %llu free, %s\n",
		sbi->total_blocks, sbi->free_blocks, sealed ? "sealed" : "plain");
	return 0;

out:
	sb->s_fs_info = NULL;
	if (sbi) {
		memzero_explicit(sbi->key, sizeof(sbi->key));
		memzero_explicit(verifier, sizeof(verifier));
	}
	kfree(sbi);
	return err;
}

static int lfx_get_tree(struct fs_context *fc)
{
	return get_tree_bdev(fc, lfx_fill_super);
}

static const struct fs_context_operations lfx_context_ops = {
	.get_tree	= lfx_get_tree,
};

static int lfx_init_fs_context(struct fs_context *fc)
{
	fc->ops = &lfx_context_ops;
	return 0;
}

static struct file_system_type lfx_fs_type = {
	.owner			= THIS_MODULE,
	.name			= "lifoxfs",
	.init_fs_context	= lfx_init_fs_context,
	.kill_sb		= kill_block_super,
	.fs_flags		= FS_REQUIRES_DEV,
};

static int __init lfx_init(void)
{
	return register_filesystem(&lfx_fs_type);
}

static void __exit lfx_exit(void)
{
	unregister_filesystem(&lfx_fs_type);
}

module_init(lfx_init);
module_exit(lfx_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Lifox filesystem: bitmap allocator, extents, sealed volumes");

