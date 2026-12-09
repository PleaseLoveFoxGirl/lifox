/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_ACCESSORS_H
#define FOXFS_ACCESSORS_H

#include <linux/unaligned.h>
#include <linux/stddef.h>
#include <linux/types.h>
#include <linux/align.h>
#include <linux/build_bug.h>
#include <linux/compiler.h>
#include <linux/string.h>
#include <linux/mm.h>
#include <uapi/linux/foxfs_tree.h>
#include "fs.h"
#include "extent_io.h"

struct extent_buffer;

/*
 * Some macros to generate set/get functions for the struct fields.  This
 * assumes there is a lefoo_to_cpu for every type, so lets make a simple one
 * for u8:
 */
#define le8_to_cpu(v) (v)
#define cpu_to_le8(v) (v)
#define __le8 u8

static inline u8 get_unaligned_le8(const void *p)
{
       return *(const u8 *)p;
}

static inline void put_unaligned_le8(u8 val, void *p)
{
       *(u8 *)p = val;
}

#define read_eb_member(eb, ptr, type, member, result) (\
	read_extent_buffer(eb, (char *)(result),			\
			   ((unsigned long)(ptr)) +			\
			    offsetof(type, member),			\
			    sizeof_field(type, member)))

#define write_eb_member(eb, ptr, type, member, source) (		\
	write_extent_buffer(eb, (const char *)(source),			\
			   ((unsigned long)(ptr)) +			\
			    offsetof(type, member),			\
			    sizeof_field(type, member)))

#define DECLARE_FOXFS_SETGET_BITS(bits)					\
u##bits foxfs_get_##bits(const struct extent_buffer *eb,		\
			 const void *ptr, unsigned long off);		\
void foxfs_set_##bits(const struct extent_buffer *eb, void *ptr,	\
		      unsigned long off, u##bits val);

DECLARE_FOXFS_SETGET_BITS(8)
DECLARE_FOXFS_SETGET_BITS(16)
DECLARE_FOXFS_SETGET_BITS(32)
DECLARE_FOXFS_SETGET_BITS(64)

#define FOXFS_SETGET_FUNCS(name, type, member, bits)			\
static inline u##bits foxfs_##name(const struct extent_buffer *eb,	\
				   const type *s)			\
{									\
	static_assert(sizeof(u##bits) == sizeof_field(type, member));	\
	return foxfs_get_##bits(eb, s, offsetof(type, member));		\
}									\
static inline void foxfs_set_##name(const struct extent_buffer *eb, type *s, \
				    u##bits val)			\
{									\
	static_assert(sizeof(u##bits) == sizeof_field(type, member));	\
	foxfs_set_##bits(eb, s, offsetof(type, member), val);		\
}

#define FOXFS_SETGET_HEADER_FUNCS(name, type, member, bits)		\
static inline u##bits foxfs_##name(const struct extent_buffer *eb)	\
{									\
	const type *p = folio_address(eb->folios[0]) +			\
			offset_in_page(eb->start);			\
	return get_unaligned_le##bits(&p->member);			\
}									\
static inline void foxfs_set_##name(const struct extent_buffer *eb,	\
				    u##bits val)			\
{									\
	type *p = folio_address(eb->folios[0]) + offset_in_page(eb->start); \
	put_unaligned_le##bits(val, &p->member);			\
}

#define FOXFS_SETGET_STACK_FUNCS(name, type, member, bits)		\
static inline u##bits foxfs_##name(const type *s)			\
{									\
	return get_unaligned_le##bits(&s->member);			\
}									\
static inline void foxfs_set_##name(type *s, u##bits val)		\
{									\
	put_unaligned_le##bits(val, &s->member);			\
}

static inline u64 foxfs_device_total_bytes(const struct extent_buffer *eb,
					   struct foxfs_dev_item *s)
{
	static_assert(sizeof(u64) == sizeof_field(struct foxfs_dev_item, total_bytes));
	return foxfs_get_64(eb, s, offsetof(struct foxfs_dev_item, total_bytes));
}
static inline void foxfs_set_device_total_bytes(const struct extent_buffer *eb,
						struct foxfs_dev_item *s,
						u64 val)
{
	static_assert(sizeof(u64) == sizeof_field(struct foxfs_dev_item, total_bytes));
	WARN_ON(!IS_ALIGNED(val, eb->fs_info->sectorsize));
	foxfs_set_64(eb, s, offsetof(struct foxfs_dev_item, total_bytes), val);
}

FOXFS_SETGET_FUNCS(device_type, struct foxfs_dev_item, type, 64);
FOXFS_SETGET_FUNCS(device_bytes_used, struct foxfs_dev_item, bytes_used, 64);
FOXFS_SETGET_FUNCS(device_io_align, struct foxfs_dev_item, io_align, 32);
FOXFS_SETGET_FUNCS(device_io_width, struct foxfs_dev_item, io_width, 32);
FOXFS_SETGET_FUNCS(device_start_offset, struct foxfs_dev_item, start_offset, 64);
FOXFS_SETGET_FUNCS(device_sector_size, struct foxfs_dev_item, sector_size, 32);
FOXFS_SETGET_FUNCS(device_id, struct foxfs_dev_item, devid, 64);
FOXFS_SETGET_FUNCS(device_group, struct foxfs_dev_item, dev_group, 32);
FOXFS_SETGET_FUNCS(device_seek_speed, struct foxfs_dev_item, seek_speed, 8);
FOXFS_SETGET_FUNCS(device_bandwidth, struct foxfs_dev_item, bandwidth, 8);
FOXFS_SETGET_FUNCS(device_generation, struct foxfs_dev_item, generation, 64);

FOXFS_SETGET_STACK_FUNCS(stack_device_type, struct foxfs_dev_item, type, 64);
FOXFS_SETGET_STACK_FUNCS(stack_device_total_bytes, struct foxfs_dev_item,
			 total_bytes, 64);
FOXFS_SETGET_STACK_FUNCS(stack_device_bytes_used, struct foxfs_dev_item,
			 bytes_used, 64);
FOXFS_SETGET_STACK_FUNCS(stack_device_io_align, struct foxfs_dev_item,
			 io_align, 32);
FOXFS_SETGET_STACK_FUNCS(stack_device_io_width, struct foxfs_dev_item,
			 io_width, 32);
FOXFS_SETGET_STACK_FUNCS(stack_device_sector_size, struct foxfs_dev_item,
			 sector_size, 32);
FOXFS_SETGET_STACK_FUNCS(stack_device_id, struct foxfs_dev_item, devid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_device_group, struct foxfs_dev_item, dev_group, 32);
FOXFS_SETGET_STACK_FUNCS(stack_device_seek_speed, struct foxfs_dev_item,
			 seek_speed, 8);
FOXFS_SETGET_STACK_FUNCS(stack_device_bandwidth, struct foxfs_dev_item,
			 bandwidth, 8);
FOXFS_SETGET_STACK_FUNCS(stack_device_generation, struct foxfs_dev_item,
			 generation, 64);

static inline unsigned long foxfs_device_uuid(struct foxfs_dev_item *d)
{
	return (unsigned long)d + offsetof(struct foxfs_dev_item, uuid);
}

static inline unsigned long foxfs_device_fsid(struct foxfs_dev_item *d)
{
	return (unsigned long)d + offsetof(struct foxfs_dev_item, fsid);
}

FOXFS_SETGET_FUNCS(chunk_length, struct foxfs_chunk, length, 64);
FOXFS_SETGET_FUNCS(chunk_owner, struct foxfs_chunk, owner, 64);
FOXFS_SETGET_FUNCS(chunk_stripe_len, struct foxfs_chunk, stripe_len, 64);
FOXFS_SETGET_FUNCS(chunk_io_align, struct foxfs_chunk, io_align, 32);
FOXFS_SETGET_FUNCS(chunk_io_width, struct foxfs_chunk, io_width, 32);
FOXFS_SETGET_FUNCS(chunk_sector_size, struct foxfs_chunk, sector_size, 32);
FOXFS_SETGET_FUNCS(chunk_type, struct foxfs_chunk, type, 64);
FOXFS_SETGET_FUNCS(chunk_num_stripes, struct foxfs_chunk, num_stripes, 16);
FOXFS_SETGET_FUNCS(chunk_sub_stripes, struct foxfs_chunk, sub_stripes, 16);
FOXFS_SETGET_FUNCS(stripe_devid, struct foxfs_stripe, devid, 64);
FOXFS_SETGET_FUNCS(stripe_offset, struct foxfs_stripe, offset, 64);

static inline char *foxfs_stripe_dev_uuid(struct foxfs_stripe *s)
{
	return (char *)s + offsetof(struct foxfs_stripe, dev_uuid);
}

FOXFS_SETGET_STACK_FUNCS(stack_chunk_length, struct foxfs_chunk, length, 64);
FOXFS_SETGET_STACK_FUNCS(stack_chunk_owner, struct foxfs_chunk, owner, 64);
FOXFS_SETGET_STACK_FUNCS(stack_chunk_stripe_len, struct foxfs_chunk,
			 stripe_len, 64);
FOXFS_SETGET_STACK_FUNCS(stack_chunk_io_align, struct foxfs_chunk, io_align, 32);
FOXFS_SETGET_STACK_FUNCS(stack_chunk_io_width, struct foxfs_chunk, io_width, 32);
FOXFS_SETGET_STACK_FUNCS(stack_chunk_sector_size, struct foxfs_chunk,
			 sector_size, 32);
FOXFS_SETGET_STACK_FUNCS(stack_chunk_type, struct foxfs_chunk, type, 64);
FOXFS_SETGET_STACK_FUNCS(stack_chunk_num_stripes, struct foxfs_chunk,
			 num_stripes, 16);
FOXFS_SETGET_STACK_FUNCS(stack_chunk_sub_stripes, struct foxfs_chunk,
			 sub_stripes, 16);
FOXFS_SETGET_STACK_FUNCS(stack_stripe_devid, struct foxfs_stripe, devid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_stripe_offset, struct foxfs_stripe, offset, 64);

static inline struct foxfs_stripe *foxfs_stripe_nr(struct foxfs_chunk *c, int nr)
{
	unsigned long offset = (unsigned long)c;

	offset += offsetof(struct foxfs_chunk, stripe);
	offset += nr * sizeof(struct foxfs_stripe);
	return (struct foxfs_stripe *)offset;
}

static inline char *foxfs_stripe_dev_uuid_nr(struct foxfs_chunk *c, int nr)
{
	return foxfs_stripe_dev_uuid(foxfs_stripe_nr(c, nr));
}

static inline u64 foxfs_stripe_offset_nr(const struct extent_buffer *eb,
					 struct foxfs_chunk *c, int nr)
{
	return foxfs_stripe_offset(eb, foxfs_stripe_nr(c, nr));
}

static inline void foxfs_set_stripe_offset_nr(struct extent_buffer *eb,
					      struct foxfs_chunk *c, int nr,
					      u64 val)
{
	foxfs_set_stripe_offset(eb, foxfs_stripe_nr(c, nr), val);
}

static inline u64 foxfs_stripe_devid_nr(const struct extent_buffer *eb,
					 struct foxfs_chunk *c, int nr)
{
	return foxfs_stripe_devid(eb, foxfs_stripe_nr(c, nr));
}

static inline void foxfs_set_stripe_devid_nr(struct extent_buffer *eb,
					     struct foxfs_chunk *c, int nr,
					     u64 val)
{
	foxfs_set_stripe_devid(eb, foxfs_stripe_nr(c, nr), val);
}

/* struct foxfs_block_group_item */
FOXFS_SETGET_STACK_FUNCS(stack_block_group_used, struct foxfs_block_group_item,
			 used, 64);
FOXFS_SETGET_FUNCS(block_group_used, struct foxfs_block_group_item, used, 64);
FOXFS_SETGET_STACK_FUNCS(stack_block_group_chunk_objectid,
			struct foxfs_block_group_item, chunk_objectid, 64);

FOXFS_SETGET_FUNCS(block_group_chunk_objectid,
		   struct foxfs_block_group_item, chunk_objectid, 64);
FOXFS_SETGET_FUNCS(block_group_flags, struct foxfs_block_group_item, flags, 64);
FOXFS_SETGET_STACK_FUNCS(stack_block_group_flags,
			struct foxfs_block_group_item, flags, 64);

/* struct foxfs_block_group_item_v2 */
FOXFS_SETGET_STACK_FUNCS(stack_block_group_v2_used, struct foxfs_block_group_item_v2,
			 used, 64);
FOXFS_SETGET_FUNCS(block_group_v2_used, struct foxfs_block_group_item_v2, used, 64);
FOXFS_SETGET_STACK_FUNCS(stack_block_group_v2_chunk_objectid,
			 struct foxfs_block_group_item_v2, chunk_objectid, 64);
FOXFS_SETGET_FUNCS(block_group_v2_chunk_objectid,
		   struct foxfs_block_group_item_v2, chunk_objectid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_block_group_v2_flags,
			 struct foxfs_block_group_item_v2, flags, 64);
FOXFS_SETGET_FUNCS(block_group_v2_flags, struct foxfs_block_group_item_v2, flags, 64);
FOXFS_SETGET_STACK_FUNCS(stack_block_group_v2_remap_bytes,
			 struct foxfs_block_group_item_v2, remap_bytes, 64);
FOXFS_SETGET_FUNCS(block_group_v2_remap_bytes, struct foxfs_block_group_item_v2,
		   remap_bytes, 64);
FOXFS_SETGET_STACK_FUNCS(stack_block_group_v2_identity_remap_count,
			 struct foxfs_block_group_item_v2, identity_remap_count, 32);
FOXFS_SETGET_FUNCS(block_group_v2_identity_remap_count, struct foxfs_block_group_item_v2,
		   identity_remap_count, 32);

/* struct foxfs_free_space_info */
FOXFS_SETGET_FUNCS(free_space_extent_count, struct foxfs_free_space_info,
		   extent_count, 32);
FOXFS_SETGET_FUNCS(free_space_flags, struct foxfs_free_space_info, flags, 32);

/* struct foxfs_inode_ref */
FOXFS_SETGET_FUNCS(inode_ref_name_len, struct foxfs_inode_ref, name_len, 16);
FOXFS_SETGET_FUNCS(inode_ref_index, struct foxfs_inode_ref, index, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_ref_name_len, struct foxfs_inode_ref, name_len, 16);
FOXFS_SETGET_STACK_FUNCS(stack_inode_ref_index, struct foxfs_inode_ref, index, 64);

/* struct foxfs_inode_extref */
FOXFS_SETGET_FUNCS(inode_extref_parent, struct foxfs_inode_extref,
		   parent_objectid, 64);
FOXFS_SETGET_FUNCS(inode_extref_name_len, struct foxfs_inode_extref,
		   name_len, 16);
FOXFS_SETGET_FUNCS(inode_extref_index, struct foxfs_inode_extref, index, 64);

/* struct foxfs_inode_item */
FOXFS_SETGET_FUNCS(inode_generation, struct foxfs_inode_item, generation, 64);
FOXFS_SETGET_FUNCS(inode_sequence, struct foxfs_inode_item, sequence, 64);
FOXFS_SETGET_FUNCS(inode_transid, struct foxfs_inode_item, transid, 64);
FOXFS_SETGET_FUNCS(inode_size, struct foxfs_inode_item, size, 64);
FOXFS_SETGET_FUNCS(inode_nbytes, struct foxfs_inode_item, nbytes, 64);
FOXFS_SETGET_FUNCS(inode_block_group, struct foxfs_inode_item, block_group, 64);
FOXFS_SETGET_FUNCS(inode_nlink, struct foxfs_inode_item, nlink, 32);
FOXFS_SETGET_FUNCS(inode_uid, struct foxfs_inode_item, uid, 32);
FOXFS_SETGET_FUNCS(inode_gid, struct foxfs_inode_item, gid, 32);
FOXFS_SETGET_FUNCS(inode_mode, struct foxfs_inode_item, mode, 32);
FOXFS_SETGET_FUNCS(inode_rdev, struct foxfs_inode_item, rdev, 64);
FOXFS_SETGET_FUNCS(inode_flags, struct foxfs_inode_item, flags, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_generation, struct foxfs_inode_item,
			 generation, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_sequence, struct foxfs_inode_item,
			 sequence, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_transid, struct foxfs_inode_item,
			 transid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_size, struct foxfs_inode_item, size, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_nbytes, struct foxfs_inode_item, nbytes, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_block_group, struct foxfs_inode_item,
			 block_group, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_nlink, struct foxfs_inode_item, nlink, 32);
FOXFS_SETGET_STACK_FUNCS(stack_inode_uid, struct foxfs_inode_item, uid, 32);
FOXFS_SETGET_STACK_FUNCS(stack_inode_gid, struct foxfs_inode_item, gid, 32);
FOXFS_SETGET_STACK_FUNCS(stack_inode_mode, struct foxfs_inode_item, mode, 32);
FOXFS_SETGET_STACK_FUNCS(stack_inode_rdev, struct foxfs_inode_item, rdev, 64);
FOXFS_SETGET_STACK_FUNCS(stack_inode_flags, struct foxfs_inode_item, flags, 64);
FOXFS_SETGET_FUNCS(timespec_sec, struct foxfs_timespec, sec, 64);
FOXFS_SETGET_FUNCS(timespec_nsec, struct foxfs_timespec, nsec, 32);
FOXFS_SETGET_STACK_FUNCS(stack_timespec_sec, struct foxfs_timespec, sec, 64);
FOXFS_SETGET_STACK_FUNCS(stack_timespec_nsec, struct foxfs_timespec, nsec, 32);

FOXFS_SETGET_FUNCS(raid_stride_devid, struct foxfs_raid_stride, devid, 64);
FOXFS_SETGET_FUNCS(raid_stride_physical, struct foxfs_raid_stride, physical, 64);
FOXFS_SETGET_STACK_FUNCS(stack_raid_stride_devid, struct foxfs_raid_stride, devid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_raid_stride_physical, struct foxfs_raid_stride, physical, 64);

/* struct foxfs_dev_extent */
FOXFS_SETGET_FUNCS(dev_extent_chunk_tree, struct foxfs_dev_extent, chunk_tree, 64);
FOXFS_SETGET_FUNCS(dev_extent_chunk_objectid, struct foxfs_dev_extent,
		   chunk_objectid, 64);
FOXFS_SETGET_FUNCS(dev_extent_chunk_offset, struct foxfs_dev_extent,
		   chunk_offset, 64);
FOXFS_SETGET_FUNCS(dev_extent_length, struct foxfs_dev_extent, length, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_extent_chunk_tree, struct foxfs_dev_extent,
			 chunk_tree, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_extent_chunk_objectid, struct foxfs_dev_extent,
			 chunk_objectid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_extent_chunk_offset, struct foxfs_dev_extent,
			 chunk_offset, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_extent_length, struct foxfs_dev_extent, length, 64);

FOXFS_SETGET_FUNCS(extent_refs, struct foxfs_extent_item, refs, 64);
FOXFS_SETGET_FUNCS(extent_generation, struct foxfs_extent_item, generation, 64);
FOXFS_SETGET_FUNCS(extent_flags, struct foxfs_extent_item, flags, 64);

FOXFS_SETGET_FUNCS(tree_block_level, struct foxfs_tree_block_info, level, 8);

static inline void foxfs_tree_block_key(const struct extent_buffer *eb,
					struct foxfs_tree_block_info *item,
					struct foxfs_disk_key *key)
{
	read_eb_member(eb, item, struct foxfs_tree_block_info, key, key);
}

static inline void foxfs_set_tree_block_key(const struct extent_buffer *eb,
					    struct foxfs_tree_block_info *item,
					    const struct foxfs_disk_key *key)
{
	write_eb_member(eb, item, struct foxfs_tree_block_info, key, key);
}

FOXFS_SETGET_FUNCS(extent_data_ref_root, struct foxfs_extent_data_ref, root, 64);
FOXFS_SETGET_FUNCS(extent_data_ref_objectid, struct foxfs_extent_data_ref,
		   objectid, 64);
FOXFS_SETGET_FUNCS(extent_data_ref_offset, struct foxfs_extent_data_ref,
		   offset, 64);
FOXFS_SETGET_FUNCS(extent_data_ref_count, struct foxfs_extent_data_ref, count, 32);

FOXFS_SETGET_FUNCS(shared_data_ref_count, struct foxfs_shared_data_ref, count, 32);

FOXFS_SETGET_FUNCS(extent_owner_ref_root_id, struct foxfs_extent_owner_ref,
		   root_id, 64);

FOXFS_SETGET_FUNCS(extent_inline_ref_type, struct foxfs_extent_inline_ref,
		   type, 8);
FOXFS_SETGET_FUNCS(extent_inline_ref_offset, struct foxfs_extent_inline_ref,
		   offset, 64);

static inline u32 foxfs_extent_inline_ref_size(int type)
{
	if (type == FOXFS_TREE_BLOCK_REF_KEY ||
	    type == FOXFS_SHARED_BLOCK_REF_KEY)
		return sizeof(struct foxfs_extent_inline_ref);
	if (type == FOXFS_SHARED_DATA_REF_KEY)
		return sizeof(struct foxfs_shared_data_ref) +
		       sizeof(struct foxfs_extent_inline_ref);
	if (type == FOXFS_EXTENT_DATA_REF_KEY)
		return sizeof(struct foxfs_extent_data_ref) +
		       offsetof(struct foxfs_extent_inline_ref, offset);
	if (type == FOXFS_EXTENT_OWNER_REF_KEY)
		return sizeof(struct foxfs_extent_inline_ref);
	return 0;
}

/* struct foxfs_node */
FOXFS_SETGET_FUNCS(key_blockptr, struct foxfs_key_ptr, blockptr, 64);
FOXFS_SETGET_FUNCS(key_generation, struct foxfs_key_ptr, generation, 64);
FOXFS_SETGET_STACK_FUNCS(stack_key_blockptr, struct foxfs_key_ptr, blockptr, 64);
FOXFS_SETGET_STACK_FUNCS(stack_key_generation, struct foxfs_key_ptr,
			 generation, 64);

static inline u64 foxfs_node_blockptr(const struct extent_buffer *eb, int nr)
{
	unsigned long ptr;

	ptr = offsetof(struct foxfs_node, ptrs) +
		sizeof(struct foxfs_key_ptr) * nr;
	return foxfs_key_blockptr(eb, (struct foxfs_key_ptr *)ptr);
}

static inline void foxfs_set_node_blockptr(const struct extent_buffer *eb,
					   int nr, u64 val)
{
	unsigned long ptr;

	ptr = offsetof(struct foxfs_node, ptrs) +
		sizeof(struct foxfs_key_ptr) * nr;
	foxfs_set_key_blockptr(eb, (struct foxfs_key_ptr *)ptr, val);
}

static inline u64 foxfs_node_ptr_generation(const struct extent_buffer *eb, int nr)
{
	unsigned long ptr;

	ptr = offsetof(struct foxfs_node, ptrs) +
		sizeof(struct foxfs_key_ptr) * nr;
	return foxfs_key_generation(eb, (struct foxfs_key_ptr *)ptr);
}

static inline void foxfs_set_node_ptr_generation(const struct extent_buffer *eb,
						 int nr, u64 val)
{
	unsigned long ptr;

	ptr = offsetof(struct foxfs_node, ptrs) +
		sizeof(struct foxfs_key_ptr) * nr;
	foxfs_set_key_generation(eb, (struct foxfs_key_ptr *)ptr, val);
}

static inline unsigned long foxfs_node_key_ptr_offset(const struct extent_buffer *eb, int nr)
{
	return offsetof(struct foxfs_node, ptrs) +
		sizeof(struct foxfs_key_ptr) * nr;
}

void foxfs_node_key(const struct extent_buffer *eb,
		    struct foxfs_disk_key *disk_key, int nr);

static inline void foxfs_set_node_key(const struct extent_buffer *eb,
				      const struct foxfs_disk_key *disk_key, int nr)
{
	unsigned long ptr;

	ptr = foxfs_node_key_ptr_offset(eb, nr);
	write_eb_member(eb, (struct foxfs_key_ptr *)ptr,
		        struct foxfs_key_ptr, key, disk_key);
}

/* struct foxfs_item */
FOXFS_SETGET_FUNCS(raw_item_offset, struct foxfs_item, offset, 32);
FOXFS_SETGET_FUNCS(raw_item_size, struct foxfs_item, size, 32);
FOXFS_SETGET_STACK_FUNCS(stack_item_offset, struct foxfs_item, offset, 32);
FOXFS_SETGET_STACK_FUNCS(stack_item_size, struct foxfs_item, size, 32);

static inline unsigned long foxfs_item_nr_offset(const struct extent_buffer *eb, int nr)
{
	return offsetof(struct foxfs_leaf, items) +
		sizeof(struct foxfs_item) * nr;
}

static inline struct foxfs_item *foxfs_item_nr(const struct extent_buffer *eb, int nr)
{
	return (struct foxfs_item *)foxfs_item_nr_offset(eb, nr);
}

#define FOXFS_ITEM_SETGET_FUNCS(member)						\
static inline u32 foxfs_item_##member(const struct extent_buffer *eb, int slot)	\
{										\
	return foxfs_raw_item_##member(eb, foxfs_item_nr(eb, slot));		\
}										\
static inline void foxfs_set_item_##member(const struct extent_buffer *eb,	\
					   int slot, u32 val)			\
{										\
	foxfs_set_raw_item_##member(eb, foxfs_item_nr(eb, slot), val);		\
}

FOXFS_ITEM_SETGET_FUNCS(offset)
FOXFS_ITEM_SETGET_FUNCS(size);

static inline u32 foxfs_item_data_end(const struct extent_buffer *eb, int nr)
{
	return foxfs_item_offset(eb, nr) + foxfs_item_size(eb, nr);
}

static inline void foxfs_item_key(const struct extent_buffer *eb,
			   struct foxfs_disk_key *disk_key, int nr)
{
	struct foxfs_item *item = foxfs_item_nr(eb, nr);

	read_eb_member(eb, item, struct foxfs_item, key, disk_key);
}

static inline void foxfs_set_item_key(struct extent_buffer *eb,
				      const struct foxfs_disk_key *disk_key, int nr)
{
	struct foxfs_item *item = foxfs_item_nr(eb, nr);

	write_eb_member(eb, item, struct foxfs_item, key, disk_key);
}

FOXFS_SETGET_FUNCS(dir_log_end, struct foxfs_dir_log_item, end, 64);

/* struct foxfs_root_ref */
FOXFS_SETGET_FUNCS(root_ref_dirid, struct foxfs_root_ref, dirid, 64);
FOXFS_SETGET_FUNCS(root_ref_sequence, struct foxfs_root_ref, sequence, 64);
FOXFS_SETGET_FUNCS(root_ref_name_len, struct foxfs_root_ref, name_len, 16);
FOXFS_SETGET_STACK_FUNCS(stack_root_ref_dirid, struct foxfs_root_ref, dirid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_root_ref_sequence, struct foxfs_root_ref, sequence, 64);
FOXFS_SETGET_STACK_FUNCS(stack_root_ref_name_len, struct foxfs_root_ref, name_len, 16);

/* struct foxfs_dir_item */
FOXFS_SETGET_FUNCS(dir_data_len, struct foxfs_dir_item, data_len, 16);
FOXFS_SETGET_FUNCS(dir_flags, struct foxfs_dir_item, type, 8);
FOXFS_SETGET_FUNCS(dir_name_len, struct foxfs_dir_item, name_len, 16);
FOXFS_SETGET_FUNCS(dir_transid, struct foxfs_dir_item, transid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dir_flags, struct foxfs_dir_item, type, 8);
FOXFS_SETGET_STACK_FUNCS(stack_dir_data_len, struct foxfs_dir_item, data_len, 16);
FOXFS_SETGET_STACK_FUNCS(stack_dir_name_len, struct foxfs_dir_item, name_len, 16);
FOXFS_SETGET_STACK_FUNCS(stack_dir_transid, struct foxfs_dir_item, transid, 64);

static inline u8 foxfs_dir_ftype(const struct extent_buffer *eb,
				 const struct foxfs_dir_item *item)
{
	return foxfs_dir_flags_to_ftype(foxfs_dir_flags(eb, item));
}

static inline u8 foxfs_stack_dir_ftype(const struct foxfs_dir_item *item)
{
	return foxfs_dir_flags_to_ftype(foxfs_stack_dir_flags(item));
}

static inline void foxfs_dir_item_key(const struct extent_buffer *eb,
				      const struct foxfs_dir_item *item,
				      struct foxfs_disk_key *key)
{
	read_eb_member(eb, item, struct foxfs_dir_item, location, key);
}

static inline void foxfs_set_dir_item_key(struct extent_buffer *eb,
					  struct foxfs_dir_item *item,
					  const struct foxfs_disk_key *key)
{
	write_eb_member(eb, item, struct foxfs_dir_item, location, key);
}

FOXFS_SETGET_FUNCS(free_space_entries, struct foxfs_free_space_header,
		   num_entries, 64);
FOXFS_SETGET_FUNCS(free_space_bitmaps, struct foxfs_free_space_header,
		   num_bitmaps, 64);
FOXFS_SETGET_FUNCS(free_space_generation, struct foxfs_free_space_header,
		   generation, 64);

static inline void foxfs_free_space_key(const struct extent_buffer *eb,
					const struct foxfs_free_space_header *h,
					struct foxfs_disk_key *key)
{
	read_eb_member(eb, h, struct foxfs_free_space_header, location, key);
}

static inline void foxfs_set_free_space_key(struct extent_buffer *eb,
					    struct foxfs_free_space_header *h,
					    const struct foxfs_disk_key *key)
{
	write_eb_member(eb, h, struct foxfs_free_space_header, location, key);
}

/* struct foxfs_disk_key */
FOXFS_SETGET_STACK_FUNCS(disk_key_objectid, struct foxfs_disk_key, objectid, 64);
FOXFS_SETGET_STACK_FUNCS(disk_key_offset, struct foxfs_disk_key, offset, 64);
FOXFS_SETGET_STACK_FUNCS(disk_key_type, struct foxfs_disk_key, type, 8);

#ifdef __LITTLE_ENDIAN

/*
 * Optimized helpers for little-endian architectures where CPU and on-disk
 * structures have the same endianness and we can skip conversions.
 */

static inline void foxfs_disk_key_to_cpu(struct foxfs_key *cpu_key,
					 const struct foxfs_disk_key *disk_key)
{
	memcpy(cpu_key, disk_key, sizeof(struct foxfs_key));
}

static inline void foxfs_cpu_key_to_disk(struct foxfs_disk_key *disk_key,
					 const struct foxfs_key *cpu_key)
{
	memcpy(disk_key, cpu_key, sizeof(struct foxfs_key));
}

static inline void foxfs_node_key_to_cpu(const struct extent_buffer *eb,
					 struct foxfs_key *cpu_key, int nr)
{
	struct foxfs_disk_key *disk_key = (struct foxfs_disk_key *)cpu_key;

	foxfs_node_key(eb, disk_key, nr);
}

static inline void foxfs_item_key_to_cpu(const struct extent_buffer *eb,
					 struct foxfs_key *cpu_key, int nr)
{
	struct foxfs_disk_key *disk_key = (struct foxfs_disk_key *)cpu_key;

	foxfs_item_key(eb, disk_key, nr);
}

static inline void foxfs_dir_item_key_to_cpu(const struct extent_buffer *eb,
					     const struct foxfs_dir_item *item,
					     struct foxfs_key *cpu_key)
{
	struct foxfs_disk_key *disk_key = (struct foxfs_disk_key *)cpu_key;

	foxfs_dir_item_key(eb, item, disk_key);
}

#else

static inline void foxfs_disk_key_to_cpu(struct foxfs_key *cpu,
					 const struct foxfs_disk_key *disk)
{
	cpu->offset = le64_to_cpu(disk->offset);
	cpu->type = disk->type;
	cpu->objectid = le64_to_cpu(disk->objectid);
}

static inline void foxfs_cpu_key_to_disk(struct foxfs_disk_key *disk,
					 const struct foxfs_key *cpu)
{
	disk->offset = cpu_to_le64(cpu->offset);
	disk->type = cpu->type;
	disk->objectid = cpu_to_le64(cpu->objectid);
}

static inline void foxfs_node_key_to_cpu(const struct extent_buffer *eb,
					 struct foxfs_key *key, int nr)
{
	struct foxfs_disk_key disk_key;

	foxfs_node_key(eb, &disk_key, nr);
	foxfs_disk_key_to_cpu(key, &disk_key);
}

static inline void foxfs_item_key_to_cpu(const struct extent_buffer *eb,
					 struct foxfs_key *key, int nr)
{
	struct foxfs_disk_key disk_key;

	foxfs_item_key(eb, &disk_key, nr);
	foxfs_disk_key_to_cpu(key, &disk_key);
}

static inline void foxfs_dir_item_key_to_cpu(const struct extent_buffer *eb,
					     const struct foxfs_dir_item *item,
					     struct foxfs_key *key)
{
	struct foxfs_disk_key disk_key;

	foxfs_dir_item_key(eb, item, &disk_key);
	foxfs_disk_key_to_cpu(key, &disk_key);
}

#endif

/* struct foxfs_header */
FOXFS_SETGET_HEADER_FUNCS(header_bytenr, struct foxfs_header, bytenr, 64);
FOXFS_SETGET_HEADER_FUNCS(header_generation, struct foxfs_header, generation, 64);
FOXFS_SETGET_HEADER_FUNCS(header_owner, struct foxfs_header, owner, 64);
FOXFS_SETGET_HEADER_FUNCS(header_nritems, struct foxfs_header, nritems, 32);
FOXFS_SETGET_HEADER_FUNCS(header_flags, struct foxfs_header, flags, 64);
FOXFS_SETGET_HEADER_FUNCS(header_level, struct foxfs_header, level, 8);
FOXFS_SETGET_STACK_FUNCS(stack_header_generation, struct foxfs_header,
			 generation, 64);
FOXFS_SETGET_STACK_FUNCS(stack_header_owner, struct foxfs_header, owner, 64);
FOXFS_SETGET_STACK_FUNCS(stack_header_nritems, struct foxfs_header, nritems, 32);
FOXFS_SETGET_STACK_FUNCS(stack_header_bytenr, struct foxfs_header, bytenr, 64);

static inline int foxfs_header_flag(const struct extent_buffer *eb, u64 flag)
{
	return (foxfs_header_flags(eb) & flag) == flag;
}

static inline void foxfs_set_header_flag(struct extent_buffer *eb, u64 flag)
{
	u64 flags = foxfs_header_flags(eb);

	foxfs_set_header_flags(eb, flags | flag);
}

static inline void foxfs_clear_header_flag(struct extent_buffer *eb, u64 flag)
{
	u64 flags = foxfs_header_flags(eb);

	foxfs_set_header_flags(eb, flags & ~flag);
}

static inline int foxfs_header_backref_rev(const struct extent_buffer *eb)
{
	u64 flags = foxfs_header_flags(eb);

	return flags >> FOXFS_BACKREF_REV_SHIFT;
}

static inline void foxfs_set_header_backref_rev(struct extent_buffer *eb, int rev)
{
	u64 flags = foxfs_header_flags(eb);

	flags &= ~FOXFS_BACKREF_REV_MASK;
	flags |= (u64)rev << FOXFS_BACKREF_REV_SHIFT;
	foxfs_set_header_flags(eb, flags);
}

static inline int foxfs_is_leaf(const struct extent_buffer *eb)
{
	return foxfs_header_level(eb) == 0;
}

/* struct foxfs_root_item */
FOXFS_SETGET_FUNCS(disk_root_generation, struct foxfs_root_item, generation, 64);
FOXFS_SETGET_FUNCS(disk_root_refs, struct foxfs_root_item, refs, 32);
FOXFS_SETGET_FUNCS(disk_root_bytenr, struct foxfs_root_item, bytenr, 64);
FOXFS_SETGET_FUNCS(disk_root_level, struct foxfs_root_item, level, 8);

FOXFS_SETGET_STACK_FUNCS(root_generation, struct foxfs_root_item, generation, 64);
FOXFS_SETGET_STACK_FUNCS(root_bytenr, struct foxfs_root_item, bytenr, 64);
FOXFS_SETGET_STACK_FUNCS(root_drop_level, struct foxfs_root_item, drop_level, 8);
FOXFS_SETGET_STACK_FUNCS(root_level, struct foxfs_root_item, level, 8);
FOXFS_SETGET_STACK_FUNCS(root_dirid, struct foxfs_root_item, root_dirid, 64);
FOXFS_SETGET_STACK_FUNCS(root_refs, struct foxfs_root_item, refs, 32);
FOXFS_SETGET_STACK_FUNCS(root_flags, struct foxfs_root_item, flags, 64);
FOXFS_SETGET_STACK_FUNCS(root_used, struct foxfs_root_item, bytes_used, 64);
FOXFS_SETGET_STACK_FUNCS(root_limit, struct foxfs_root_item, byte_limit, 64);
FOXFS_SETGET_STACK_FUNCS(root_last_snapshot, struct foxfs_root_item,
			 last_snapshot, 64);
FOXFS_SETGET_STACK_FUNCS(root_generation_v2, struct foxfs_root_item,
			 generation_v2, 64);
FOXFS_SETGET_STACK_FUNCS(root_ctransid, struct foxfs_root_item, ctransid, 64);
FOXFS_SETGET_STACK_FUNCS(root_otransid, struct foxfs_root_item, otransid, 64);
FOXFS_SETGET_STACK_FUNCS(root_stransid, struct foxfs_root_item, stransid, 64);
FOXFS_SETGET_STACK_FUNCS(root_rtransid, struct foxfs_root_item, rtransid, 64);

/* struct foxfs_root_backup */
FOXFS_SETGET_STACK_FUNCS(backup_tree_root, struct foxfs_root_backup,
		   tree_root, 64);
FOXFS_SETGET_STACK_FUNCS(backup_tree_root_gen, struct foxfs_root_backup,
		   tree_root_gen, 64);
FOXFS_SETGET_STACK_FUNCS(backup_tree_root_level, struct foxfs_root_backup,
		   tree_root_level, 8);

FOXFS_SETGET_STACK_FUNCS(backup_chunk_root, struct foxfs_root_backup,
		   chunk_root, 64);
FOXFS_SETGET_STACK_FUNCS(backup_chunk_root_gen, struct foxfs_root_backup,
		   chunk_root_gen, 64);
FOXFS_SETGET_STACK_FUNCS(backup_chunk_root_level, struct foxfs_root_backup,
		   chunk_root_level, 8);

FOXFS_SETGET_STACK_FUNCS(backup_extent_root, struct foxfs_root_backup,
		   extent_root, 64);
FOXFS_SETGET_STACK_FUNCS(backup_extent_root_gen, struct foxfs_root_backup,
		   extent_root_gen, 64);
FOXFS_SETGET_STACK_FUNCS(backup_extent_root_level, struct foxfs_root_backup,
		   extent_root_level, 8);

FOXFS_SETGET_STACK_FUNCS(backup_fs_root, struct foxfs_root_backup,
		   fs_root, 64);
FOXFS_SETGET_STACK_FUNCS(backup_fs_root_gen, struct foxfs_root_backup,
		   fs_root_gen, 64);
FOXFS_SETGET_STACK_FUNCS(backup_fs_root_level, struct foxfs_root_backup,
		   fs_root_level, 8);

FOXFS_SETGET_STACK_FUNCS(backup_dev_root, struct foxfs_root_backup,
		   dev_root, 64);
FOXFS_SETGET_STACK_FUNCS(backup_dev_root_gen, struct foxfs_root_backup,
		   dev_root_gen, 64);
FOXFS_SETGET_STACK_FUNCS(backup_dev_root_level, struct foxfs_root_backup,
		   dev_root_level, 8);

FOXFS_SETGET_STACK_FUNCS(backup_csum_root, struct foxfs_root_backup,
		   csum_root, 64);
FOXFS_SETGET_STACK_FUNCS(backup_csum_root_gen, struct foxfs_root_backup,
		   csum_root_gen, 64);
FOXFS_SETGET_STACK_FUNCS(backup_csum_root_level, struct foxfs_root_backup,
		   csum_root_level, 8);
FOXFS_SETGET_STACK_FUNCS(backup_total_bytes, struct foxfs_root_backup,
		   total_bytes, 64);
FOXFS_SETGET_STACK_FUNCS(backup_bytes_used, struct foxfs_root_backup,
		   bytes_used, 64);
FOXFS_SETGET_STACK_FUNCS(backup_num_devices, struct foxfs_root_backup,
		   num_devices, 64);

/* struct foxfs_balance_item */
FOXFS_SETGET_FUNCS(balance_flags, struct foxfs_balance_item, flags, 64);

static inline void foxfs_balance_data(const struct extent_buffer *eb,
				      const struct foxfs_balance_item *bi,
				      struct foxfs_disk_balance_args *ba)
{
	read_eb_member(eb, bi, struct foxfs_balance_item, data, ba);
}

static inline void foxfs_set_balance_data(struct extent_buffer *eb,
					  struct foxfs_balance_item *bi,
					  const struct foxfs_disk_balance_args *ba)
{
	write_eb_member(eb, bi, struct foxfs_balance_item, data, ba);
}

static inline void foxfs_balance_meta(const struct extent_buffer *eb,
				      const struct foxfs_balance_item *bi,
				      struct foxfs_disk_balance_args *ba)
{
	read_eb_member(eb, bi, struct foxfs_balance_item, meta, ba);
}

static inline void foxfs_set_balance_meta(struct extent_buffer *eb,
					  struct foxfs_balance_item *bi,
					  const struct foxfs_disk_balance_args *ba)
{
	write_eb_member(eb, bi, struct foxfs_balance_item, meta, ba);
}

static inline void foxfs_balance_sys(const struct extent_buffer *eb,
				     const struct foxfs_balance_item *bi,
				     struct foxfs_disk_balance_args *ba)
{
	read_eb_member(eb, bi, struct foxfs_balance_item, sys, ba);
}

static inline void foxfs_set_balance_sys(struct extent_buffer *eb,
					 struct foxfs_balance_item *bi,
					 const struct foxfs_disk_balance_args *ba)
{
	write_eb_member(eb, bi, struct foxfs_balance_item, sys, ba);
}

/* struct foxfs_super_block */
FOXFS_SETGET_STACK_FUNCS(super_bytenr, struct foxfs_super_block, bytenr, 64);
FOXFS_SETGET_STACK_FUNCS(super_flags, struct foxfs_super_block, flags, 64);
FOXFS_SETGET_STACK_FUNCS(super_generation, struct foxfs_super_block,
			 generation, 64);
FOXFS_SETGET_STACK_FUNCS(super_root, struct foxfs_super_block, root, 64);
FOXFS_SETGET_STACK_FUNCS(super_sys_array_size,
			 struct foxfs_super_block, sys_chunk_array_size, 32);
FOXFS_SETGET_STACK_FUNCS(super_chunk_root_generation,
			 struct foxfs_super_block, chunk_root_generation, 64);
FOXFS_SETGET_STACK_FUNCS(super_root_level, struct foxfs_super_block,
			 root_level, 8);
FOXFS_SETGET_STACK_FUNCS(super_chunk_root, struct foxfs_super_block,
			 chunk_root, 64);
FOXFS_SETGET_STACK_FUNCS(super_chunk_root_level, struct foxfs_super_block,
			 chunk_root_level, 8);
FOXFS_SETGET_STACK_FUNCS(super_log_root, struct foxfs_super_block, log_root, 64);
FOXFS_SETGET_STACK_FUNCS(super_log_root_level, struct foxfs_super_block,
			 log_root_level, 8);
FOXFS_SETGET_STACK_FUNCS(super_total_bytes, struct foxfs_super_block,
			 total_bytes, 64);
FOXFS_SETGET_STACK_FUNCS(super_bytes_used, struct foxfs_super_block,
			 bytes_used, 64);
FOXFS_SETGET_STACK_FUNCS(super_sectorsize, struct foxfs_super_block,
			 sectorsize, 32);
FOXFS_SETGET_STACK_FUNCS(super_nodesize, struct foxfs_super_block,
			 nodesize, 32);
FOXFS_SETGET_STACK_FUNCS(super_stripesize, struct foxfs_super_block,
			 stripesize, 32);
FOXFS_SETGET_STACK_FUNCS(super_root_dir, struct foxfs_super_block,
			 root_dir_objectid, 64);
FOXFS_SETGET_STACK_FUNCS(super_num_devices, struct foxfs_super_block,
			 num_devices, 64);
FOXFS_SETGET_STACK_FUNCS(super_compat_flags, struct foxfs_super_block,
			 compat_flags, 64);
FOXFS_SETGET_STACK_FUNCS(super_compat_ro_flags, struct foxfs_super_block,
			 compat_ro_flags, 64);
FOXFS_SETGET_STACK_FUNCS(super_incompat_flags, struct foxfs_super_block,
			 incompat_flags, 64);
FOXFS_SETGET_STACK_FUNCS(super_csum_type, struct foxfs_super_block,
			 csum_type, 16);
FOXFS_SETGET_STACK_FUNCS(super_cache_generation, struct foxfs_super_block,
			 cache_generation, 64);
FOXFS_SETGET_STACK_FUNCS(super_magic, struct foxfs_super_block, magic, 64);
FOXFS_SETGET_STACK_FUNCS(super_uuid_tree_generation, struct foxfs_super_block,
			 uuid_tree_generation, 64);
FOXFS_SETGET_STACK_FUNCS(super_nr_global_roots, struct foxfs_super_block,
			 nr_global_roots, 64);
FOXFS_SETGET_STACK_FUNCS(super_remap_root, struct foxfs_super_block,
			 remap_root, 64);
FOXFS_SETGET_STACK_FUNCS(super_remap_root_generation, struct foxfs_super_block,
			 remap_root_generation, 64);
FOXFS_SETGET_STACK_FUNCS(super_remap_root_level, struct foxfs_super_block,
			 remap_root_level, 8);

/* struct foxfs_file_extent_item */
FOXFS_SETGET_STACK_FUNCS(stack_file_extent_type, struct foxfs_file_extent_item,
			 type, 8);
FOXFS_SETGET_STACK_FUNCS(stack_file_extent_disk_bytenr,
			 struct foxfs_file_extent_item, disk_bytenr, 64);
FOXFS_SETGET_STACK_FUNCS(stack_file_extent_offset,
			 struct foxfs_file_extent_item, offset, 64);
FOXFS_SETGET_STACK_FUNCS(stack_file_extent_generation,
			 struct foxfs_file_extent_item, generation, 64);
FOXFS_SETGET_STACK_FUNCS(stack_file_extent_num_bytes,
			 struct foxfs_file_extent_item, num_bytes, 64);
FOXFS_SETGET_STACK_FUNCS(stack_file_extent_ram_bytes,
			 struct foxfs_file_extent_item, ram_bytes, 64);
FOXFS_SETGET_STACK_FUNCS(stack_file_extent_disk_num_bytes,
			 struct foxfs_file_extent_item, disk_num_bytes, 64);
FOXFS_SETGET_STACK_FUNCS(stack_file_extent_compression,
			 struct foxfs_file_extent_item, compression, 8);


FOXFS_SETGET_FUNCS(file_extent_type, struct foxfs_file_extent_item, type, 8);
FOXFS_SETGET_FUNCS(file_extent_disk_bytenr, struct foxfs_file_extent_item,
		   disk_bytenr, 64);
FOXFS_SETGET_FUNCS(file_extent_generation, struct foxfs_file_extent_item,
		   generation, 64);
FOXFS_SETGET_FUNCS(file_extent_disk_num_bytes, struct foxfs_file_extent_item,
		   disk_num_bytes, 64);
FOXFS_SETGET_FUNCS(file_extent_offset, struct foxfs_file_extent_item,
		  offset, 64);
FOXFS_SETGET_FUNCS(file_extent_num_bytes, struct foxfs_file_extent_item,
		   num_bytes, 64);
FOXFS_SETGET_FUNCS(file_extent_ram_bytes, struct foxfs_file_extent_item,
		   ram_bytes, 64);
FOXFS_SETGET_FUNCS(file_extent_compression, struct foxfs_file_extent_item,
		   compression, 8);
FOXFS_SETGET_FUNCS(file_extent_encryption, struct foxfs_file_extent_item,
		   encryption, 8);
FOXFS_SETGET_FUNCS(file_extent_other_encoding, struct foxfs_file_extent_item,
		   other_encoding, 16);

/* foxfs_qgroup_status_item */
FOXFS_SETGET_FUNCS(qgroup_status_generation, struct foxfs_qgroup_status_item,
		   generation, 64);
FOXFS_SETGET_FUNCS(qgroup_status_version, struct foxfs_qgroup_status_item,
		   version, 64);
FOXFS_SETGET_FUNCS(qgroup_status_flags, struct foxfs_qgroup_status_item,
		   flags, 64);
FOXFS_SETGET_FUNCS(qgroup_status_rescan, struct foxfs_qgroup_status_item,
		   rescan, 64);
FOXFS_SETGET_FUNCS(qgroup_status_enable_gen, struct foxfs_qgroup_status_item,
		   enable_gen, 64);

/* foxfs_qgroup_info_item */
FOXFS_SETGET_FUNCS(qgroup_info_generation, struct foxfs_qgroup_info_item,
		   generation, 64);
FOXFS_SETGET_FUNCS(qgroup_info_rfer, struct foxfs_qgroup_info_item, rfer, 64);
FOXFS_SETGET_FUNCS(qgroup_info_rfer_cmpr, struct foxfs_qgroup_info_item,
		   rfer_cmpr, 64);
FOXFS_SETGET_FUNCS(qgroup_info_excl, struct foxfs_qgroup_info_item, excl, 64);
FOXFS_SETGET_FUNCS(qgroup_info_excl_cmpr, struct foxfs_qgroup_info_item,
		   excl_cmpr, 64);

FOXFS_SETGET_STACK_FUNCS(stack_qgroup_info_generation,
			 struct foxfs_qgroup_info_item, generation, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_info_rfer, struct foxfs_qgroup_info_item,
			 rfer, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_info_rfer_cmpr,
			 struct foxfs_qgroup_info_item, rfer_cmpr, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_info_excl, struct foxfs_qgroup_info_item,
			 excl, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_info_excl_cmpr,
			 struct foxfs_qgroup_info_item, excl_cmpr, 64);

/* foxfs_qgroup_limit_item */
FOXFS_SETGET_FUNCS(qgroup_limit_flags, struct foxfs_qgroup_limit_item, flags, 64);
FOXFS_SETGET_FUNCS(qgroup_limit_max_rfer, struct foxfs_qgroup_limit_item,
		   max_rfer, 64);
FOXFS_SETGET_FUNCS(qgroup_limit_max_excl, struct foxfs_qgroup_limit_item,
		   max_excl, 64);
FOXFS_SETGET_FUNCS(qgroup_limit_rsv_rfer, struct foxfs_qgroup_limit_item,
		   rsv_rfer, 64);
FOXFS_SETGET_FUNCS(qgroup_limit_rsv_excl, struct foxfs_qgroup_limit_item,
		   rsv_excl, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_limit_flags,
			 struct foxfs_qgroup_limit_item, flags, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_limit_max_rfer,
			 struct foxfs_qgroup_limit_item, max_rfer, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_limit_max_excl,
			 struct foxfs_qgroup_limit_item, max_excl, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_limit_rsv_rfer,
			 struct foxfs_qgroup_limit_item, rsv_rfer, 64);
FOXFS_SETGET_STACK_FUNCS(stack_qgroup_limit_rsv_excl,
			 struct foxfs_qgroup_limit_item, rsv_excl, 64);

/* foxfs_dev_replace_item */
FOXFS_SETGET_FUNCS(dev_replace_src_devid,
		   struct foxfs_dev_replace_item, src_devid, 64);
FOXFS_SETGET_FUNCS(dev_replace_cont_reading_from_srcdev_mode,
		   struct foxfs_dev_replace_item, cont_reading_from_srcdev_mode,
		   64);
FOXFS_SETGET_FUNCS(dev_replace_replace_state, struct foxfs_dev_replace_item,
		   replace_state, 64);
FOXFS_SETGET_FUNCS(dev_replace_time_started, struct foxfs_dev_replace_item,
		   time_started, 64);
FOXFS_SETGET_FUNCS(dev_replace_time_stopped, struct foxfs_dev_replace_item,
		   time_stopped, 64);
FOXFS_SETGET_FUNCS(dev_replace_num_write_errors, struct foxfs_dev_replace_item,
		   num_write_errors, 64);
FOXFS_SETGET_FUNCS(dev_replace_num_uncorrectable_read_errors,
		   struct foxfs_dev_replace_item, num_uncorrectable_read_errors,
		   64);
FOXFS_SETGET_FUNCS(dev_replace_cursor_left, struct foxfs_dev_replace_item,
		   cursor_left, 64);
FOXFS_SETGET_FUNCS(dev_replace_cursor_right, struct foxfs_dev_replace_item,
		   cursor_right, 64);

FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_src_devid,
			 struct foxfs_dev_replace_item, src_devid, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_cont_reading_from_srcdev_mode,
			 struct foxfs_dev_replace_item,
			 cont_reading_from_srcdev_mode, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_replace_state,
			 struct foxfs_dev_replace_item, replace_state, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_time_started,
			 struct foxfs_dev_replace_item, time_started, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_time_stopped,
			 struct foxfs_dev_replace_item, time_stopped, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_num_write_errors,
			 struct foxfs_dev_replace_item, num_write_errors, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_num_uncorrectable_read_errors,
			 struct foxfs_dev_replace_item,
			 num_uncorrectable_read_errors, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_cursor_left,
			 struct foxfs_dev_replace_item, cursor_left, 64);
FOXFS_SETGET_STACK_FUNCS(stack_dev_replace_cursor_right,
			 struct foxfs_dev_replace_item, cursor_right, 64);

/* foxfs_verity_descriptor_item */
FOXFS_SETGET_FUNCS(verity_descriptor_encryption, struct foxfs_verity_descriptor_item,
		   encryption, 8);
FOXFS_SETGET_FUNCS(verity_descriptor_size, struct foxfs_verity_descriptor_item,
		   size, 64);
FOXFS_SETGET_STACK_FUNCS(stack_verity_descriptor_encryption,
			 struct foxfs_verity_descriptor_item, encryption, 8);
FOXFS_SETGET_STACK_FUNCS(stack_verity_descriptor_size,
			 struct foxfs_verity_descriptor_item, size, 64);

FOXFS_SETGET_FUNCS(remap_address, struct foxfs_remap_item, address, 64);
FOXFS_SETGET_STACK_FUNCS(stack_remap_address, struct foxfs_remap_item,
			 address, 64);

/* Cast into the data area of the leaf. */
#define foxfs_item_ptr(leaf, slot, type)				\
	((type *)(foxfs_item_nr_offset(leaf, 0) + foxfs_item_offset(leaf, slot)))

#define foxfs_item_ptr_offset(leaf, slot)				\
	((unsigned long)(foxfs_item_nr_offset(leaf, 0) + foxfs_item_offset(leaf, slot)))

#endif
