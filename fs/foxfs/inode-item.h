/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_INODE_ITEM_H
#define FOXFS_INODE_ITEM_H

#include <linux/types.h>
#include <linux/crc32c.h>

struct fscrypt_str;
struct extent_buffer;
struct foxfs_trans_handle;
struct foxfs_root;
struct foxfs_path;
struct foxfs_key;
struct foxfs_inode_extref;
struct foxfs_inode;
struct foxfs_truncate_control;

/*
 * Return this if we need to call truncate_block for the last bit of the
 * truncate.
 */
#define FOXFS_NEED_TRUNCATE_BLOCK		1

struct foxfs_truncate_control {
	/*
	 * IN: the inode we're operating on, this can be NULL if
	 * ->clear_extent_range is false.
	 */
	struct foxfs_inode *inode;

	/* IN: the size we're truncating to. */
	u64 new_size;

	/* OUT: the number of extents truncated. */
	u64 extents_found;

	/* OUT: the last size we truncated this inode to. */
	u64 last_size;

	/* OUT: the number of bytes to sub from this inode. */
	u64 sub_bytes;

	/* IN: the ino we are truncating. */
	u64 ino;

	/*
	 * IN: minimum key type to remove.  All key types with this type are
	 * removed only if their offset >= new_size.
	 */
	u32 min_type;

	/*
	 * IN: true if we don't want to do extent reference updates for any file
	 * extents we drop.
	 */
	bool skip_ref_updates;

	/*
	 * IN: true if we need to clear the file extent range for the inode as
	 * we drop the file extent items.
	 */
	bool clear_extent_range;
};

/*
 * foxfs_inode_item stores flags in a u64, foxfs_inode stores them in two
 * separate u32s. These two functions convert between the two representations.
 */
static inline u64 foxfs_inode_combine_flags(u32 flags, u32 ro_flags)
{
	return (flags | ((u64)ro_flags << 32));
}

static inline void foxfs_inode_split_flags(u64 inode_item_flags,
					   u32 *flags, u32 *ro_flags)
{
	*flags = (u32)inode_item_flags;
	*ro_flags = (u32)(inode_item_flags >> 32);
}

/* Figure the key offset of an extended inode ref. */
static inline u64 foxfs_extref_hash(u64 parent_objectid, const char *name, int len)
{
       return (u64)crc32c(parent_objectid, name, len);
}

int foxfs_truncate_inode_items(struct foxfs_trans_handle *trans,
			       struct foxfs_root *root,
			       struct foxfs_truncate_control *control);
int foxfs_insert_inode_ref(struct foxfs_trans_handle *trans,
			   struct foxfs_root *root, const struct fscrypt_str *name,
			   u64 inode_objectid, u64 ref_objectid, u64 index);
int foxfs_del_inode_ref(struct foxfs_trans_handle *trans,
			struct foxfs_root *root, const struct fscrypt_str *name,
			u64 inode_objectid, u64 ref_objectid, u64 *index);
int foxfs_insert_empty_inode(struct foxfs_trans_handle *trans,
			     struct foxfs_root *root,
			     struct foxfs_path *path, u64 objectid);
int foxfs_lookup_inode(struct foxfs_trans_handle *trans,
		       struct foxfs_root *root, struct foxfs_path *path,
		       struct foxfs_key *location, int mod);

struct foxfs_inode_extref *foxfs_lookup_inode_extref(struct foxfs_root *root,
						     struct foxfs_path *path,
						     const struct fscrypt_str *name,
						     u64 inode_objectid, u64 ref_objectid);

struct foxfs_inode_ref *foxfs_find_name_in_backref(const struct extent_buffer *leaf,
						   int slot,
						   const struct fscrypt_str *name);
struct foxfs_inode_extref *foxfs_find_name_in_ext_backref(
		const struct extent_buffer *leaf, int slot, u64 ref_objectid,
		const struct fscrypt_str *name);

#endif
