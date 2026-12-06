/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifoxfs/dir.c - directories
 *
 * A directory is a flat array of 408 byte entries.  Entry i lives at byte
 * offset i * 408 of the directory payload, and because 10 entries fill a
 * payload block exactly, no entry ever straddles two blocks.  Deleted entries
 * keep their slot with ino = 0 and are reused before the array grows.
 */
#include <linux/lifox_math.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "lifoxfs.h"

static u64 dir_entries(struct inode *dir)
{
	return i_size_read(dir) / LFX_DIRENT_SIZE;
}

static int dir_slot(struct inode *dir, u64 idx, struct lfx_dirent_disk *de,
		    int write)
{
	u8 *buf;
	u64 lb;
	u32 off;
	int err;

	if (!write && idx >= dir_entries(dir))
		return -ENOENT;
	buf = kmalloc(LFX_PAYLOAD, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	lb = idx / LFX_DIRENT_PER_BLOCK;
	off = (idx % LFX_DIRENT_PER_BLOCK) * LFX_DIRENT_SIZE;
	err = lfs_get_block(dir, lb, buf);
	if (!err) {
		if (write) {
			memcpy(buf + off, de, LFX_DIRENT_SIZE);
			err = lfs_put_block(dir, lb, buf);
		} else {
			memcpy(de, buf + off, LFX_DIRENT_SIZE);
		}
	}
	kfree(buf);
	return err;
}

static u32 dir_hash(const char *name, size_t len)
{
	u32 h = 2166136261U;
	size_t i;

	for (i = 0; i < len; i++) {
		h ^= (u8)name[i];
		h *= 16777619U;
	}
	return h;
}

int lfs_dir_lookup(struct inode *dir, const char *name, size_t len, u64 *ino)
{
	u64 i, n = dir_entries(dir);

	if (len >= LFX_DIRENT_SIZE - 16)
		return -ENAMETOOLONG;

	for (i = 0; i < n; i++) {
		struct lfx_dirent_disk de;

		if (dir_slot(dir, i, &de, 0))
			continue;
		if (!le64_to_cpu(de.ino))
			continue;
		if (le16_to_cpu(de.namelen) != len)
			continue;
		if (!memcmp(de.name, name, len)) {
			*ino = le64_to_cpu(de.ino);
			return 0;
		}
	}
	return -ENOENT;
}

int lfs_dir_add(struct inode *dir, const char *name, size_t len, u64 ino, u8 type)
{
	struct lfx_dirent_disk de;
	u64 i, n = dir_entries(dir);
	u64 slot = U64_MAX;

	if (len >= LFX_DIRENT_SIZE - 16)
		return -ENAMETOOLONG;

	for (i = 0; i < n; i++) {
		if (dir_slot(dir, i, &de, 0))
			continue;
		if (!le64_to_cpu(de.ino)) {
			slot = i;
			break;
		}
	}
	if (slot == U64_MAX)
		slot = n;

	memset(&de, 0, sizeof(de));
	de.ino = cpu_to_le64(ino);
	de.hash = cpu_to_le32(dir_hash(name, len));
	de.namelen = cpu_to_le16(len);
	de.type = type;
	memcpy(de.name, name, len);

	if (dir_slot(dir, slot, &de, 1))
		return -EIO;

	if (slot == n) {
		i_size_write(dir, (n + 1) * LFX_DIRENT_SIZE);
		{
			struct timespec64 ts = current_time(dir);

			inode_set_mtime_to_ts(dir, ts);
			inode_set_ctime(dir, ts.tv_sec, ts.tv_nsec);
		}
		mark_inode_dirty(dir);
	}
	return lfx_sync_inode(dir);
}

int lfs_dir_del(struct inode *dir, const char *name, size_t len)
{
	struct lfx_dirent_disk de;
	u64 i, n = dir_entries(dir);

	for (i = 0; i < n; i++) {
		if (dir_slot(dir, i, &de, 0))
			continue;
		if (!le64_to_cpu(de.ino))
			continue;
		if (le16_to_cpu(de.namelen) != len || memcmp(de.name, name, len))
			continue;
		memset(de.name, 0, sizeof(de.name));
		de.ino = 0;
		de.namelen = 0;
		if (dir_slot(dir, i, &de, 1))
			return -EIO;
		{
			struct timespec64 ts = current_time(dir);

			inode_set_mtime_to_ts(dir, ts);
			inode_set_ctime(dir, ts.tv_sec, ts.tv_nsec);
		}
		mark_inode_dirty(dir);
		return lfx_sync_inode(dir);
	}
	return -ENOENT;
}

int lfs_dir_empty(struct inode *dir)
{
	struct lfx_dirent_disk de;
	u64 i, n = dir_entries(dir);

	for (i = 0; i < n; i++) {
		if (dir_slot(dir, i, &de, 0))
			continue;
		if (le64_to_cpu(de.ino))
			return 0;
	}
	return 1;
}

int lfs_dir_count(struct inode *dir)
{
	struct lfx_dirent_disk de;
	u64 i, n = dir_entries(dir);
	int used = 0;

	for (i = 0; i < n; i++) {
		if (dir_slot(dir, i, &de, 0))
			continue;
		if (le64_to_cpu(de.ino))
			used++;
	}
	return used;
}

/* --------------------------------------------------------------- lookups */
static struct dentry *lfs_lookup(struct inode *dir, struct dentry *dentry,
				 unsigned int flags)
{
	struct inode *inode;
	u64 ino;
	int err;

	err = lfs_dir_lookup(dir, dentry->d_name.name, dentry->d_name.len, &ino);
	if (err == -ENOENT) {
		d_add(dentry, NULL);
		return NULL;
	}
	if (err)
		return ERR_PTR(err);

	inode = lfx_iget(dir->i_sb, ino);
	if (IS_ERR(inode))
		return ERR_CAST(inode);
	return d_splice_alias(inode, dentry);
}

static int lfs_iterate(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	u64 i, n = dir_entries(dir);

	if (ctx->pos >= n)
		return 0;
	for (i = ctx->pos; i < n; i++) {
		struct lfx_dirent_disk de;

		ctx->pos = i + 1;
		if (dir_slot(dir, i, &de, 0))
			return -EIO;
		if (!le64_to_cpu(de.ino))
			continue;
		if (!dir_emit(ctx, de.name, le16_to_cpu(de.namelen),
			      le64_to_cpu(de.ino), de.type))
			break;
	}
	return 0;
}

const struct file_operations lfs_dir_operations = {
	.iterate_shared	= lfs_iterate,
	.llseek		= generic_file_llseek,
	.fsync		= noop_fsync,
};

/* -------------------------------------------------------------- creation */
static int lfs_new_inode(struct inode *dir, umode_t mode, struct inode **out)
{
	struct super_block *sb = dir->i_sb;
	struct lfx_inode_info *info;
	struct inode *inode;
	u64 ino;
	int err;

	err = lfx_alloc_inode(sb, &ino);
	if (err)
		return err;

	inode = new_inode(sb);
	if (!inode)
		return -ENOMEM;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info) {
		iput(inode);
		return -ENOMEM;
	}
	inode->i_private = info;
	inode->i_ino = ino;
	inode_init_owner(&nop_mnt_idmap, inode, dir, mode);
	inode->i_size = 0;
	inode->i_blocks = 0;
	set_nlink(inode, 1);
	{
		struct timespec64 ts = current_time(inode);

		inode_set_atime_to_ts(inode, ts);
		inode_set_mtime_to_ts(inode, ts);
		inode_set_ctime(inode, ts.tv_sec, ts.tv_nsec);
	}

	info->di.mode = inode->i_mode;
	info->di.uid = from_kuid(&init_user_ns, inode->i_uid);
	info->di.gid = from_kgid(&init_user_ns, inode->i_gid);
	info->di.nlink = 1;
	info->di.mtime = inode_get_mtime(inode).tv_sec;
	info->di.size = 0;
	info->di.blocks = 0;

	lfx_init_inode_ops(inode);
	err = lfx_sync_inode(inode);
	if (err) {
		iput(inode);
		return err;
	}
	*out = inode;
	return 0;
}

static int lfs_create(const struct mnt_idmap *idmap, struct inode *dir,
		      struct dentry *dentry, umode_t mode)
{
	struct inode *inode;
	int err;

	err = lfs_new_inode(dir, mode, &inode);
	if (err)
		return err;

	err = lfs_dir_add(dir, dentry->d_name.name, dentry->d_name.len,
			  inode->i_ino, DT_REG);
	if (err) {
		clear_nlink(inode);
		unlock_new_inode(inode);
		iput(inode);
		return err;
	}
	unlock_new_inode(inode);
	d_instantiate(dentry, inode);
	return 0;
}

static struct dentry *lfs_mkdir(const struct mnt_idmap *idmap, struct inode *dir,
				 struct dentry *dentry, umode_t mode)
{
	struct inode *inode;
	int err;

	err = lfs_new_inode(dir, S_IFDIR | (mode & 07777), &inode);
	if (err)
		return ERR_PTR(err);

	set_nlink(inode, 2);
	inode->i_mode = S_IFDIR | (mode & 07777);
	lfx_init_inode_ops(inode);

	err = lfs_dir_add(dir, dentry->d_name.name, dentry->d_name.len,
			  inode->i_ino, DT_DIR);
	if (err) {
		clear_nlink(inode);
		unlock_new_inode(inode);
		iput(inode);
		return ERR_PTR(err);
	}
	inc_nlink(dir);
	lfx_sync_inode(dir);
	unlock_new_inode(inode);
	d_instantiate(dentry, inode);
	return NULL;
}

static int lfs_unlink(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	int err;

	err = lfs_dir_del(dir, dentry->d_name.name, dentry->d_name.len);
	if (err)
		return err;
	inode_dec_link_count(inode);
	lfx_sync_inode(inode);
	return 0;
}

static int lfs_rmdir(struct inode *dir, struct dentry *dentry)
{
	struct inode *inode = d_inode(dentry);
	int err;

	if (!lfs_dir_empty(inode))
		return -ENOTEMPTY;
	err = lfs_dir_del(dir, dentry->d_name.name, dentry->d_name.len);
	if (err)
		return err;
	drop_nlink(inode);
	drop_nlink(inode);
	lfx_sync_inode(inode);
	inode_dec_link_count(dir);
	lfx_sync_inode(dir);
	return 0;
}

static int lfs_rename(const struct mnt_idmap *idmap, struct inode *old_dir,
		      struct dentry *old_dentry, struct inode *new_dir,
		      struct dentry *new_dentry, unsigned int flags)
{
	struct inode *inode = d_inode(old_dentry);
	u64 ino;
	int err;

	if (flags & ~RENAME_NOREPLACE)
		return -EINVAL;
	err = lfs_dir_lookup(new_dir, new_dentry->d_name.name,
			     new_dentry->d_name.len, &ino);
	if (!err)
		return -EEXIST;

	err = lfs_dir_add(new_dir, new_dentry->d_name.name,
			  new_dentry->d_name.len, inode->i_ino,
			  S_ISDIR(inode->i_mode) ? DT_DIR : DT_REG);
	if (err)
		return err;
	err = lfs_dir_del(old_dir, old_dentry->d_name.name,
			  old_dentry->d_name.len);
	if (err)
		return err;
	return lfx_sync_inode(inode);
}

const struct inode_operations lfs_dir_inode_ops = {
	.lookup		= lfs_lookup,
	.create		= lfs_create,
	.unlink		= lfs_unlink,
	.mkdir		= lfs_mkdir,
	.rmdir		= lfs_rmdir,
	.rename		= lfs_rename,
	.setattr	= lfs_setattr,
	.getattr	= simple_getattr,
};

