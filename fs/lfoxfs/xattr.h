// SPDX-License-Identifier: GPL-2.0
/*
  File: fs/lfoxfs/xattr.h

  On-disk format of extended attributes for the lfoxfs filesystem.

  (C) 2001 Andreas Gruenbacher, <a.gruenbacher@computer.org>
*/

#include <linux/xattr.h>

/* Magic value in attribute blocks */
#define LFOXFS_XATTR_MAGIC		0xEA020000

/* Maximum number of references to one attribute block */
#define LFOXFS_XATTR_REFCOUNT_MAX		1024

/* Name indexes */
#define LFOXFS_XATTR_INDEX_USER			1
#define LFOXFS_XATTR_INDEX_POSIX_ACL_ACCESS	2
#define LFOXFS_XATTR_INDEX_POSIX_ACL_DEFAULT	3
#define LFOXFS_XATTR_INDEX_TRUSTED		4
#define	LFOXFS_XATTR_INDEX_LUSTRE			5
#define LFOXFS_XATTR_INDEX_SECURITY	        6
#define LFOXFS_XATTR_INDEX_SYSTEM			7
#define LFOXFS_XATTR_INDEX_RICHACL		8
#define LFOXFS_XATTR_INDEX_ENCRYPTION		9
#define LFOXFS_XATTR_INDEX_HURD			10 /* Reserved for Hurd */

struct lfoxfs_xattr_header {
	__le32	h_magic;	/* magic number for identification */
	__le32	h_refcount;	/* reference count */
	__le32	h_blocks;	/* number of disk blocks used */
	__le32	h_hash;		/* hash value of all attributes */
	__le32	h_checksum;	/* crc32c(uuid+blknum+xattrblock) */
	__u32	h_reserved[3];	/* zero right now */
};

struct lfoxfs_xattr_ibody_header {
	__le32	h_magic;	/* magic number for identification */
};

struct lfoxfs_xattr_entry {
	__u8	e_name_len;	/* length of name */
	__u8	e_name_index;	/* attribute name index */
	__le16	e_value_offs;	/* offset in disk block of value */
	__le32	e_value_inum;	/* inode in which the value is stored */
	__le32	e_value_size;	/* size of attribute value */
	__le32	e_hash;		/* hash value of name and value */
	char	e_name[];	/* attribute name */
};

#define LFOXFS_XATTR_PAD_BITS		2
#define LFOXFS_XATTR_PAD		(1<<LFOXFS_XATTR_PAD_BITS)
#define LFOXFS_XATTR_ROUND		(LFOXFS_XATTR_PAD-1)
#define LFOXFS_XATTR_LEN(name_len) \
	(((name_len) + LFOXFS_XATTR_ROUND + \
	sizeof(struct lfoxfs_xattr_entry)) & ~LFOXFS_XATTR_ROUND)
#define LFOXFS_XATTR_NEXT(entry) \
	((struct lfoxfs_xattr_entry *)( \
	 (char *)(entry) + LFOXFS_XATTR_LEN((entry)->e_name_len)))
#define LFOXFS_XATTR_SIZE(size) \
	(((size) + LFOXFS_XATTR_ROUND) & ~LFOXFS_XATTR_ROUND)

#define IHDR(inode, raw_inode) \
	((struct lfoxfs_xattr_ibody_header *) \
		((void *)raw_inode + \
		LFOXFS_GOOD_OLD_INODE_SIZE + \
		LFOXFS_I(inode)->i_extra_isize))
#define ITAIL(inode, raw_inode) \
	((void *)(raw_inode) + \
	 LFOXFS_SB((inode)->i_sb)->s_inode_size)
#define IFIRST(hdr) ((struct lfoxfs_xattr_entry *)((hdr)+1))

/*
 * XATTR_SIZE_MAX is currently 64k, but for the purposes of checking
 * for file system consistency errors, we use a somewhat bigger value.
 * This allows XATTR_SIZE_MAX to grow in the future, but by using this
 * instead of INT_MAX for certain consistency checks, we don't need to
 * worry about arithmetic overflows.  (Actually XATTR_SIZE_MAX is
 * defined in include/uapi/linux/limits.h, so changing it is going
 * not going to be trivial....)
 */
#define LFOXFS_XATTR_SIZE_MAX (1 << 24)

/*
 * The minimum size of EA value when you start storing it in an external inode
 * size of block - size of header - size of 1 entry - 4 null bytes
 */
#define LFOXFS_XATTR_MIN_LARGE_EA_SIZE(b)					\
	((b) - LFOXFS_XATTR_LEN(3) - sizeof(struct lfoxfs_xattr_header) - 4)

#define BHDR(bh) ((struct lfoxfs_xattr_header *)((bh)->b_data))
#define ENTRY(ptr) ((struct lfoxfs_xattr_entry *)(ptr))
#define BFIRST(bh) ENTRY(BHDR(bh)+1)
#define IS_LAST_ENTRY(entry) (*(__u32 *)(entry) == 0)

#define LFOXFS_ZERO_XATTR_VALUE ((void *)-1)

/*
 * If we want to add an xattr to the inode, we should make sure that
 * i_extra_isize is not 0 and that the inode size is not less than
 * LFOXFS_GOOD_OLD_INODE_SIZE + extra_isize + pad.
 *   LFOXFS_GOOD_OLD_INODE_SIZE   extra_isize header   entry   pad  data
 * |--------------------------|------------|------|---------|---|-------|
 */
#define LFOXFS_INODE_HAS_XATTR_SPACE(inode)				\
	((LFOXFS_I(inode)->i_extra_isize != 0) &&				\
	 (LFOXFS_GOOD_OLD_INODE_SIZE + LFOXFS_I(inode)->i_extra_isize +	\
	  sizeof(struct lfoxfs_xattr_ibody_header) + LFOXFS_XATTR_PAD <=	\
	  LFOXFS_INODE_SIZE((inode)->i_sb)))

struct lfoxfs_xattr_info {
	const char *name;
	const void *value;
	size_t value_len;
	int name_index;
	int in_inode;
};

struct lfoxfs_xattr_search {
	struct lfoxfs_xattr_entry *first;
	void *base;
	void *end;
	struct lfoxfs_xattr_entry *here;
	int not_found;
};

struct lfoxfs_xattr_ibody_find {
	struct lfoxfs_xattr_search s;
	struct lfoxfs_iloc iloc;
};

extern const struct xattr_handler lfoxfs_xattr_user_handler;
extern const struct xattr_handler lfoxfs_xattr_trusted_handler;
extern const struct xattr_handler lfoxfs_xattr_security_handler;
extern const struct xattr_handler lfoxfs_xattr_hurd_handler;

#define LFOXFS_XATTR_NAME_ENCRYPTION_CONTEXT "c"

/*
 * The LFOXFS_STATE_NO_EXPAND is overloaded and used for two purposes.
 * The first is to signal that there the inline xattrs and data are
 * taking up so much space that we might as well not keep trying to
 * expand it.  The second is that xattr_sem is taken for writing, so
 * we shouldn't try to recurse into the inode expansion.  For this
 * second case, we need to make sure that we take save and restore the
 * NO_EXPAND state flag appropriately.
 */
static inline void lfoxfs_write_lock_xattr(struct inode *inode, int *save)
{
	down_write(&LFOXFS_I(inode)->xattr_sem);
	*save = lfoxfs_test_inode_state(inode, LFOXFS_STATE_NO_EXPAND);
	lfoxfs_set_inode_state(inode, LFOXFS_STATE_NO_EXPAND);
}

static inline int lfoxfs_write_trylock_xattr(struct inode *inode, int *save)
{
	if (down_write_trylock(&LFOXFS_I(inode)->xattr_sem) == 0)
		return 0;
	*save = lfoxfs_test_inode_state(inode, LFOXFS_STATE_NO_EXPAND);
	lfoxfs_set_inode_state(inode, LFOXFS_STATE_NO_EXPAND);
	return 1;
}

static inline void lfoxfs_write_unlock_xattr(struct inode *inode, int *save)
{
	if (*save == 0)
		lfoxfs_clear_inode_state(inode, LFOXFS_STATE_NO_EXPAND);
	up_write(&LFOXFS_I(inode)->xattr_sem);
}

extern ssize_t lfoxfs_listxattr(struct dentry *, char *, size_t);

extern int lfoxfs_xattr_get(struct inode *, int, const char *, void *, size_t);
extern int lfoxfs_xattr_set(struct inode *, int, const char *, const void *, size_t, int);
extern int lfoxfs_xattr_set_handle(handle_t *, struct inode *, int, const char *, const void *, size_t, int);
extern int lfoxfs_xattr_set_credits(struct inode *inode, size_t value_len,
				  bool is_create, int *credits);
extern int __lfoxfs_xattr_set_credits(struct super_block *sb, struct inode *inode,
				struct buffer_head *block_bh, size_t value_len,
				bool is_create);

extern int lfoxfs_xattr_delete_inode(handle_t *handle, struct inode *inode,
				   int extra_credits);
extern void lfoxfs_init_ea_inode_work(struct lfoxfs_sb_info *sbi);
extern void lfoxfs_put_ea_inode(struct inode *inode);

extern int lfoxfs_expand_extra_isize_ea(struct inode *inode, int new_extra_isize,
			    struct lfoxfs_inode *raw_inode, handle_t *handle);
extern void lfoxfs_evict_ea_inode(struct inode *inode);

extern const struct xattr_handler * const lfoxfs_xattr_handlers[];

extern int lfoxfs_xattr_ibody_find(struct inode *inode, struct lfoxfs_xattr_info *i,
				 struct lfoxfs_xattr_ibody_find *is);
extern int lfoxfs_xattr_ibody_get(struct inode *inode, int name_index,
				const char *name,
				void *buffer, size_t buffer_size);
extern int lfoxfs_xattr_ibody_set(handle_t *handle, struct inode *inode,
				struct lfoxfs_xattr_info *i,
				struct lfoxfs_xattr_ibody_find *is);

extern struct mb_cache *lfoxfs_xattr_create_cache(void);
extern void lfoxfs_xattr_destroy_cache(struct mb_cache *);

extern int
__lfoxfs_xattr_check_inode(struct inode *inode, struct lfoxfs_xattr_ibody_header *header,
		    void *end, const char *function, unsigned int line);

#define xattr_check_inode(inode, header, end) \
	__lfoxfs_xattr_check_inode((inode), (header), (end), __func__, __LINE__)

#ifdef CONFIG_LFOXFS_FS_SECURITY
extern int lfoxfs_init_security(handle_t *handle, struct inode *inode,
			      struct inode *dir, const struct qstr *qstr);
#else
static inline int lfoxfs_init_security(handle_t *handle, struct inode *inode,
				     struct inode *dir, const struct qstr *qstr)
{
	return 0;
}
#endif

#ifdef CONFIG_LOCKDEP
extern void lfoxfs_xattr_inode_set_class(struct inode *ea_inode);
#else
static inline void lfoxfs_xattr_inode_set_class(struct inode *ea_inode) { }
#endif

extern int lfoxfs_get_inode_usage(struct inode *inode, qsize_t *usage);
extern struct buffer_head *lfoxfs_xattr_getblk(struct super_block *sb,
					     lfoxfs_fsblk_t block);
