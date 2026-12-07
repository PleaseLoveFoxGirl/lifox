/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifoxfs.h - on-disk layout of the Lifox filesystem
 *
 * Design goals, borrowed from NTFS and exFAT:
 *   - one allocation bitmap for the whole volume (exFAT), so the free space
 *     of a very large device is found with a single scan;
 *   - extent based file mapping (NTFS): sparse files cost nothing, huge dense
 *     files need one extent per contiguous run;
 *   - a fixed inode table (NTFS MFT) instead of a directory tree of inodes, so
 *     inode numbers are stable and lookups never walk a tree;
 *   - directories are flat arrays of fixed size entries, which keeps the
 *     implementation small and makes every entry addressable in O(1).
 *
 * Every 4 KiB block carries 4080 bytes of payload and a 16 byte tag.  On a
 * sealed volume the tag authenticates the payload, so a flipped bit is
 * detected instead of being returned to the caller.
 */
#ifndef _LIFOXFS_H
#define _LIFOXFS_H

#include <linux/buffer_head.h>
#include <linux/fs.h>
#include <linux/mutex.h>
#include <linux/types.h>

#define LFX_MAGIC		"LFXFS1"
#define LFX_MAGIC_LEN		6
#define LFX_VERSION_V1		1
#define LFX_VERSION		2
#define LFX_BSIZE		4096
#define LFX_PAYLOAD_MAX		4080
#define LFX_SEALED_PAYLOAD	4040 /* 24-byte random nonce + 16-byte tag */
#define LFX_XNONCE		24
#define LFX_TAG			16
#define LFX_DIRENT_SIZE		408
#define LFX_INODE_SIZE		256
#define LFX_ROOT_INO		1
#define LFX_EX_INLINE		8
#define LFX_EX_PER_BLOCK_MAX	170
#define LFX_DIRENT_PER_BLOCK_MAX 10
#define LFX_KNOWN_FLAGS		LFX_SB_SEALED
#define LFX_BITMAP_BITS		(LFX_BSIZE * 8)
#define LFX_SECTORS_PER_BLOCK	(LFX_BSIZE / 512)

#define LFX_SB_SEALED		0x00000001U

struct lfx_extent {
	__le64 logical;		/* first logical payload block */
	__le64 start;		/* first physical block, 0 = hole */
	__le64 count;		/* number of payload blocks */
} __packed;

struct lfx_dinode_disk {
	__le16 mode;
	__le16 flags;
	__le32 uid;
	__le32 gid;
	__le64 size;
	__le64 blocks;
	__le64 mtime;
	__le32 nlink;
	__le32 ex_chain;	/* first extent block, 0 = none */
	struct lfx_extent ex[LFX_EX_INLINE];
	__le32 reserved[5];
} __packed;

struct lfx_dirent_disk {
	__le64 ino;		/* 0 marks a free slot */
	__le32 hash;
	__le16 namelen;
	__u8   type;
	__u8   pad;
	char   name[LFX_DIRENT_SIZE - 16];
} __packed;

struct lfx_super_disk {
	char   magic[LFX_MAGIC_LEN];
	__le16 reserved;
	__le32 version;
	__le32 block_size;
	__le64 total_blocks;
	__le64 bitmap_start;
	__le64 bitmap_blocks;
	__le64 itab_start;
	__le64 itab_blocks;
	__le32 inode_size;
	__le32 flags;
	__le64 free_blocks;
	__le64 free_inodes;
	__le64 root_ino;
	u8    salt[16];
	u8    verifier[16];
	u8    pad[LFX_BSIZE - 120];
} __packed;

/* ---------------------------------------------------------- in-core types */
struct lfx_extent_cpu {
	u64 logical;
	u64 start;
	u64 count;
};

struct lfx_dinode {
	u16 mode;
	u16 flags;
	u32 uid;
	u32 gid;
	u64 size;
	u64 blocks;
	u64 mtime;
	u32 nlink;
	u32 ex_chain;
	struct lfx_extent_cpu ex[LFX_EX_INLINE];
};

struct lfx_sb_info {
	struct super_block	*sb;
	u64			total_blocks;
	u64			bitmap_start;
	u64			bitmap_blocks;
	u64			itab_start;
	u64			itab_blocks;
	u64			free_blocks;
	u64			free_inodes;
	u64			root_ino;
	u32			flags;
	bool			sealed;
	u8			salt[16];
	u8			key[32];
	struct mutex		lock;		/* metadata mutations */
	u64			alloc_hint;
	u32			payload;
	u32			ex_per_block;
	u32			dirent_per_block;
};

struct lfx_inode_info {
	struct lfx_dinode	di;
};

static inline struct lfx_sb_info *LFX_SB(struct super_block *sb)
{
	return sb->s_fs_info;
}

static inline struct lfx_inode_info *LFX_I(struct inode *inode)
{
	return inode->i_private;
}

int lfs_setattr(const struct mnt_idmap *idmap, struct dentry *dentry,
		struct iattr *attr);

/* super.c */
void lfx_init_inode_ops(struct inode *inode);
int lfx_read_payload(struct super_block *sb, u64 block, u64 owner, void *dst);
int lfx_write_payload(struct super_block *sb, u64 block, u64 owner, const void *src);
int lfx_read_dinode(struct super_block *sb, u64 ino, struct lfx_dinode *out);
int lfx_write_dinode(struct super_block *sb, u64 ino, const struct lfx_dinode *in);
int lfx_alloc_block(struct super_block *sb, u64 *out);
int lfx_free_block(struct super_block *sb, u64 block);
int lfx_alloc_inode(struct super_block *sb, u16 mode, u64 *out);
int lfx_release_inode(struct super_block *sb, u64 ino);
struct inode *lfx_iget(struct super_block *sb, u64 ino);
int lfx_sync_inode(struct inode *inode);
int lfx_truncate(struct inode *inode, u64 newsize);

/* inode.c */
int lfs_extent_lookup(struct inode *inode, u64 lb, u64 *logical,
		      u64 *start, u64 *count);
int lfs_extent_append(struct inode *inode, u64 logical, u64 start, u64 count);
int lfs_map_block(struct inode *inode, u64 lb, u64 *phys, int alloc);
int lfs_get_block(struct inode *inode, u64 lb, void *buf);
int lfs_put_block(struct inode *inode, u64 lb, const void *buf);

/* dir.c */
int lfs_dir_lookup(struct inode *dir, const char *name, size_t len, u64 *ino);
int lfs_dir_add(struct inode *dir, const char *name, size_t len, u64 ino, u8 type);
int lfs_dir_del(struct inode *dir, const char *name, size_t len);
int lfs_dir_empty(struct inode *dir);
int lfs_dir_count(struct inode *dir);

extern const struct file_operations lfs_file_operations;
extern const struct file_operations lfs_dir_operations;
extern const struct inode_operations lfs_file_inode_ops;
extern const struct inode_operations lfs_dir_inode_ops;
extern const struct address_space_operations lfs_aops;

#endif /* _LIFOXFS_H */
