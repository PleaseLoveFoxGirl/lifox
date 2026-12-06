/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifoxfs/file.c - read and write paths
 *
 * The filesystem deliberately keeps no page cache: every read and write goes
 * straight to the payload blocks.  That costs some throughput on small files
 * but removes writeback, truncation and invalidation races entirely, which
 * matters more for a filesystem meant to hold very large objects.
 */
#include <linux/lifox_math.h>
#include <linux/slab.h>

#include "lifoxfs.h"

static ssize_t lfs_read_iter(struct kiocb *iocb, struct iov_iter *to)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	u64 pos = iocb->ki_pos;
	u64 isize = i_size_read(inode);
	ssize_t done = 0;
	u8 *buf;

	if (pos >= isize)
		return 0;

	buf = kmalloc(LFX_PAYLOAD, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	while (iov_iter_count(to) && pos < isize) {
		u64 lb = pos / LFX_PAYLOAD;
		u32 off = pos % LFX_PAYLOAD;
		size_t take = min_t(u64, iov_iter_count(to), LFX_PAYLOAD - off);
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

	kfree(buf);
	iocb->ki_pos = pos;
	return done;
}

static ssize_t lfs_write_iter(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	u64 pos = iocb->ki_pos;
	ssize_t done = 0;
	u8 *buf;

	buf = kmalloc(LFX_PAYLOAD, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	while (iov_iter_count(from)) {
		u64 lb = pos / LFX_PAYLOAD;
		u32 off = pos % LFX_PAYLOAD;
		size_t take = min_t(size_t, iov_iter_count(from), LFX_PAYLOAD - off);
		int err;

		/* read-modify-write keeps the rest of the block intact */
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

	kfree(buf);
	iocb->ki_pos = pos;
	if (done > 0) {
		if (pos > i_size_read(inode))
			i_size_write(inode, pos);
		{
			struct timespec64 ts = current_time(inode);

			inode_set_mtime_to_ts(inode, ts);
			inode_set_ctime(inode, ts.tv_sec, ts.tv_nsec);
		}
		mark_inode_dirty(inode);
	}
	return done;
}

static int lfs_fsync(struct file *file, loff_t start, loff_t end, int datasync)
{
	return lfx_sync_inode(file_inode(file));
}

static int lfs_flush(struct file *file, fl_owner_t id)
{
	return lfx_sync_inode(file_inode(file));
}

int lfs_setattr(const struct mnt_idmap *idmap, struct dentry *dentry,
		struct iattr *attr)
{
	struct inode *inode = d_inode(dentry);
	int err;

	err = setattr_prepare(idmap, dentry, attr);
	if (err)
		return err;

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
	/* no page cache: readpage and writepage are intentionally absent */
};
