/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#ifndef FOXFS_INODE_H
#define FOXFS_INODE_H

#include <linux/hash.h>
#include <linux/refcount.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/compiler.h>
#include <linux/fscrypt.h>
#include <linux/lockdep.h>
#include <uapi/linux/foxfs_tree.h>
#include <trace/events/foxfs.h>
#include "ctree.h"
#include "block-rsv.h"
#include "extent_map.h"
#include "extent-io-tree.h"

struct posix_acl;
struct iov_iter;
struct writeback_control;
struct foxfs_root;
struct foxfs_fs_info;
struct foxfs_trans_handle;
struct foxfs_bio;
struct foxfs_file_extent;
struct foxfs_delayed_node;
struct foxfs_dir_index_prealloc;

/*
 * Since we search a directory based on f_pos (struct dir_context::pos) we have
 * to start at 2 since '.' and '..' have f_pos of 0 and 1 respectively, so
 * everybody else has to start at 2 (see foxfs_real_readdir() and dir_emit_dots()).
 */
#define FOXFS_DIR_START_INDEX 2

/*
 * ordered_data_close is set by truncate when a file that used
 * to have good data has been truncated to zero.  When it is set
 * the foxfs file release call will add this inode to the
 * ordered operations list so that we make sure to flush out any
 * new data the application may have written before commit.
 */
enum {
	FOXFS_INODE_FLUSH_ON_CLOSE,
	FOXFS_INODE_DUMMY,
	FOXFS_INODE_IN_DEFRAG,
	FOXFS_INODE_HAS_ASYNC_EXTENT,
	 /*
	  * Always set under the VFS' inode lock, otherwise it can cause races
	  * during fsync (we start as a fast fsync and then end up in a full
	  * fsync racing with ordered extent completion).
	  */
	FOXFS_INODE_NEEDS_FULL_SYNC,
	FOXFS_INODE_COPY_EVERYTHING,
	FOXFS_INODE_HAS_PROPS,
	FOXFS_INODE_SNAPSHOT_FLUSH,
	/*
	 * Set and used when logging an inode and it serves to signal that an
	 * inode does not have xattrs, so subsequent fsyncs can avoid searching
	 * for xattrs to log. This bit must be cleared whenever a xattr is added
	 * to an inode.
	 */
	FOXFS_INODE_NO_XATTRS,
	/*
	 * Set when we are in a context where we need to start a transaction and
	 * have dirty pages with the respective file range locked. This is to
	 * ensure that when reserving space for the transaction, if we are low
	 * on available space and need to flush delalloc, we will not flush
	 * delalloc for this inode, because that could result in a deadlock (on
	 * the file range, inode's io_tree).
	 */
	FOXFS_INODE_NO_DELALLOC_FLUSH,
	/*
	 * Set when we are working on enabling verity for a file. Computing and
	 * writing the whole Merkle tree can take a while so we want to prevent
	 * races where two separate tasks attempt to simultaneously start verity
	 * on the same file.
	 */
	FOXFS_INODE_VERITY_IN_PROGRESS,
	/* Set when this inode is a free space inode. */
	FOXFS_INODE_FREE_SPACE_INODE,
	/* Set when there are no capabilities in XATTs for the inode. */
	FOXFS_INODE_NO_CAP_XATTR,
	/*
	 * Set if an error happened when doing a COW write before submitting a
	 * bio or during writeback. Used for both buffered writes and direct IO
	 * writes. This is to signal a fast fsync that it has to wait for
	 * ordered extents to complete and therefore not log extent maps that
	 * point to unwritten extents (when an ordered extent completes and it
	 * has the FOXFS_ORDERED_IOERR flag set, it drops extent maps in its
	 * range).
	 */
	FOXFS_INODE_COW_WRITE_ERROR,
	/*
	 * Set by reflink while it holds the source's VFS inode lock shared.
	 * Direct IO writes also take that lock shared; one that finds this bit
	 * set after acquiring it must retry with the exclusive lock.
	 */
	FOXFS_INODE_REFLINK_SRC,
	/*
	 * Indicate this is a directory that points to a subvolume for which
	 * there is no root reference item. That's a case like the following:
	 *
	 *   $ foxfs subvolume create /mnt/parent
	 *   $ foxfs subvolume create /mnt/parent/child
	 *   $ foxfs subvolume snapshot /mnt/parent /mnt/snap
	 *
	 * If subvolume "parent" is root 256, subvolume "child" is root 257 and
	 * snapshot "snap" is root 258, then there's no root reference item (key
	 * FOXFS_ROOT_REF_KEY in the root tree) for the subvolume "child"
	 * associated to root 258 (the snapshot) - there's only for the root
	 * of the "parent" subvolume (root 256). In the chunk root we have a
	 * (256 FOXFS_ROOT_REF_KEY 257) key but we don't have a
	 * (258 FOXFS_ROOT_REF_KEY 257) key - the sames goes for backrefs, we
	 * have a (257 FOXFS_ROOT_BACKREF_KEY 256) but we don't have a
	 * (257 FOXFS_ROOT_BACKREF_KEY 258) key.
	 *
	 * So when opening the "child" dentry from the snapshot's directory,
	 * we don't find a root ref item and we create a stub inode. This is
	 * done at new_simple_dir(), called from foxfs_lookup_dentry().
	 */
	FOXFS_INODE_ROOT_STUB,
};

/* in memory foxfs inode */
struct foxfs_inode {
	/* which subvolume this inode belongs to */
	struct foxfs_root *root;

	/* Cached value of inode property 'compression'. */
	u8 prop_compress;

	/*
	 * Force compression on the file using the defrag ioctl, could be
	 * different from prop_compress and takes precedence if set.
	 */
	u8 defrag_compress;
	s8 defrag_compress_level;

	/*
	 * Lock for counters and all fields used to determine if the inode is in
	 * the log or not (last_trans, last_sub_trans, last_log_commit,
	 * logged_trans), to access/update delalloc_bytes, new_delalloc_bytes,
	 * defrag_bytes, disk_i_size, outstanding_extents, csum_bytes and to
	 * update the VFS' inode number of bytes used.
	 * Also protects setting struct file::private_data.
	 */
	spinlock_t lock;

	/* the extent_tree has caches of all the extent mappings to disk */
	struct extent_map_tree extent_tree;

	/* the io_tree does range state (DIRTY, LOCKED etc) */
	struct extent_io_tree io_tree;

	/*
	 * Keep track of where the inode has extent items mapped in order to
	 * make sure the i_size adjustments are accurate. Not required when the
	 * filesystem is NO_HOLES, the status can't be set while mounted as
	 * it's a mkfs-time feature.
	 */
	struct extent_io_tree *file_extent_tree;

	/* held while logging the inode in tree-log.c */
	struct mutex log_mutex;

	/*
	 * Counters to keep track of the number of extent item's we may use due
	 * to delalloc and such.  outstanding_extents is the number of extent
	 * items we think we'll end up using, and reserved_extents is the number
	 * of extent items we've reserved metadata for. Protected by 'lock'.
	 */
	unsigned outstanding_extents;

	/* used to order data wrt metadata */
	spinlock_t ordered_tree_lock;
	struct rb_root ordered_tree;
	struct rb_node *ordered_tree_last;

	/* list of all the delalloc inodes in the FS.  There are times we need
	 * to write all the delalloc pages to disk, and this list is used
	 * to walk them all.
	 */
	struct list_head delalloc_inodes;

	unsigned long runtime_flags;

	/* full 64 bit generation number, struct vfs_inode doesn't have a big
	 * enough field for this.
	 */
	u64 generation;

	/*
	 * ID of the transaction handle that last modified this inode.
	 * Protected by 'lock'.
	 */
	u64 last_trans;

	/*
	 * ID of the transaction that last logged this inode.
	 * Protected by 'lock'.
	 */
	u64 logged_trans;

	/*
	 * Log transaction ID when this inode was last modified.
	 * Protected by 'lock'.
	 */
	int last_sub_trans;

	/* A local copy of root's last_log_commit. Protected by 'lock'. */
	int last_log_commit;

	union {
		/*
		 * Total number of bytes pending delalloc, used by stat to
		 * calculate the real block usage of the file. This is used
		 * only for files. Protected by 'lock'.
		 */
		u64 delalloc_bytes;
		/*
		 * The lowest possible index of the next dir index key which
		 * points to an inode that needs to be logged.
		 * This is used only for directories.
		 * Use the helpers foxfs_get_first_dir_index_to_log() and
		 * foxfs_set_first_dir_index_to_log() to access this field.
		 */
		u64 first_dir_index_to_log;
	};

	union {
		/*
		 * Total number of bytes pending delalloc that fall within a file
		 * range that is either a hole or beyond EOF (and no prealloc extent
		 * exists in the range). This is always <= delalloc_bytes and this
		 * is used only for files. Protected by 'lock'.
		 */
		u64 new_delalloc_bytes;
		/*
		 * The offset of the last dir index key that was logged.
		 * This is used only for directories. Protected by 'log_mutex'.
		 */
		u64 last_dir_index_offset;
	};

	union {
		/*
		 * Total number of bytes pending defrag, used by stat to check whether
		 * it needs COW. Protected by 'lock'.
		 * Used by inodes other than the data relocation inode.
		 */
		u64 defrag_bytes;

		/*
		 * Logical address of the block group being relocated.
		 * Used only by the data relocation inode.
		 */
		u64 reloc_block_group_start;
	};

	/*
	 * The size of the file stored in the metadata on disk.  data=ordered
	 * means the in-memory i_size might be larger than the size on disk
	 * because not all the blocks are written yet. Protected by 'lock'.
	 */
	u64 disk_i_size;

	union {
		/*
		 * If this is a directory then index_cnt is the counter for the
		 * index number for new files that are created. For an empty
		 * directory, this must be initialized to FOXFS_DIR_START_INDEX.
		 */
		u64 index_cnt;

		/*
		 * If this is not a directory, this is the number of bytes
		 * outstanding that are going to need csums. This is used in
		 * ENOSPC accounting. Protected by 'lock'.
		 */
		u64 csum_bytes;
	};

	/* Cache the directory index number to speed the dir/file remove */
	u64 dir_index;

	/* the fsync log has some corner cases that mean we have to check
	 * directories to see if any unlinks have been done before
	 * the directory was logged.  See tree-log.c for all the
	 * details
	 */
	u64 last_unlink_trans;

	union {
		/*
		 * The id/generation of the last transaction where this inode
		 * was either the source or the destination of a clone/dedupe
		 * operation. Used when logging an inode to know if there are
		 * shared extents that need special care when logging checksum
		 * items, to avoid duplicate checksum items in a log (which can
		 * lead to a corruption where we end up with missing checksum
		 * ranges after log replay). Protected by the VFS inode lock.
		 * Used for regular files only.
		 */
		u64 last_reflink_trans;

		/*
		 * In case this a root stub inode (FOXFS_INODE_ROOT_STUB flag set),
		 * the ID of that root.
		 */
		u64 ref_root_id;
	};

	/* Backwards incompatible flags, lower half of inode_item::flags  */
	u32 flags;
	/* Read-only compatibility flags, upper half of inode_item::flags */
	u32 ro_flags;

	struct foxfs_block_rsv block_rsv;

	struct foxfs_delayed_node *delayed_node;

	/* File creation time. */
	u64 i_otime_sec;
	u32 i_otime_nsec;

	/* Hook into fs_info->delayed_iputs */
	struct list_head delayed_iput;

	struct rw_semaphore i_mmap_lock;

	struct inode vfs_inode;
};

static inline u64 foxfs_get_first_dir_index_to_log(const struct foxfs_inode *inode)
{
	return READ_ONCE(inode->first_dir_index_to_log);
}

static inline void foxfs_set_first_dir_index_to_log(struct foxfs_inode *inode,
						    u64 index)
{
	WRITE_ONCE(inode->first_dir_index_to_log, index);
}

/* Type checked and const-preserving VFS inode -> foxfs inode. */
#define FOXFS_I(_inode)								\
	_Generic(_inode,							\
		 struct inode *: container_of(_inode, struct foxfs_inode, vfs_inode),	\
		 const struct inode *: (const struct foxfs_inode *)container_of(	\
					_inode, const struct foxfs_inode, vfs_inode))

static inline unsigned long foxfs_inode_hash(u64 objectid,
					     const struct foxfs_root *root)
{
	u64 h = objectid ^ (root->root_key.objectid * GOLDEN_RATIO_PRIME);

#if BITS_PER_LONG == 32
	h = (h >> 32) ^ (h & 0xffffffff);
#endif

	return (unsigned long)h;
}

static inline u64 foxfs_ino(const struct foxfs_inode *inode)
{
	return inode->vfs_inode.i_ino;
}

static inline void foxfs_get_inode_key(const struct foxfs_inode *inode,
				       struct foxfs_key *key)
{
	key->objectid = foxfs_ino(inode);
	key->type = FOXFS_INODE_ITEM_KEY;
	key->offset = 0;
}

static inline void foxfs_set_inode_number(struct foxfs_inode *inode, u64 ino)
{
	inode->vfs_inode.i_ino = ino;
}

static inline void foxfs_i_size_write(struct foxfs_inode *inode, u64 size)
{
	i_size_write(&inode->vfs_inode, size);
	inode->disk_i_size = size;
}

static inline bool foxfs_is_free_space_inode(const struct foxfs_inode *inode)
{
	return test_bit(FOXFS_INODE_FREE_SPACE_INODE, &inode->runtime_flags);
}

static inline bool is_data_inode(const struct foxfs_inode *inode)
{
	return foxfs_ino(inode) != FOXFS_BTREE_INODE_OBJECTID;
}

static inline void foxfs_mod_outstanding_extents(struct foxfs_inode *inode,
						 int mod)
{
	lockdep_assert_held(&inode->lock);
	inode->outstanding_extents += mod;
	trace_foxfs_inode_mod_outstanding_extents(inode->root, foxfs_ino(inode),
						  mod, inode->outstanding_extents);
}

/*
 * Called every time after doing a buffered, direct IO or memory mapped write.
 *
 * This is to ensure that if we write to a file that was previously fsynced in
 * the current transaction, then try to fsync it again in the same transaction,
 * we will know that there were changes in the file and that it needs to be
 * logged.
 */
static inline void foxfs_set_inode_last_sub_trans(struct foxfs_inode *inode)
{
	spin_lock(&inode->lock);
	inode->last_sub_trans = inode->root->log_transid;
	spin_unlock(&inode->lock);
}

/*
 * Should be called while holding the inode's VFS lock in exclusive mode, or
 * while holding the inode's mmap lock (struct foxfs_inode::i_mmap_lock) in
 * either shared or exclusive mode, or in a context where no one else can access
 * the inode concurrently (during inode creation or when loading an inode from
 * disk).
 */
static inline void foxfs_set_inode_full_sync(struct foxfs_inode *inode)
{
	set_bit(FOXFS_INODE_NEEDS_FULL_SYNC, &inode->runtime_flags);
	/*
	 * The inode may have been part of a reflink operation in the last
	 * transaction that modified it, and then a fsync has reset the
	 * last_reflink_trans to avoid subsequent fsyncs in the same
	 * transaction to do unnecessary work. So update last_reflink_trans
	 * to the last_trans value (we have to be pessimistic and assume a
	 * reflink happened).
	 *
	 * The ->last_trans is protected by the inode's spinlock and we can
	 * have a concurrent ordered extent completion update it. Also set
	 * last_reflink_trans to ->last_trans only if the former is less than
	 * the later, because we can be called in a context where
	 * last_reflink_trans was set to the current transaction generation
	 * while ->last_trans was not yet updated in the current transaction,
	 * and therefore has a lower value.
	 */
	spin_lock(&inode->lock);
	if (inode->last_reflink_trans < inode->last_trans)
		inode->last_reflink_trans = inode->last_trans;
	spin_unlock(&inode->lock);
}

static inline bool foxfs_inode_in_log(struct foxfs_inode *inode, u64 generation)
{
	bool ret = false;

	spin_lock(&inode->lock);
	if (inode->logged_trans == generation &&
	    inode->last_sub_trans <= inode->last_log_commit &&
	    inode->last_sub_trans <= foxfs_get_root_last_log_commit(inode->root))
		ret = true;
	spin_unlock(&inode->lock);
	return ret;
}

/*
 * Check if the inode has flags compatible with compression
 */
static inline bool foxfs_inode_can_compress(const struct foxfs_inode *inode)
{
	if (inode->flags & FOXFS_INODE_NODATACOW ||
	    inode->flags & FOXFS_INODE_NODATASUM)
		return false;
	if (foxfs_is_data_reloc_root(inode->root))
		return false;
	return true;
}

static inline void foxfs_assert_inode_locked(struct foxfs_inode *inode)
{
	/* Immediately trigger a crash if the inode is not locked. */
	ASSERT(inode_is_locked(&inode->vfs_inode));
	/* Trigger a splat in dmesg if this task is not holding the lock. */
	lockdep_assert_held(&inode->vfs_inode.i_rwsem);
}

static inline void foxfs_update_inode_mapping_flags(struct foxfs_inode *inode)
{
	if (inode->flags & FOXFS_INODE_NODATASUM)
		mapping_clear_stable_writes(inode->vfs_inode.i_mapping);
	else
		mapping_set_stable_writes(inode->vfs_inode.i_mapping);
}

static inline void foxfs_set_inode_mapping_order(struct foxfs_inode *inode)
{
	/* Metadata inode should not reach here. */
	ASSERT(is_data_inode(inode));

	mapping_set_folio_order_range(inode->vfs_inode.i_mapping,
				      inode->root->fs_info->block_min_order,
				      inode->root->fs_info->block_max_order);
}

bool foxfs_bio_data_csum_ok(struct foxfs_bio *bbio, const struct bvec_iter *orig_iter,
			    struct foxfs_device *dev);
void foxfs_csum_one_bio_block(struct foxfs_fs_info *fs_info, struct bio *bio,
			      const struct bvec_iter *orig_iter, u8 *csum);
noinline int can_nocow_extent(struct foxfs_inode *inode, u64 offset, u64 *len,
			      struct foxfs_file_extent *file_extent,
			      bool nowait);

void foxfs_del_delalloc_inode(struct foxfs_inode *inode);
struct inode *foxfs_lookup_dentry(struct inode *dir, struct dentry *dentry);
int foxfs_set_inode_index(struct foxfs_inode *dir, u64 *index);
int foxfs_unlink_inode(struct foxfs_trans_handle *trans,
		       struct foxfs_inode *dir, struct foxfs_inode *inode,
		       const struct fscrypt_str *name);
int foxfs_add_link(struct foxfs_trans_handle *trans,
		   struct foxfs_inode *parent_inode, struct foxfs_inode *inode,
		   const struct fscrypt_str *name, bool add_backref, u64 index,
		   struct foxfs_dir_index_prealloc *prealloc);
int foxfs_delete_subvolume(struct foxfs_inode *dir, struct dentry *dentry);
int foxfs_truncate_block(struct foxfs_inode *inode, u64 offset, u64 start, u64 end);

int foxfs_start_delalloc_snapshot(struct foxfs_root *root, bool in_reclaim_context);
int foxfs_start_delalloc_roots(struct foxfs_fs_info *fs_info, long nr,
			       bool in_reclaim_context);
int foxfs_set_extent_delalloc(struct foxfs_inode *inode, u64 start, u64 end,
			      unsigned int extra_bits,
			      struct extent_state **cached_state);
int foxfs_reset_extent_delalloc(struct foxfs_inode *inode, u64 start, u64 end,
				unsigned int extra_bits, struct extent_state **cached_state);

struct foxfs_new_inode_args {
	/* Input */
	struct inode *dir;
	struct dentry *dentry;
	struct inode *inode;
	bool orphan;
	bool subvol;

	/* Output from foxfs_new_inode_prepare(), input to foxfs_create_new_inode(). */
	struct posix_acl *default_acl;
	struct posix_acl *acl;
	struct fscrypt_name fname;
};

int foxfs_new_inode_prepare(struct foxfs_new_inode_args *args,
			    unsigned int *trans_num_items);
int foxfs_create_new_inode(struct foxfs_trans_handle *trans,
			   struct foxfs_new_inode_args *args);
void foxfs_new_inode_args_destroy(struct foxfs_new_inode_args *args);
struct inode *foxfs_new_subvol_inode(const struct mnt_idmap *idmap,
				     struct inode *dir);
 void foxfs_set_delalloc_extent(struct foxfs_inode *inode, struct extent_state *state,
			        u32 bits);
void foxfs_clear_delalloc_extent(struct foxfs_inode *inode,
				 struct extent_state *state, u32 bits);
void foxfs_merge_delalloc_extent(struct foxfs_inode *inode, struct extent_state *new,
				 struct extent_state *other);
void foxfs_split_delalloc_extent(struct foxfs_inode *inode,
				 struct extent_state *orig, u64 split);
void foxfs_evict_inode(struct inode *inode);
struct inode *foxfs_alloc_inode(struct super_block *sb);
void foxfs_destroy_inode(struct inode *inode);
void foxfs_free_inode(struct inode *inode);
int foxfs_drop_inode(struct inode *inode);
int __init foxfs_init_cachep(void);
void __cold foxfs_destroy_cachep(void);
struct foxfs_inode *foxfs_iget_path(u64 ino, struct foxfs_root *root,
				    struct foxfs_path *path);
struct foxfs_inode *foxfs_iget(u64 ino, struct foxfs_root *root);
struct extent_map *foxfs_get_extent(struct foxfs_inode *inode,
				    struct folio *folio, u64 start, u64 len);
int foxfs_update_inode(struct foxfs_trans_handle *trans,
		       struct foxfs_inode *inode);
int foxfs_update_inode_fallback(struct foxfs_trans_handle *trans,
				struct foxfs_inode *inode);
int foxfs_orphan_add(struct foxfs_trans_handle *trans, struct foxfs_inode *inode);
int foxfs_orphan_cleanup(struct foxfs_root *root);
int foxfs_cont_expand(struct foxfs_inode *inode, loff_t oldsize, loff_t size);
void foxfs_add_delayed_iput(struct foxfs_inode *inode);
void foxfs_run_delayed_iputs(struct foxfs_fs_info *fs_info);
int foxfs_wait_on_delayed_iputs(struct foxfs_fs_info *fs_info);
int foxfs_prealloc_file_range(struct inode *inode, int mode,
			      u64 start, u64 num_bytes, u64 min_size,
			      loff_t actual_len, u64 *alloc_hint);
int foxfs_run_delalloc_range(struct foxfs_inode *inode, struct folio *locked_folio,
			     u64 start, u64 end, struct writeback_control *wbc);
void foxfs_queue_writepage_fixup(struct foxfs_inode *inode, struct folio *folio);
int foxfs_encoded_io_compression_from_extent(struct foxfs_fs_info *fs_info,
					     int compress_type);
int foxfs_encoded_read_regular_fill_pages(struct foxfs_inode *inode,
					  u64 disk_bytenr, u64 disk_io_size,
					  struct page **pages, void *uring_ctx);
ssize_t foxfs_encoded_read(struct kiocb *iocb, struct iov_iter *iter,
			   struct foxfs_ioctl_encoded_io_args *encoded,
			   struct extent_state **cached_state,
			   u64 *disk_bytenr, u64 *disk_io_size);
ssize_t foxfs_encoded_read_regular(struct kiocb *iocb, struct iov_iter *iter,
				   u64 start, u64 lockend,
				   struct extent_state **cached_state,
				   u64 disk_bytenr, u64 disk_io_size,
				   size_t count, bool compressed, bool *unlocked);
ssize_t foxfs_do_encoded_write(struct kiocb *iocb, struct iov_iter *from,
			       const struct foxfs_ioctl_encoded_io_args *encoded);

struct foxfs_inode *foxfs_find_first_inode(struct foxfs_root *root, u64 min_ino);

extern const struct dentry_operations foxfs_dentry_operations;

/* Inode locking type flags, by default the exclusive lock is taken. */
enum foxfs_ilock_type {
	ENUM_BIT(FOXFS_ILOCK_SHARED),
	ENUM_BIT(FOXFS_ILOCK_TRY),
	ENUM_BIT(FOXFS_ILOCK_MMAP),
};

int foxfs_inode_lock(struct foxfs_inode *inode, unsigned int ilock_flags);
void foxfs_inode_unlock(struct foxfs_inode *inode, unsigned int ilock_flags);
void foxfs_update_inode_bytes(struct foxfs_inode *inode, const u64 add_bytes,
			      const u64 del_bytes);
void foxfs_assert_inode_range_clean(struct foxfs_inode *inode, u64 start, u64 end);
u64 foxfs_get_extent_allocation_hint(struct foxfs_inode *inode, u64 start,
				     u64 num_bytes);
struct extent_map *foxfs_create_io_em(struct foxfs_inode *inode, u64 start,
				      const struct foxfs_file_extent *file_extent,
				      int type);

#endif
