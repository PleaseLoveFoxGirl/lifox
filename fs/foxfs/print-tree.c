// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#include "messages.h"
#include "ctree.h"
#include "disk-io.h"
#include "file-item.h"
#include "print-tree.h"
#include "accessors.h"
#include "tree-checker.h"
#include "volumes.h"
#include "raid-stripe-tree.h"

/*
 * Large enough buffer size for the stringification of any key type yet short
 * enough to use the stack and avoid allocations.
 */
#define KEY_TYPE_BUF_SIZE 32

struct root_name_map {
	u64 id;
	const char *name;
};

static const struct root_name_map root_map[] = {
	{ FOXFS_ROOT_TREE_OBJECTID,		"ROOT_TREE"		},
	{ FOXFS_EXTENT_TREE_OBJECTID,		"EXTENT_TREE"		},
	{ FOXFS_CHUNK_TREE_OBJECTID,		"CHUNK_TREE"		},
	{ FOXFS_DEV_TREE_OBJECTID,		"DEV_TREE"		},
	{ FOXFS_FS_TREE_OBJECTID,		"FS_TREE"		},
	{ FOXFS_CSUM_TREE_OBJECTID,		"CSUM_TREE"		},
	{ FOXFS_TREE_LOG_OBJECTID,		"TREE_LOG"		},
	{ FOXFS_QUOTA_TREE_OBJECTID,		"QUOTA_TREE"		},
	{ FOXFS_UUID_TREE_OBJECTID,		"UUID_TREE"		},
	{ FOXFS_FREE_SPACE_TREE_OBJECTID,	"FREE_SPACE_TREE"	},
	{ FOXFS_BLOCK_GROUP_TREE_OBJECTID,	"BLOCK_GROUP_TREE"	},
	{ FOXFS_DATA_RELOC_TREE_OBJECTID,	"DATA_RELOC_TREE"	},
	{ FOXFS_RAID_STRIPE_TREE_OBJECTID,	"RAID_STRIPE_TREE"	},
	{ FOXFS_REMAP_TREE_OBJECTID,		"REMAP_TREE"		},
};

const char *foxfs_root_name(const struct foxfs_key *key, char *buf)
{
	int i;

	if (key->objectid == FOXFS_TREE_RELOC_OBJECTID) {
		snprintf(buf, FOXFS_ROOT_NAME_BUF_LEN,
			 "TREE_RELOC offset=%llu", key->offset);
		return buf;
	}

	for (i = 0; i < ARRAY_SIZE(root_map); i++) {
		if (root_map[i].id == key->objectid)
			return root_map[i].name;
	}

	snprintf(buf, FOXFS_ROOT_NAME_BUF_LEN, "%llu", key->objectid);
	return buf;
}

static void print_chunk(const struct extent_buffer *eb, struct foxfs_chunk *chunk)
{
	int num_stripes = foxfs_chunk_num_stripes(eb, chunk);
	int i;
	pr_info("\t\tchunk length %llu owner %llu type %llu num_stripes %d\n",
	       foxfs_chunk_length(eb, chunk), foxfs_chunk_owner(eb, chunk),
	       foxfs_chunk_type(eb, chunk), num_stripes);
	for (i = 0 ; i < num_stripes ; i++) {
		pr_info("\t\t\tstripe %d devid %llu offset %llu\n", i,
		      foxfs_stripe_devid_nr(eb, chunk, i),
		      foxfs_stripe_offset_nr(eb, chunk, i));
	}
}
static void print_dev_item(const struct extent_buffer *eb,
			   struct foxfs_dev_item *dev_item)
{
	pr_info("\t\tdev item devid %llu total_bytes %llu bytes used %llu\n",
	       foxfs_device_id(eb, dev_item),
	       foxfs_device_total_bytes(eb, dev_item),
	       foxfs_device_bytes_used(eb, dev_item));
}
static void print_extent_data_ref(const struct extent_buffer *eb,
				  struct foxfs_extent_data_ref *ref)
{
	pr_cont("extent data backref root %llu objectid %llu offset %llu count %u\n",
	       foxfs_extent_data_ref_root(eb, ref),
	       foxfs_extent_data_ref_objectid(eb, ref),
	       foxfs_extent_data_ref_offset(eb, ref),
	       foxfs_extent_data_ref_count(eb, ref));
}

static void print_extent_owner_ref(const struct extent_buffer *eb,
				   const struct foxfs_extent_owner_ref *ref)
{
	ASSERT(foxfs_fs_incompat(eb->fs_info, SIMPLE_QUOTA));
	pr_cont("extent data owner root %llu\n", foxfs_extent_owner_ref_root_id(eb, ref));
}

static void print_extent_item(const struct extent_buffer *eb, int slot, int type)
{
	struct foxfs_extent_item *ei;
	struct foxfs_extent_inline_ref *iref;
	struct foxfs_extent_data_ref *dref;
	struct foxfs_shared_data_ref *sref;
	struct foxfs_extent_owner_ref *oref;
	struct foxfs_disk_key key;
	unsigned long end;
	unsigned long ptr;
	u32 item_size = foxfs_item_size(eb, slot);
	u64 flags;
	u64 offset;
	int ref_index = 0;

	if (unlikely(item_size < sizeof(*ei))) {
		foxfs_err(eb->fs_info,
			  "unexpected extent item size, has %u expect >= %zu",
			  item_size, sizeof(*ei));
		return;
	}

	ei = foxfs_item_ptr(eb, slot, struct foxfs_extent_item);
	flags = foxfs_extent_flags(eb, ei);

	pr_info("\t\textent refs %llu gen %llu flags %llu\n",
	       foxfs_extent_refs(eb, ei), foxfs_extent_generation(eb, ei),
	       flags);

	if ((type == FOXFS_EXTENT_ITEM_KEY) &&
	    flags & FOXFS_EXTENT_FLAG_TREE_BLOCK) {
		struct foxfs_tree_block_info *info;
		info = (struct foxfs_tree_block_info *)(ei + 1);
		foxfs_tree_block_key(eb, info, &key);
		pr_info("\t\ttree block key " FOXFS_KEY_FMT " level %d\n",
		       foxfs_disk_key_objectid(&key), key.type,
		       foxfs_disk_key_offset(&key),
		       foxfs_tree_block_level(eb, info));
		iref = (struct foxfs_extent_inline_ref *)(info + 1);
	} else {
		iref = (struct foxfs_extent_inline_ref *)(ei + 1);
	}

	ptr = (unsigned long)iref;
	end = (unsigned long)ei + item_size;
	while (ptr < end) {
		iref = (struct foxfs_extent_inline_ref *)ptr;
		type = foxfs_extent_inline_ref_type(eb, iref);
		offset = foxfs_extent_inline_ref_offset(eb, iref);
		pr_info("\t\tref#%d: ", ref_index++);
		switch (type) {
		case FOXFS_TREE_BLOCK_REF_KEY:
			pr_cont("tree block backref root %llu\n", offset);
			break;
		case FOXFS_SHARED_BLOCK_REF_KEY:
			pr_cont("shared block backref parent %llu\n", offset);
			/*
			 * offset is supposed to be a tree block which
			 * must be aligned to nodesize.
			 */
			if (!IS_ALIGNED(offset, eb->fs_info->sectorsize))
				pr_info(
			"\t\t\t(parent %llu not aligned to sectorsize %u)\n",
					offset, eb->fs_info->sectorsize);
			break;
		case FOXFS_EXTENT_DATA_REF_KEY:
			dref = (struct foxfs_extent_data_ref *)(&iref->offset);
			print_extent_data_ref(eb, dref);
			break;
		case FOXFS_SHARED_DATA_REF_KEY:
			sref = (struct foxfs_shared_data_ref *)(iref + 1);
			pr_cont("shared data backref parent %llu count %u\n",
			       offset, foxfs_shared_data_ref_count(eb, sref));
			/*
			 * Offset is supposed to be a tree block which must be
			 * aligned to sectorsize.
			 */
			if (!IS_ALIGNED(offset, eb->fs_info->sectorsize))
				pr_info(
			"\t\t\t(parent %llu not aligned to sectorsize %u)\n",
				     offset, eb->fs_info->sectorsize);
			break;
		case FOXFS_EXTENT_OWNER_REF_KEY:
			oref = (struct foxfs_extent_owner_ref *)(&iref->offset);
			print_extent_owner_ref(eb, oref);
			break;
		default:
			pr_cont("(extent %llu has INVALID ref type %d)\n",
				  eb->start, type);
			return;
		}
		ptr += foxfs_extent_inline_ref_size(type);
	}
	WARN_ON(ptr > end);
}

static void print_uuid_item(const struct extent_buffer *l, unsigned long offset,
			    u32 item_size)
{
	if (!IS_ALIGNED(item_size, sizeof(u64))) {
		foxfs_warn(l->fs_info, "uuid item with illegal size %lu",
			(unsigned long)item_size);
		return;
	}
	while (item_size) {
		__le64 subvol_id;

		read_extent_buffer(l, &subvol_id, offset, sizeof(subvol_id));
		pr_info("\t\tsubvol_id %llu\n", le64_to_cpu(subvol_id));
		item_size -= sizeof(u64);
		offset += sizeof(u64);
	}
}

static void print_raid_stripe_key(const struct extent_buffer *eb, u32 item_size,
				  struct foxfs_stripe_extent *stripe)
{
	const int num_stripes = foxfs_num_raid_stripes(item_size);

	for (int i = 0; i < num_stripes; i++)
		pr_info("\t\t\tstride %d devid %llu physical %llu\n",
			i, foxfs_raid_stride_devid(eb, &stripe->strides[i]),
			foxfs_raid_stride_physical(eb, &stripe->strides[i]));
}

/*
 * Helper to output refs and locking status of extent buffer.  Useful to debug
 * race condition related problems.
 */
static void print_eb_refs_lock(const struct extent_buffer *eb)
{
#ifdef CONFIG_FOXFS_DEBUG
	foxfs_info(eb->fs_info, "refs %u lock_owner %u current %u",
		   refcount_read(&eb->refs), eb->lock_owner, current->pid);
#endif
}

static void print_timespec(const struct extent_buffer *eb,
			   struct foxfs_timespec *timespec,
			   const char *prefix, const char *suffix)
{
	const u64 secs = foxfs_timespec_sec(eb, timespec);
	const u32 nsecs = foxfs_timespec_nsec(eb, timespec);

	pr_info("%s%llu.%u%s", prefix, secs, nsecs, suffix);
}

static void print_inode_item(const struct extent_buffer *eb, int i)
{
	struct foxfs_inode_item *ii = foxfs_item_ptr(eb, i, struct foxfs_inode_item);

	pr_info("\t\tinode generation %llu transid %llu size %llu nbytes %llu\n",
		foxfs_inode_generation(eb, ii), foxfs_inode_transid(eb, ii),
		foxfs_inode_size(eb, ii), foxfs_inode_nbytes(eb, ii));
	pr_info("\t\tblock group %llu mode %o links %u uid %u gid %u\n",
		foxfs_inode_block_group(eb, ii), foxfs_inode_mode(eb, ii),
		foxfs_inode_nlink(eb, ii), foxfs_inode_uid(eb, ii),
		foxfs_inode_gid(eb, ii));
	pr_info("\t\trdev %llu sequence %llu flags 0x%llx\n",
		foxfs_inode_rdev(eb, ii), foxfs_inode_sequence(eb, ii),
		foxfs_inode_flags(eb, ii));
	print_timespec(eb, &ii->atime, "\t\tatime ", "\n");
	print_timespec(eb, &ii->ctime, "\t\tctime ", "\n");
	print_timespec(eb, &ii->mtime, "\t\tmtime ", "\n");
	print_timespec(eb, &ii->otime, "\t\totime ", "\n");
}

static void print_dir_item(const struct extent_buffer *eb, int i)
{
	const u32 size = foxfs_item_size(eb, i);
	struct foxfs_dir_item *di = foxfs_item_ptr(eb, i, struct foxfs_dir_item);
	u32 cur = 0;

	while (cur < size) {
		const u32 name_len = foxfs_dir_name_len(eb, di);
		const u32 data_len = foxfs_dir_data_len(eb, di);
		const u32 len = sizeof(*di) + name_len + data_len;
		struct foxfs_key location;

		foxfs_dir_item_key_to_cpu(eb, di, &location);
		pr_info("\t\tlocation key " FOXFS_KEY_FMT " type %d\n",
			FOXFS_KEY_FMT_VALUE(&location), foxfs_dir_ftype(eb, di));
		pr_info("\t\ttransid %llu data_len %u name_len %u\n",
			foxfs_dir_transid(eb, di), data_len, name_len);
		di = (struct foxfs_dir_item *)((char *)di + len);
		cur += len;
	}
}

static void print_inode_ref_item(const struct extent_buffer *eb, int i)
{
	const u32 size = foxfs_item_size(eb, i);
	struct foxfs_inode_ref *ref = foxfs_item_ptr(eb, i, struct foxfs_inode_ref);
	u32 cur = 0;

	while (cur < size) {
		const u64 index = foxfs_inode_ref_index(eb, ref);
		const u32 name_len = foxfs_inode_ref_name_len(eb, ref);
		const u32 len = sizeof(*ref) + name_len;

		pr_info("\t\tindex %llu name_len %u\n", index, name_len);
		ref = (struct foxfs_inode_ref *)((char *)ref + len);
		cur += len;
	}
}

static void print_inode_extref_item(const struct extent_buffer *eb, int i)
{
	const u32 size = foxfs_item_size(eb, i);
	struct foxfs_inode_extref *extref;
	u32 cur = 0;

	extref = foxfs_item_ptr(eb, i, struct foxfs_inode_extref);
	while (cur < size) {
		const u64 index = foxfs_inode_extref_index(eb, extref);
		const u32 name_len = foxfs_inode_extref_name_len(eb, extref);
		const u64 parent = foxfs_inode_extref_parent(eb, extref);
		const u32 len = sizeof(*extref) + name_len;

		pr_info("\t\tindex %llu parent %llu name_len %u\n",
			index, parent, name_len);
		extref = (struct foxfs_inode_extref *)((char *)extref + len);
		cur += len;
	}
}

static void print_dir_log_index_item(const struct extent_buffer *eb, int i)
{
	struct foxfs_dir_log_item *dlog;

	dlog = foxfs_item_ptr(eb, i, struct foxfs_dir_log_item);
	pr_info("\t\tdir log end %llu\n", foxfs_dir_log_end(eb, dlog));
}

static void print_extent_csum(const struct extent_buffer *eb, int i)
{
	const struct foxfs_fs_info *fs_info = eb->fs_info;
	const u32 size = foxfs_item_size(eb, i);
	const u32 csum_bytes = (size / fs_info->csum_size) * fs_info->sectorsize;
	struct foxfs_key key;

	foxfs_item_key_to_cpu(eb, &key, i);
	pr_info("\t\trange start %llu end %llu length %u\n",
		key.offset, key.offset + csum_bytes, csum_bytes);
}

static void print_file_extent_item(const struct extent_buffer *eb, int i)
{
	struct foxfs_file_extent_item *fi;

	fi = foxfs_item_ptr(eb, i, struct foxfs_file_extent_item);
	pr_info("\t\tgeneration %llu type %hhu\n",
		foxfs_file_extent_generation(eb, fi),
		foxfs_file_extent_type(eb, fi));

	if (foxfs_file_extent_type(eb, fi) == FOXFS_FILE_EXTENT_INLINE) {
		pr_info("\t\tinline extent data size %u ram_bytes %llu compression %hhu\n",
			foxfs_file_extent_inline_item_len(eb, i),
			foxfs_file_extent_ram_bytes(eb, fi),
			foxfs_file_extent_compression(eb, fi));
		return;
	}

	pr_info("\t\textent data disk bytenr %llu nr %llu\n",
		foxfs_file_extent_disk_bytenr(eb, fi),
		foxfs_file_extent_disk_num_bytes(eb, fi));
	pr_info("\t\textent data offset %llu nr %llu ram %llu\n",
		foxfs_file_extent_offset(eb, fi),
		foxfs_file_extent_num_bytes(eb, fi),
		foxfs_file_extent_ram_bytes(eb, fi));
	pr_info("\t\textent compression %hhu\n",
		foxfs_file_extent_compression(eb, fi));
}

static void key_type_string(const struct foxfs_key *key, char *buf, int buf_size)
{
	static const char *key_to_str[256] = {
		[FOXFS_INODE_ITEM_KEY]			= "INODE_ITEM",
		[FOXFS_INODE_REF_KEY]			= "INODE_REF",
		[FOXFS_INODE_EXTREF_KEY]		= "INODE_EXTREF",
		[FOXFS_DIR_ITEM_KEY]			= "DIR_ITEM",
		[FOXFS_DIR_INDEX_KEY]			= "DIR_INDEX",
		[FOXFS_DIR_LOG_ITEM_KEY]		= "DIR_LOG_ITEM",
		[FOXFS_DIR_LOG_INDEX_KEY]		= "DIR_LOG_INDEX",
		[FOXFS_XATTR_ITEM_KEY]			= "XATTR_ITEM",
		[FOXFS_VERITY_DESC_ITEM_KEY]		= "VERITY_DESC_ITEM",
		[FOXFS_VERITY_MERKLE_ITEM_KEY]		= "VERITY_MERKLE_ITEM",
		[FOXFS_ORPHAN_ITEM_KEY]			= "ORPHAN_ITEM",
		[FOXFS_ROOT_ITEM_KEY]			= "ROOT_ITEM",
		[FOXFS_ROOT_REF_KEY]			= "ROOT_REF",
		[FOXFS_ROOT_BACKREF_KEY]		= "ROOT_BACKREF",
		[FOXFS_EXTENT_ITEM_KEY]			= "EXTENT_ITEM",
		[FOXFS_METADATA_ITEM_KEY]		= "METADATA_ITEM",
		[FOXFS_TREE_BLOCK_REF_KEY]		= "TREE_BLOCK_REF",
		[FOXFS_SHARED_BLOCK_REF_KEY]		= "SHARED_BLOCK_REF",
		[FOXFS_EXTENT_DATA_REF_KEY]		= "EXTENT_DATA_REF",
		[FOXFS_SHARED_DATA_REF_KEY]		= "SHARED_DATA_REF",
		[FOXFS_EXTENT_OWNER_REF_KEY]		= "EXTENT_OWNER_REF",
		[FOXFS_EXTENT_CSUM_KEY]			= "EXTENT_CSUM",
		[FOXFS_EXTENT_DATA_KEY]			= "EXTENT_DATA",
		[FOXFS_BLOCK_GROUP_ITEM_KEY]		= "BLOCK_GROUP_ITEM",
		[FOXFS_FREE_SPACE_INFO_KEY]		= "FREE_SPACE_INFO",
		[FOXFS_FREE_SPACE_EXTENT_KEY]		= "FREE_SPACE_EXTENT",
		[FOXFS_FREE_SPACE_BITMAP_KEY]		= "FREE_SPACE_BITMAP",
		[FOXFS_CHUNK_ITEM_KEY]			= "CHUNK_ITEM",
		[FOXFS_DEV_ITEM_KEY]			= "DEV_ITEM",
		[FOXFS_DEV_EXTENT_KEY]			= "DEV_EXTENT",
		[FOXFS_TEMPORARY_ITEM_KEY]		= "TEMPORARY_ITEM",
		[FOXFS_DEV_REPLACE_KEY]			= "DEV_REPLACE",
		[FOXFS_STRING_ITEM_KEY]			= "STRING_ITEM",
		[FOXFS_QGROUP_STATUS_KEY]		= "QGROUP_STATUS",
		[FOXFS_QGROUP_RELATION_KEY]		= "QGROUP_RELATION",
		[FOXFS_QGROUP_INFO_KEY]			= "QGROUP_INFO",
		[FOXFS_QGROUP_LIMIT_KEY]		= "QGROUP_LIMIT",
		[FOXFS_PERSISTENT_ITEM_KEY]		= "PERSISTENT_ITEM",
		[FOXFS_UUID_KEY_SUBVOL]			= "UUID_KEY_SUBVOL",
		[FOXFS_UUID_KEY_RECEIVED_SUBVOL]	= "UUID_KEY_RECEIVED_SUBVOL",
		[FOXFS_RAID_STRIPE_KEY]			= "RAID_STRIPE",
		[FOXFS_IDENTITY_REMAP_KEY]		= "IDENTITY_REMAP",
		[FOXFS_REMAP_KEY]			= "REMAP",
		[FOXFS_REMAP_BACKREF_KEY]		= "REMAP_BACKREF",
	};

	if (key->type == 0 && key->objectid == FOXFS_FREE_SPACE_OBJECTID)
		scnprintf(buf, buf_size, "UNTYPED");
	else if (key_to_str[key->type])
		scnprintf(buf, buf_size, "%s", key_to_str[key->type]);
	else
		scnprintf(buf, buf_size, "UNKNOWN.%d", key->type);
}

void foxfs_print_leaf(const struct extent_buffer *l)
{
	struct foxfs_fs_info *fs_info;
	int i;
	u32 type, nr;
	struct foxfs_root_item *ri;
	struct foxfs_block_group_item *bi;
	struct foxfs_extent_data_ref *dref;
	struct foxfs_shared_data_ref *sref;
	struct foxfs_dev_extent *dev_extent;
	struct foxfs_remap_item *remap;
	struct foxfs_key key;

	if (!l)
		return;

	fs_info = l->fs_info;
	nr = foxfs_header_nritems(l);

	foxfs_info(fs_info,
		   "leaf %llu gen %llu total ptrs %d free space %d owner %lld",
		   foxfs_header_bytenr(l), foxfs_header_generation(l), nr,
		   foxfs_leaf_free_space(l), (s64)foxfs_header_owner(l));
	print_eb_refs_lock(l);
	for (i = 0 ; i < nr ; i++) {
		char key_buf[KEY_TYPE_BUF_SIZE];

		foxfs_item_key_to_cpu(l, &key, i);
		type = key.type;
		key_type_string(&key, key_buf, KEY_TYPE_BUF_SIZE);

		pr_info("\titem %d key (%llu %s %llu) itemoff %d itemsize %d\n",
			i, key.objectid, key_buf, key.offset,
			foxfs_item_offset(l, i), foxfs_item_size(l, i));
		switch (type) {
		case FOXFS_INODE_ITEM_KEY:
			print_inode_item(l, i);
			break;
		case FOXFS_INODE_REF_KEY:
			print_inode_ref_item(l, i);
			break;
		case FOXFS_INODE_EXTREF_KEY:
			print_inode_extref_item(l, i);
			break;
		case FOXFS_DIR_ITEM_KEY:
		case FOXFS_DIR_INDEX_KEY:
		case FOXFS_XATTR_ITEM_KEY:
			print_dir_item(l, i);
			break;
		case FOXFS_DIR_LOG_INDEX_KEY:
			print_dir_log_index_item(l, i);
			break;
		case FOXFS_EXTENT_CSUM_KEY:
			print_extent_csum(l, i);
			break;
		case FOXFS_ROOT_ITEM_KEY:
			ri = foxfs_item_ptr(l, i, struct foxfs_root_item);
			pr_info("\t\troot data bytenr %llu refs %u\n",
				foxfs_disk_root_bytenr(l, ri),
				foxfs_disk_root_refs(l, ri));
			break;
		case FOXFS_EXTENT_ITEM_KEY:
		case FOXFS_METADATA_ITEM_KEY:
			print_extent_item(l, i, type);
			break;
		case FOXFS_TREE_BLOCK_REF_KEY:
			pr_info("\t\ttree block backref\n");
			break;
		case FOXFS_SHARED_BLOCK_REF_KEY:
			pr_info("\t\tshared block backref\n");
			break;
		case FOXFS_EXTENT_DATA_REF_KEY:
			dref = foxfs_item_ptr(l, i,
					      struct foxfs_extent_data_ref);
			print_extent_data_ref(l, dref);
			break;
		case FOXFS_SHARED_DATA_REF_KEY:
			sref = foxfs_item_ptr(l, i,
					      struct foxfs_shared_data_ref);
			pr_info("\t\tshared data backref count %u\n",
			       foxfs_shared_data_ref_count(l, sref));
			break;
		case FOXFS_EXTENT_DATA_KEY:
			print_file_extent_item(l, i);
			break;
		case FOXFS_BLOCK_GROUP_ITEM_KEY:
			bi = foxfs_item_ptr(l, i,
					    struct foxfs_block_group_item);
			pr_info(
		   "\t\tblock group used %llu chunk_objectid %llu flags %llu\n",
				foxfs_block_group_used(l, bi),
				foxfs_block_group_chunk_objectid(l, bi),
				foxfs_block_group_flags(l, bi));
			break;
		case FOXFS_CHUNK_ITEM_KEY:
			print_chunk(l, foxfs_item_ptr(l, i,
						      struct foxfs_chunk));
			break;
		case FOXFS_DEV_ITEM_KEY:
			print_dev_item(l, foxfs_item_ptr(l, i,
					struct foxfs_dev_item));
			break;
		case FOXFS_DEV_EXTENT_KEY:
			dev_extent = foxfs_item_ptr(l, i,
						    struct foxfs_dev_extent);
			pr_info("\t\tdev extent chunk_tree %llu\n\t\tchunk objectid %llu chunk offset %llu length %llu\n",
			       foxfs_dev_extent_chunk_tree(l, dev_extent),
			       foxfs_dev_extent_chunk_objectid(l, dev_extent),
			       foxfs_dev_extent_chunk_offset(l, dev_extent),
			       foxfs_dev_extent_length(l, dev_extent));
			break;
		case FOXFS_PERSISTENT_ITEM_KEY:
			pr_info("\t\tpersistent item objectid %llu offset %llu\n",
					key.objectid, key.offset);
			switch (key.objectid) {
			case FOXFS_DEV_STATS_OBJECTID:
				pr_info("\t\tdevice stats\n");
				break;
			default:
				pr_info("\t\tunknown persistent item\n");
			}
			break;
		case FOXFS_TEMPORARY_ITEM_KEY:
			pr_info("\t\ttemporary item objectid %llu offset %llu\n",
					key.objectid, key.offset);
			switch (key.objectid) {
			case FOXFS_BALANCE_OBJECTID:
				pr_info("\t\tbalance status\n");
				break;
			default:
				pr_info("\t\tunknown temporary item\n");
			}
			break;
		case FOXFS_DEV_REPLACE_KEY:
			pr_info("\t\tdev replace\n");
			break;
		case FOXFS_UUID_KEY_SUBVOL:
		case FOXFS_UUID_KEY_RECEIVED_SUBVOL:
			print_uuid_item(l, foxfs_item_ptr_offset(l, i),
					foxfs_item_size(l, i));
			break;
		case FOXFS_RAID_STRIPE_KEY:
			print_raid_stripe_key(l, foxfs_item_size(l, i),
				foxfs_item_ptr(l, i, struct foxfs_stripe_extent));
			break;
		case FOXFS_REMAP_KEY:
		case FOXFS_REMAP_BACKREF_KEY:
			remap = foxfs_item_ptr(l, i, struct foxfs_remap_item);
			pr_info("\t\taddress %llu\n", foxfs_remap_address(l, remap));
			break;
		}
	}
}

void foxfs_print_tree(const struct extent_buffer *c, bool follow)
{
	struct foxfs_fs_info *fs_info;
	int i; u32 nr;
	struct foxfs_key key;
	int level;

	if (!c)
		return;
	fs_info = c->fs_info;
	nr = foxfs_header_nritems(c);
	level = foxfs_header_level(c);
	if (level == 0) {
		foxfs_print_leaf(c);
		return;
	}
	foxfs_info(fs_info,
		   "node %llu level %d gen %llu total ptrs %d free spc %u owner %lld",
		   foxfs_header_bytenr(c), level, foxfs_header_generation(c),
		   nr, (u32)FOXFS_NODEPTRS_PER_BLOCK(fs_info) - nr,
		   (s64)foxfs_header_owner(c));
	print_eb_refs_lock(c);
	for (i = 0; i < nr; i++) {
		foxfs_node_key_to_cpu(c, &key, i);
		pr_info("\tkey %d " FOXFS_KEY_FMT " block %llu gen %llu\n",
			i, FOXFS_KEY_FMT_VALUE(&key), foxfs_node_blockptr(c, i),
			foxfs_node_ptr_generation(c, i));
	}
	if (!follow)
		return;
	for (i = 0; i < nr; i++) {
		struct foxfs_tree_parent_check check = {
			.level = level - 1,
			.transid = foxfs_node_ptr_generation(c, i),
			.owner_root = foxfs_header_owner(c),
			.has_first_key = true
		};
		struct extent_buffer *next;

		foxfs_node_key_to_cpu(c, &check.first_key, i);
		next = read_tree_block(fs_info, foxfs_node_blockptr(c, i), &check);
		if (IS_ERR(next))
			continue;

		if (foxfs_is_leaf(next) &&
		   level != 1)
			BUG();
		if (foxfs_header_level(next) !=
		       level - 1)
			BUG();
		foxfs_print_tree(next, follow);
		free_extent_buffer(next);
	}
}
