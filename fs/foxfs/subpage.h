/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_SUBPAGE_H
#define FOXFS_SUBPAGE_H

#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/sizes.h>
#include "foxfs_inode.h"

struct address_space;
struct folio;

/*
 * Extra info for subpage bitmap.
 *
 * For subpage we pack all uptodate/dirty/writeback/fixup bitmaps into
 * one larger bitmap.
 *
 * This structure records how they are organized in the bitmap:
 *
 * /- uptodate          /- dirty        /- writeback       /- fixup
 * |			|		|		   |
 * v			v		v		   v
 * |u|u|u|u|........|u|u|d|d|.......|d|d|w|w|.....|w|w|f|f|.....|f|f|
 * |< sectors_per_page >|
 *
 * Unlike regular macro-like enums, here we do not go upper-case names, as
 * these names will be utilized in various macros to define function names.
 */
enum {
	foxfs_bitmap_nr_uptodate = 0,
	foxfs_bitmap_nr_dirty,

	/*
	 * This can be changed to atomic eventually.  But this change will rely
	 * on the async delalloc range rework for locked bitmap.  As async
	 * delalloc can unlock its range and mark blocks writeback at random
	 * timing.
	 */
	foxfs_bitmap_nr_writeback,

	/*
	 * Blocks dirtied by the dirty_folio callback instead of a reserving
	 * write path (e.g. set_page_dirty_lock() on a GUP pin).  They have
	 * no space reservation and need the writepage fixup before they can
	 * be submitted.
	 */
	foxfs_bitmap_nr_fixup,

	foxfs_bitmap_nr_max
};

/*
 * Structure to trace status of each sector inside a page, attached to
 * page::private for both data and metadata inodes.
 */
struct foxfs_folio_state {
	/* Common members for both data and metadata pages */
	spinlock_t lock;
	union {
		/*
		 * Structures only used by metadata
		 *
		 * @eb_refs should only be operated under private_lock, as it
		 * manages whether the foxfs_folio_state can be detached.
		 */
		atomic_t eb_refs;

		/*
		 * Structures only used by data,
		 *
		 * How many sectors inside the page is locked.
		 */
		atomic_t nr_locked;
	};
	unsigned long bitmaps[];
};

enum foxfs_folio_type {
	FOXFS_SUBPAGE_METADATA,
	FOXFS_SUBPAGE_DATA,
};

/*
 * Subpage support for metadata is more complex, as we can have dummy extent
 * buffers, where folios have no mapping to determine the owning inode.
 *
 * Thankfully we only need to check if node size is smaller than page size.
 * Even with larger folio support, we will only allocate a folio as large as
 * node size.
 * Thus if nodesize < PAGE_SIZE, we know metadata needs need to subpage routine.
 */
static inline bool foxfs_meta_is_subpage(const struct foxfs_fs_info *fs_info)
{
	return fs_info->nodesize < PAGE_SIZE;
}
static inline bool foxfs_is_subpage(const struct foxfs_fs_info *fs_info,
				    struct folio *folio)
{
	if (folio->mapping && folio->mapping->host)
		ASSERT(is_data_inode(FOXFS_I(folio->mapping->host)));
	return fs_info->sectorsize < folio_size(folio);
}

int foxfs_attach_folio_state(const struct foxfs_fs_info *fs_info,
			     struct folio *folio, enum foxfs_folio_type type);
void foxfs_detach_folio_state(const struct foxfs_fs_info *fs_info, struct folio *folio,
			      enum foxfs_folio_type type);

/* Allocate additional data where page represents more than one sector */
struct foxfs_folio_state *foxfs_alloc_folio_state(const struct foxfs_fs_info *fs_info,
						  size_t fsize, enum foxfs_folio_type type,
						  gfp_t gfp);
static inline void foxfs_free_folio_state(struct foxfs_folio_state *bfs)
{
	kfree(bfs);
}

void foxfs_folio_inc_eb_refs(const struct foxfs_fs_info *fs_info, struct folio *folio);
void foxfs_folio_dec_eb_refs(const struct foxfs_fs_info *fs_info, struct folio *folio);

void foxfs_folio_end_lock(const struct foxfs_fs_info *fs_info,
			  struct folio *folio, u64 start, u32 len);
void foxfs_folio_set_lock(const struct foxfs_fs_info *fs_info,
			  struct folio *folio, u64 start, u32 len);
void foxfs_folio_end_lock_bitmap(const struct foxfs_fs_info *fs_info,
				 struct folio *folio, unsigned long *bitmap);
/*
 * Template for subpage related operations.
 *
 * foxfs_subpage_*() are for call sites where the folio has subpage attached and
 * the range is ensured to be inside the folio's single page.
 *
 * foxfs_folio_*() are for call sites where the page can either be subpage
 * specific or regular folios. The function will handle both cases.
 * But the range still needs to be inside one single page.
 *
 * foxfs_folio_clamp_*() are similar to foxfs_folio_*(), except the range doesn't
 * need to be inside the page. Those functions will truncate the range
 * automatically.
 *
 * Both foxfs_folio_*() and foxfs_folio_clamp_*() are for data folios.
 *
 * For metadata, one should use foxfs_meta_folio_*() helpers instead, and there
 * is no clamp version for metadata helpers, as we either go subpage
 * (nodesize < PAGE_SIZE) or go regular folio helpers (nodesize >= PAGE_SIZE,
 * and our folio is never larger than nodesize).
 */
#define DECLARE_FOXFS_SUBPAGE_OPS(name)					\
void foxfs_subpage_set_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);			\
void foxfs_subpage_clear_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);			\
bool foxfs_subpage_test_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);			\
void foxfs_folio_set_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);			\
void foxfs_folio_clear_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);			\
bool foxfs_folio_test_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);			\
void foxfs_folio_clamp_set_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);			\
void foxfs_folio_clamp_clear_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);			\
bool foxfs_folio_clamp_test_##name(const struct foxfs_fs_info *fs_info,	\
		struct folio *folio, u64 start, u32 len);		\
void foxfs_meta_folio_set_##name(struct folio *folio, const struct extent_buffer *eb); \
void foxfs_meta_folio_clear_##name(struct folio *folio, const struct extent_buffer *eb); \
bool foxfs_meta_folio_test_##name(struct folio *folio, const struct extent_buffer *eb);

DECLARE_FOXFS_SUBPAGE_OPS(uptodate);
DECLARE_FOXFS_SUBPAGE_OPS(dirty);
DECLARE_FOXFS_SUBPAGE_OPS(writeback);

/*
 * Fixup bit helpers.
 *
 * The fixup bit is data-only and has no plain set helper (setting happens
 * together with dirtying in foxfs_subpage_set_fixup_dirty()), so it does not
 * go through DECLARE_FOXFS_SUBPAGE_OPS().  For single-block folios the
 * folio_*_fixup_pending() flag takes the place of the bitmap.
 */
void foxfs_subpage_clear_fixup(const struct foxfs_fs_info *fs_info,
			       struct folio *folio, u64 start, u32 len);
bool foxfs_subpage_test_fixup(const struct foxfs_fs_info *fs_info,
			      struct folio *folio, u64 start, u32 len);
bool foxfs_folio_test_fixup(const struct foxfs_fs_info *fs_info,
			    struct folio *folio, u64 start, u32 len);
void foxfs_folio_set_fixup_dirty(const struct foxfs_fs_info *fs_info,
				 struct folio *folio, u64 start, u32 len);
/* For a block that just got its space reserved; it stays dirty. */
void foxfs_folio_clear_fixup(const struct foxfs_fs_info *fs_info,
			     struct folio *folio, u64 start, u32 len);
/* For callers discarding the data; clears the dirty bits too. */
void foxfs_folio_clear_fixup_dirty(const struct foxfs_fs_info *fs_info,
				   struct folio *folio, u64 start, u32 len);

/*
 * Helper for error cleanup, where a folio will have its dirty flag cleared,
 * with writeback started and finished.
 */
static inline void foxfs_folio_clamp_finish_io(struct foxfs_fs_info *fs_info,
					       struct folio *locked_folio,
					       u64 start, u32 len)
{
	foxfs_folio_clamp_clear_dirty(fs_info, locked_folio, start, len);
	foxfs_folio_clamp_set_writeback(fs_info, locked_folio, start, len);
	foxfs_folio_clamp_clear_writeback(fs_info, locked_folio, start, len);
}

bool foxfs_subpage_clear_and_test_dirty(const struct foxfs_fs_info *fs_info,
					struct folio *folio, u64 start, u32 len);

void foxfs_folio_assert_not_dirty(const struct foxfs_fs_info *fs_info,
				  struct folio *folio, u64 start, u32 len);
bool foxfs_meta_folio_clear_and_test_dirty(struct folio *folio, const struct extent_buffer *eb);
void foxfs_copy_subpage_dirty_bitmap(struct foxfs_fs_info *fs_info,
				     struct folio *folio,
				     unsigned long *dst);
void __cold foxfs_subpage_dump_bitmap(const struct foxfs_fs_info *fs_info,
				      struct folio *folio, u64 start, u32 len);

#endif
