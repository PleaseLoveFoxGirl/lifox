/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#ifndef FOXFS_ORDERED_DATA_H
#define FOXFS_ORDERED_DATA_H

#include <linux/types.h>
#include <linux/list.h>
#include <linux/refcount.h>
#include <linux/completion.h>
#include <linux/rbtree.h>
#include <linux/wait.h>
#include "async-thread.h"

struct inode;
struct page;
struct extent_state;
struct foxfs_block_group;
struct foxfs_inode;
struct foxfs_root;
struct foxfs_fs_info;

struct foxfs_ordered_sum {
	/*
	 * Logical start address and length for of the blocks covered by
	 * the sums array.
	 */
	u64 logical;
	u32 len;

	struct list_head list;
	/* last field is a variable length array of csums */
	u8 sums[];
};

/*
 * Bits for foxfs_ordered_extent::flags.
 *
 * FOXFS_ORDERED_IO_DONE is set when all of the blocks are written.
 * It is used to make sure metadata is inserted into the tree only once
 * per extent.
 *
 * FOXFS_ORDERED_COMPLETE is set when the extent is removed from the
 * rbtree, just before waking any waiters.  It is used to indicate the
 * IO is done and any metadata is inserted into the tree.
 */
enum {
	/* Extra status bits for ordered extents */

	/* Set when all the pages are written. */
	FOXFS_ORDERED_IO_DONE,
	/* Set when removed from the tree. */
	FOXFS_ORDERED_COMPLETE,
	/* We had an io error when writing this out. */
	FOXFS_ORDERED_IOERR,
	/* Set when we have to truncate an extent. */
	FOXFS_ORDERED_TRUNCATED,
	/* Used during fsync to track already logged extents. */
	FOXFS_ORDERED_LOGGED,
	/* We have already logged all the csums of the ordered extent. */
	FOXFS_ORDERED_LOGGED_CSUM,
	/* We wait for this extent to complete in the current transaction. */
	FOXFS_ORDERED_PENDING,

	/*
	 * Different types for ordered extents, one and only one of these types
	 * need to be set when creating ordered extent.
	 *
	 * REGULAR:	For regular non-compressed COW write
	 * NOCOW:	For NOCOW write into existing non-hole extent
	 * PREALLOC:	For NOCOW write into preallocated extent
	 * COMPRESSED:	For compressed COW write
	 */
	FOXFS_ORDERED_REGULAR,
	FOXFS_ORDERED_NOCOW,
	FOXFS_ORDERED_PREALLOC,
	FOXFS_ORDERED_COMPRESSED,

	/* Extra bit for encoded write, must be set with COMPRESSED. */
	FOXFS_ORDERED_ENCODED,

	/*
	 * Extra bit for direct io, can only be set for
	 * REGULAR/NOCOW/PREALLOC. Must not be set for COMPRESSED nor ENCODED.
	 */
	FOXFS_ORDERED_DIRECT,

	FOXFS_ORDERED_NR_FLAGS,
};
static_assert(FOXFS_ORDERED_NR_FLAGS <= BITS_PER_LONG);

/* One and only one flag can be set. */
#define FOXFS_ORDERED_EXCLUSIVE_FLAGS ((1UL << FOXFS_ORDERED_REGULAR) |		\
				       (1UL << FOXFS_ORDERED_NOCOW) |		\
				       (1UL << FOXFS_ORDERED_PREALLOC) |	\
				       (1UL << FOXFS_ORDERED_COMPRESSED))

/* FOXFS_ORDERED_* flags that specify the type of the extent. */
#define FOXFS_ORDERED_TYPE_FLAGS (FOXFS_ORDERED_EXCLUSIVE_FLAGS |	\
				  (1UL << FOXFS_ORDERED_DIRECT) |	\
				  (1UL << FOXFS_ORDERED_ENCODED))

struct foxfs_ordered_extent {
	/* logical offset in the file */
	u64 file_offset;

	/*
	 * These fields directly correspond to the same fields in
	 * foxfs_file_extent_item.
	 */
	u64 num_bytes;
	u64 ram_bytes;
	u64 disk_bytenr;
	u64 disk_num_bytes;
	u64 offset;

	/* number of bytes that still need writing */
	u64 bytes_left;

	/*
	 * If we get truncated we need to adjust the file extent we enter for
	 * this ordered extent so that we do not expose stale data.
	 */
	u64 truncated_len;

	/* flags (described above) */
	unsigned long flags;

	/* compression algorithm */
	int compress_type;

	/* Qgroup reserved space */
	int qgroup_rsv;

	/* reference count */
	refcount_t refs;

	/* the inode we belong to */
	struct foxfs_inode *inode;

	/* list of checksums for insertion when the extent io is done */
	struct list_head csum_list;

	/* used for fast fsyncs */
	struct list_head log_list;

	/* used to wait for the FOXFS_ORDERED_COMPLETE bit */
	wait_queue_head_t wait;

	/* our friendly rbtree entry */
	struct rb_node rb_node;

	/* a per root list of all the pending ordered extents */
	struct list_head root_extent_list;

	struct foxfs_work work;

	struct completion completion;
	struct foxfs_work flush_work;
	struct list_head work_list;

	struct list_head bioc_list;
};

int foxfs_finish_one_ordered(struct foxfs_ordered_extent *ordered_extent);
int foxfs_finish_ordered_io(struct foxfs_ordered_extent *ordered_extent);

void foxfs_put_ordered_extent(struct foxfs_ordered_extent *entry);
void foxfs_remove_ordered_extent(struct foxfs_ordered_extent *entry);
void foxfs_finish_ordered_extent(struct foxfs_ordered_extent *ordered,
				 u64 file_offset, u64 len, bool uptodate);
void foxfs_mark_ordered_io_finished(struct foxfs_inode *inode,
				    u64 file_offset, u64 num_bytes, bool uptodate);
bool foxfs_dec_test_ordered_pending(struct foxfs_inode *inode,
				    struct foxfs_ordered_extent **cached,
				    u64 file_offset, u64 io_size);

/*
 * This represents details about the target file extent item of a write operation.
 */
struct foxfs_file_extent {
	u64 disk_bytenr;
	u64 disk_num_bytes;
	u64 num_bytes;
	u64 ram_bytes;
	u64 offset;
	u8 compression;
};

struct foxfs_ordered_extent *foxfs_alloc_ordered_extent(
			struct foxfs_inode *inode, u64 file_offset,
			const struct foxfs_file_extent *file_extent, unsigned long flags);
void foxfs_add_ordered_sum(struct foxfs_ordered_extent *entry,
			   struct foxfs_ordered_sum *sum);
struct foxfs_ordered_extent *foxfs_lookup_ordered_extent(struct foxfs_inode *inode,
							 u64 file_offset);
void foxfs_start_ordered_extent_nowriteback(struct foxfs_ordered_extent *entry,
				u64 nowriteback_start, u32 nowriteback_len);
static inline void foxfs_start_ordered_extent(struct foxfs_ordered_extent *entry)
{
	return foxfs_start_ordered_extent_nowriteback(entry, 0, 0);
}

int foxfs_wait_ordered_range(struct foxfs_inode *inode, u64 start, u64 len);
struct foxfs_ordered_extent *
foxfs_lookup_first_ordered_extent(struct foxfs_inode *inode, u64 file_offset);
struct foxfs_ordered_extent *foxfs_lookup_first_ordered_range(
			struct foxfs_inode *inode, u64 file_offset, u64 len);
struct foxfs_ordered_extent *foxfs_lookup_ordered_range(
		struct foxfs_inode *inode,
		u64 file_offset,
		u64 len);
void foxfs_get_ordered_extents_for_logging(struct foxfs_inode *inode,
					   struct list_head *list);
u64 foxfs_wait_ordered_extents(struct foxfs_root *root, u64 nr,
			       const struct foxfs_block_group *bg);
void foxfs_wait_ordered_roots(struct foxfs_fs_info *fs_info, u64 nr,
			      const struct foxfs_block_group *bg);
void foxfs_lock_and_flush_ordered_range(struct foxfs_inode *inode, u64 start,
					u64 end,
					struct extent_state **cached_state);
bool foxfs_try_lock_ordered_range(struct foxfs_inode *inode, u64 start, u64 end,
				  struct extent_state **cached_state);
struct foxfs_ordered_extent *foxfs_split_ordered_extent(
			struct foxfs_ordered_extent *ordered, u64 len);
void foxfs_mark_ordered_extent_error(struct foxfs_ordered_extent *ordered);
void foxfs_mark_ordered_extent_truncated(struct foxfs_ordered_extent *ordered,
					 u64 truncate_len);
int __init ordered_data_init(void);
void __cold ordered_data_exit(void);

#endif
