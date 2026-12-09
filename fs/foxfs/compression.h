/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2008 Oracle.  All rights reserved.
 */

#ifndef FOXFS_COMPRESSION_H
#define FOXFS_COMPRESSION_H

#include <linux/sizes.h>
#include <linux/mm.h>
#include <linux/list.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/pagemap.h>
#include "bio.h"
#include "fs.h"
#include "foxfs_inode.h"

struct address_space;
struct inode;
struct foxfs_inode;
struct foxfs_ordered_extent;

/*
 * We want to make sure that amount of RAM required to uncompress an extent is
 * reasonable, so we limit the total size in ram of a compressed extent to
 * 128k.  This is a crucial number because it also controls how easily we can
 * spread reads across cpus for decompression.
 *
 * We also want to make sure the amount of IO required to do a random read is
 * reasonably small, so we limit the size of a compressed extent to 128k.
 */

/* Maximum length of compressed data stored on disk */
#define FOXFS_MAX_COMPRESSED		(SZ_128K)
#define FOXFS_MAX_COMPRESSED_PAGES	(FOXFS_MAX_COMPRESSED / PAGE_SIZE)
static_assert((FOXFS_MAX_COMPRESSED % PAGE_SIZE) == 0);

/* The max size for a single worker to compress. */
#define FOXFS_COMPRESSION_CHUNK_SIZE	(SZ_512K)

/* Maximum size of data before compression */
#define FOXFS_MAX_UNCOMPRESSED		(SZ_128K)

#define	FOXFS_ZLIB_DEFAULT_LEVEL		3

struct compressed_bio {
	/* starting offset in the inode for our pages */
	u64 start;

	/* Number of bytes in the inode we're working on */
	unsigned int len;

	/* The compression algorithm for this bio */
	u8 compress_type;

	/* Whether this is a write for writeback. */
	bool writeback;

	/* For reads, this is the bio we are copying the data into. */
	struct foxfs_bio *orig_bbio;

	/* Must be last. */
	struct foxfs_bio bbio;
};

static inline struct foxfs_fs_info *cb_to_fs_info(const struct compressed_bio *cb)
{
	return cb->bbio.inode->root->fs_info;
}

/* @range_end must be exclusive. */
static inline u32 foxfs_calc_input_length(struct folio *folio, u64 range_end, u64 cur)
{
	/* @cur must be inside the folio. */
	ASSERT(folio_pos(folio) <= cur);
	ASSERT(cur < folio_next_pos(folio));
	return umin(range_end, folio_next_pos(folio)) - cur;
}

int foxfs_alloc_compress_wsm(struct foxfs_fs_info *fs_info);
void foxfs_free_compress_wsm(struct foxfs_fs_info *fs_info);

int __init foxfs_init_compress(void);
void __cold foxfs_exit_compress(void);

bool foxfs_compress_level_valid(unsigned int type, int level);
int foxfs_decompress(int type, const u8 *data_in, struct folio *dest_folio,
		     unsigned long dest_pgoff, size_t srclen, size_t destlen);
int foxfs_decompress_buf2page(const char *buf, u32 buf_len,
			      struct compressed_bio *cb, u32 decompressed);

struct compressed_bio *foxfs_alloc_compressed_write(struct foxfs_inode *inode,
						    u64 start, u64 len);
void foxfs_submit_compressed_write(struct foxfs_ordered_extent *ordered,
				   struct compressed_bio *cb);
void foxfs_submit_compressed_read(struct foxfs_bio *bbio);

int foxfs_compress_str2level(unsigned int type, const char *str, int *level_ret);

struct folio *foxfs_alloc_compr_folio(struct foxfs_fs_info *fs_info, gfp_t gfp);
void foxfs_free_compr_folio(struct folio *folio);

struct workspace_manager {
	struct list_head idle_ws;
	spinlock_t ws_lock;
	/* Number of free workspaces */
	int free_ws;
	/* Total number of allocated workspaces */
	atomic_t total_ws;
	/* Waiters for a free workspace */
	wait_queue_head_t ws_wait;
};

struct list_head *foxfs_get_workspace(struct foxfs_fs_info *fs_info, int type, int level);
void foxfs_put_workspace(struct foxfs_fs_info *fs_info, int type, struct list_head *ws);

struct foxfs_compress_levels {
	/* Maximum level supported by the compression algorithm */
	int min_level;
	int max_level;
	int default_level;
};

/* The heuristic workspaces are managed via the 0th workspace manager */
#define FOXFS_NR_WORKSPACE_MANAGERS	FOXFS_NR_COMPRESS_TYPES

extern const struct foxfs_compress_levels foxfs_heuristic_compress;
extern const struct foxfs_compress_levels foxfs_zlib_compress;
extern const struct foxfs_compress_levels foxfs_lzo_compress;
extern const struct foxfs_compress_levels foxfs_zstd_compress;

const char* foxfs_compress_type2str(enum foxfs_compression_type type);
bool foxfs_compress_is_valid_type(const char *str, size_t len);

int foxfs_compress_heuristic(struct foxfs_inode *inode, u64 start, u64 end);

int foxfs_compress_filemap_get_folio(struct address_space *mapping, u64 start,
				     struct folio **in_folio_ret);
struct compressed_bio *foxfs_compress_bio(struct foxfs_inode *inode,
					  u64 start, u32 len, unsigned int type,
					  int level, blk_opf_t write_flags);

static inline void cleanup_compressed_bio(struct compressed_bio *cb)
{
	struct bio *bio = &cb->bbio.bio;
	struct folio_iter fi;

	bio_for_each_folio_all(fi, bio)
		foxfs_free_compr_folio(fi.folio);
	bio_put(bio);
}

int zlib_compress_bio(struct list_head *ws, struct compressed_bio *cb);
int zlib_decompress_bio(struct list_head *ws, struct compressed_bio *cb);
int zlib_decompress(struct list_head *ws, const u8 *data_in,
		struct folio *dest_folio, unsigned long dest_pgoff, size_t srclen,
		size_t destlen);
struct list_head *zlib_alloc_workspace(struct foxfs_fs_info *fs_info, unsigned int level);
void zlib_free_workspace(struct list_head *ws);
struct list_head *zlib_get_workspace(struct foxfs_fs_info *fs_info, unsigned int level);

int lzo_compress_bio(struct list_head *ws, struct compressed_bio *cb);
int lzo_decompress_bio(struct list_head *ws, struct compressed_bio *cb);
int lzo_decompress(struct list_head *ws, const u8 *data_in,
		struct folio *dest_folio, unsigned long dest_pgoff, size_t srclen,
		size_t destlen);
struct list_head *lzo_alloc_workspace(struct foxfs_fs_info *fs_info);
void lzo_free_workspace(struct list_head *ws);

int zstd_compress_bio(struct list_head *ws, struct compressed_bio *cb);
int zstd_decompress_bio(struct list_head *ws, struct compressed_bio *cb);
int zstd_decompress(struct list_head *ws, const u8 *data_in,
		struct folio *dest_folio, unsigned long dest_pgoff, size_t srclen,
		size_t destlen);
int zstd_alloc_workspace_manager(struct foxfs_fs_info *fs_info);
void zstd_free_workspace_manager(struct foxfs_fs_info *fs_info);
struct list_head *zstd_alloc_workspace(struct foxfs_fs_info *fs_info, int level);
void zstd_free_workspace(struct list_head *ws);
struct list_head *zstd_get_workspace(struct foxfs_fs_info *fs_info, int level);
void zstd_put_workspace(struct foxfs_fs_info *fs_info, struct list_head *ws);

#endif
