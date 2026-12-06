/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifoxfs/super.c - mount, superblock, block allocator and inode table
 */
#include <linux/bitops.h>
#include <linux/fs_context.h>
#include <linux/lifox_math.h>
#include <linux/lifox_param.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/statfs.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "lifoxfs.h"

static const struct super_operations lfx_sops;

/* ------------------------------------------------------------- block I/O */
static void lfx_nonce(u8 nonce[12], u64 owner, u64 block)
{
	memset(nonce, 0, LIFOX_NONCE_SIZE);
	put_unaligned_le64(owner ^ block, nonce + 4);
}

int lfx_read_payload(struct super_block *sb, u64 block, u64 owner, void *dst)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct buffer_head *bh;

	bh = sb_bread(sb, block);
	if (!bh)
		return -EIO;

	if (sbi->sealed) {
		u8 nonce[LIFOX_NONCE_SIZE], aad[16], tag[LIFOX_TAG_SIZE];
		int err;

		lfx_nonce(nonce, owner, block);
		put_unaligned_le64(owner, aad);
		put_unaligned_le64(block, aad + 8);
		memcpy(tag, bh->b_data + LFX_PAYLOAD, LIFOX_TAG_SIZE);
		memcpy(dst, bh->b_data, LFX_PAYLOAD);
		err = lifox_aead_open(sbi->key, nonce, aad, sizeof(aad),
				      dst, LFX_PAYLOAD, tag);
		if (err) {
			brelse(bh);
			return -EBADE;
		}
	} else {
		memcpy(dst, bh->b_data, LFX_PAYLOAD);
	}
	brelse(bh);
	return 0;
}

int lfx_write_payload(struct super_block *sb, u64 block, u64 owner, const void *src)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct buffer_head *bh;
	u8 *buf;

	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	bh = sb_getblk(sb, block);
	if (!bh) {
		kfree(buf);
		return -EIO;
	}

	memcpy(buf, src, LFX_PAYLOAD);
	if (sbi->sealed) {
		u8 nonce[LIFOX_NONCE_SIZE], aad[16];

		lfx_nonce(nonce, owner, block);
		put_unaligned_le64(owner, aad);
		put_unaligned_le64(block, aad + 8);
		lifox_aead_seal(sbi->key, nonce, aad, sizeof(aad), buf,
				LFX_PAYLOAD, buf + LFX_PAYLOAD);
	} else {
		memset(buf + LFX_PAYLOAD, 0, LIFOX_TAG_SIZE);
	}

	memcpy(bh->b_data, buf, LFX_BSIZE);
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	sync_dirty_buffer(bh);
	brelse(bh);
	memzero_explicit(buf, LFX_BSIZE);
	kfree(buf);
	return 0;
}

/* ----------------------------------------------------------------- bitmap */
static int lfx_bitmap_set(struct super_block *sb, u64 block, int set)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	struct buffer_head *bh;
	u64 bblk = sbi->bitmap_start + block / LFX_BITMAP_BITS;
	u32 off = block % LFX_BITMAP_BITS;
	unsigned long *p;

	bh = sb_bread(sb, bblk);
	if (!bh)
		return -EIO;
	p = (unsigned long *)bh->b_data;
	if (set)
		set_bit(off, p);
	else
		clear_bit(off, p);
	mark_buffer_dirty(bh);
	sync_dirty_buffer(bh);
	brelse(bh);
	return 0;
}

int lfx_alloc_block(struct super_block *sb, u64 *out)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	u64 from = sbi->alloc_hint;
	u64 b, found = 0;

	mutex_lock(&sbi->lock);
	if (!sbi->free_blocks) {
		mutex_unlock(&sbi->lock);
		return -ENOSPC;
	}

	for (b = 0; b < sbi->total_blocks; b++) {
		u64 blk = (from + b) % sbi->total_blocks;
		u64 bblk = sbi->bitmap_start + blk / LFX_BITMAP_BITS;
		struct buffer_head *bh = sb_bread(sb, bblk);
		u32 off = blk % LFX_BITMAP_BITS;
		int bit;

		if (!bh)
			break;
		bit = find_next_zero_bit((unsigned long *)bh->b_data,
					 LFX_BITMAP_BITS, off);
		if (bit < LFX_BITMAP_BITS) {
			set_bit(bit, (unsigned long *)bh->b_data);
			mark_buffer_dirty(bh);
			sync_dirty_buffer(bh);
			brelse(bh);
			found = blk - off + bit;
			break;
		}
		brelse(bh);
	}
	if (!found) {
		mutex_unlock(&sbi->lock);
		return -ENOSPC;
	}
	sbi->free_blocks--;
	sbi->alloc_hint = (found + 1) % sbi->total_blocks;
	mutex_unlock(&sbi->lock);
	*out = found;
	return 0;
}

void lfx_free_block(struct super_block *sb, u64 block)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);

	if (!block || block >= sbi->total_blocks)
		return;
	mutex_lock(&sbi->lock);
	lfx_bitmap_set(sb, block, 0);
	sbi->free_blocks++;
	if (block < sbi->alloc_hint)
		sbi->alloc_hint = block;
	mutex_unlock(&sbi->lock);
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
	bh = sb_getblk(sb, block);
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

int lfx_alloc_inode(struct super_block *sb, u64 *out)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);
	u64 max = sbi->itab_blocks * (LFX_BSIZE / LFX_INODE_SIZE);
	u64 ino, i;
	int err = -ENOSPC;

	mutex_lock(&sbi->lock);
	if (!sbi->free_inodes)
		goto out;

	for (i = 1; i < max; i++) {
		ino = (sbi->root_ino + i) % max;
		if (!ino)
			continue;
		{
			struct lfx_dinode di;

			if (lfx_read_dinode(sb, ino, &di))
				continue;
			if (di.nlink == 0 && di.mode == 0) {
				sbi->free_inodes--;
				*out = ino;
				err = 0;
				break;
			}
		}
	}
out:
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
	di->blocks = inode->i_blocks;
	di->nlink = inode->i_nlink;
	di->mtime = inode_get_mtime(inode).tv_sec;
	return lfx_write_dinode(inode->i_sb, inode->i_ino, di);
}

static void lfx_free_range(struct super_block *sb, u64 start, u64 count)
{
	u64 i;

	for (i = 0; i < count; i++)
		lfx_free_block(sb, start + i);
}

/* drop every payload block of @inode and reset the extent chain */
int lfx_truncate(struct inode *inode, u64 newsize)
{
	struct lfx_sb_info *sbi = LFX_SB(inode->i_sb);
	struct lfx_inode_info *info = LFX_I(inode);
	struct lfx_dinode *di;
	u64 newlb = (newsize + LFX_PAYLOAD - 1) / LFX_PAYLOAD;
	u64 chain, freed = 0;
	u8 *buf;
	int i;

	if (!info)
		return -EINVAL;
	di = &info->di;

	mutex_lock(&sbi->lock);
	for (i = 0; i < LFX_EX_INLINE; i++) {
		struct lfx_extent_cpu *ex = &di->ex[i];

		if (!ex->count)
			continue;
		if (ex->logical >= newlb) {
			lfx_free_range(inode->i_sb, ex->start, ex->count);
			freed += ex->count;
			ex->start = 0;
			ex->count = 0;
		} else if (ex->logical + ex->count > newlb) {
			u64 keep = newlb - ex->logical;

			lfx_free_range(inode->i_sb, ex->start + keep, ex->count - keep);
			freed += ex->count - keep;
			ex->count = keep;
		}
	}

	chain = di->ex_chain;
	buf = kmalloc(LFX_BSIZE, GFP_KERNEL);
	if (!buf) {
		mutex_unlock(&sbi->lock);
		return -ENOMEM;
	}
	while (chain) {
		u64 next;
		int k;

		if (lfx_read_payload(inode->i_sb, chain, 0, buf))
			break;
		next = get_unaligned_le64(buf);
		for (k = 0; k < LFX_EX_PER_BLOCK; k++) {
			struct lfx_extent_cpu ex;
			const u8 *p = buf + 8 + k * 24;

			ex.logical = get_unaligned_le64(p);
			ex.start = get_unaligned_le64(p + 8);
			ex.count = get_unaligned_le64(p + 16);
			if (!ex.count)
				continue;
			if (ex.logical >= newlb) {
				lfx_free_range(inode->i_sb, ex.start, ex.count);
				freed += ex.count;
			} else if (ex.logical + ex.count > newlb) {
				u64 keep = newlb - ex.logical;

				lfx_free_range(inode->i_sb, ex.start + keep, ex.count - keep);
				freed += ex.count - keep;
			}
		}
		if (!newsize)
			lfx_free_block(inode->i_sb, chain);
		chain = next;
	}
	kfree(buf);
	if (!newsize)
		di->ex_chain = 0;

	inode->i_blocks -= min_t(u64, freed, inode->i_blocks);
	di->blocks = inode->i_blocks;
	inode->i_size = newsize;
	di->size = newsize;
	mutex_unlock(&sbi->lock);
	return 0;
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
	inode->i_private = info;
	inode->i_mode = info->di.mode;
	i_uid_write(inode, info->di.uid);
	i_gid_write(inode, info->di.gid);
	set_nlink(inode, info->di.nlink);
	inode->i_size = info->di.size;
	inode->i_blocks = info->di.blocks;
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
		lfx_truncate(inode, 0);
		lfx_sync_inode(inode);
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

	bh = sb_getblk(sb, 0);
	if (!bh)
		return -EIO;
	d = (struct lfx_super_disk *)bh->b_data;
	d->free_blocks = cpu_to_le64(sbi->free_blocks);
	d->free_inodes = cpu_to_le64(sbi->free_inodes);
	set_buffer_uptodate(bh);
	mark_buffer_dirty(bh);
	sync_dirty_buffer(bh);
	brelse(bh);
	return 0;
}

static void lfx_put_super(struct super_block *sb)
{
	struct lfx_sb_info *sbi = LFX_SB(sb);

	lfx_sync_fs(sb, 1);
	sb->s_fs_info = NULL;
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
	int err;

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
	if (le32_to_cpu(d->version) != LFX_VERSION ||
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
	memcpy(sbi->salt, d->salt, sizeof(sbi->salt));
	memcpy(verifier, d->verifier, sizeof(verifier));
	brelse(bh);

	sealed = !!(sbi->flags & LFX_SB_SEALED);

	if (sbi->bitmap_start + sbi->bitmap_blocks > sbi->total_blocks ||
	    sbi->itab_start + sbi->itab_blocks > sbi->total_blocks ||
	    sbi->itab_start < sbi->bitmap_start + sbi->bitmap_blocks ||
	    sbi->root_ino != LFX_ROOT_INO) {
		err = -EINVAL;
		goto out;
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
		if (memcmp(check, verifier, sizeof(verifier))) {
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
	if (!S_ISDIR(root->i_mode)) {
		iput(root);
		err = -EINVAL;
		goto out;
	}
	sb->s_root = d_make_root(root);
	if (!sb->s_root) {
		iput(root);
		err = -ENOMEM;
		goto out;
	}

	pr_info("lifoxfs: mounted %llu blocks, %llu free, %s\n",
		sbi->total_blocks, sbi->free_blocks, sealed ? "sealed" : "plain");
	return 0;

out:
	sb->s_fs_info = NULL;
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

