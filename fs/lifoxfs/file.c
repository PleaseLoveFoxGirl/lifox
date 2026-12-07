// SPDX-License-Identifier: GPL-2.0-only
/* Synchronous payload I/O; inode locks serialize mapping and truncation. */
#include <linux/lifox_math.h>
#include <linux/slab.h>
#include "lifoxfs.h"

static ssize_t lfs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct lfx_sb_info *sbi = LFX_SB(inode->i_sb);
	loff_t pos = iocb->ki_pos;
	u64 isize = i_size_read(inode);
	ssize_t done = 0;
	u32 payload = sbi->payload;
	u8 *buf;

	if (pos < 0)
		return -EINVAL;
	if ((u64)pos >= isize)
		return 0;
	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	inode_lock_shared(inode);
	isize = i_size_read(inode);
	while (iov_iter_count(to) && (u64)pos < isize) {
		u64 lb = (u64)pos / payload;
		u32 off = (u64)pos % payload;
		size_t take = min_t(u64, iov_iter_count(to), payload - off);
		int err;

		take = min_t(u64, take, isize - pos);
		err = lfs_get_block(inode, lb, buf);
		if (err) {
			if (!done)
				done = err;
			break;
		}
		if (copy_to_iter(buf + off, take, to) != take) {
			if (!done)
				done = -EFAULT;
			break;
		}
		pos += take;
		done += take;
	}
	inode_unlock_shared(inode);
	memzero_explicit(buf, LFX_BSIZE);
	kfree(buf);
	iocb->ki_pos = pos;
	return done;
}

static ssize_t lfs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	struct lfx_sb_info *sbi = LFX_SB(inode->i_sb);
	loff_t pos = iocb->ki_pos;
	loff_t maxbytes = inode->i_sb->s_maxbytes;
	ssize_t done = 0;
	u32 payload = sbi->payload;
	u8 *buf;

	if (pos < 0)
		return -EINVAL;
	if (pos >= maxbytes)
		return -EFBIG;
	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	inode_lock(inode);
	while (iov_iter_count(from) && pos < maxbytes) {
		u64 lb = (u64)pos / payload;
		u32 off = (u64)pos % payload;
		size_t take = min_t(u64, iov_iter_count(from), payload - off);
		int err;

		take = min_t(u64, take, maxbytes - pos);
		err = lfs_get_block(inode, lb, buf);
		if (err) {
			if (!done)
				done = err;
			break;
		}
		if (copy_from_iter(buf + off, take, from) != take) {
			if (!done)
				done = -EFAULT;
			break;
		}
		err = lfs_put_block(inode, lb, buf);
		if (err) {
			if (!done)
				done = err;
			break;
		}
		pos += take;
		done += take;
	}
	if (done > 0) {
		struct timespec64 ts = current_time(inode);

		if (pos > i_size_read(inode))
			i_size_write(inode, pos);
		inode_set_mtime_to_ts(inode, ts);
		inode_set_ctime(inode, ts.tv_sec, ts.tv_nsec);
		mark_inode_dirty(inode);
	}
	inode_unlock(inode);
	memzero_explicit(buf, LFX_BSIZE);
	kfree(buf);
	iocb->ki_pos = pos;
	return done;
}

static int lfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	struct inode *inode = file_inode(file);
	int err;

	inode_lock(inode);
	err = lfx_sync_inode(inode);
	inode_unlock(inode);
	return err;
}

static int lfs_flush(struct file *file, fl_owner_t id)
{
	return lfs_fsync(file, 0, LLONG_MAX, 0);
}

int lfs_setattr(const struct mnt_idmap *idmap, struct dentry *dentry,
		struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	int err;

	err = setattr_prepare(idmap, dentry, attr);
	if (err)
		return err;
	if ((attr->ia_valid & ATTR_SIZE) && attr->ia_size < 0)
		return -EINVAL;
	if (attr->ia_valid & ATTR_SIZE) {
		err = lfx_truncate(inode, attr->ia_size);
		if (err)
			return err;
	}
	err = simple_setattr(idmap, dentry, attr);
	if (err)
		return err;
	return lfx_sync_inode(inode);
}

const struct file_operations lfs_file_operations = {
	.read_iter	= lfs_read_iter,
	.write_iter	= lfs_write_iter,
	.llseek		= generic_file_llseek,
	.fsync		= lfs_fsync,
	.flush		= lfs_flush,
};

const struct inode_operations lfs_file_inode_ops = {
	.setattr	= lfs_setattr,
	.getattr	= simple_getattr,
};

const struct address_space_operations lfs_aops = {
};
