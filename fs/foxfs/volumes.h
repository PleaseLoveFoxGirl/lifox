/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 */

#ifndef FOXFS_VOLUMES_H
#define FOXFS_VOLUMES_H

#include <linux/blk_types.h>
#include <linux/blkdev.h>
#include <linux/sizes.h>
#include <linux/atomic.h>
#include <linux/sort.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/log2.h>
#include <linux/kobject.h>
#include <linux/refcount.h>
#include <linux/completion.h>
#include <linux/rbtree.h>
#include <uapi/linux/foxfs.h>
#include <uapi/linux/foxfs_tree.h>
#include "messages.h"
#include "extent-io-tree.h"
#include "fs.h"

struct foxfs_block_group;
struct foxfs_trans_handle;
struct foxfs_transaction;
struct foxfs_zoned_device_info;
struct foxfs_space_info;

#define FOXFS_MAX_DATA_CHUNK_SIZE	(10ULL * SZ_1G)

/*
 * Arbitrary maximum size of one discard request to limit potentially long time
 * spent in blkdev_issue_discard().
 */
#define FOXFS_MAX_DISCARD_CHUNK_SIZE	(SZ_1G)

extern struct mutex uuid_mutex;

#define FOXFS_STRIPE_LEN		SZ_64K
#define FOXFS_STRIPE_LEN_SHIFT		(16)
#define FOXFS_STRIPE_LEN_MASK		(FOXFS_STRIPE_LEN - 1)

static_assert(ilog2(FOXFS_STRIPE_LEN) == FOXFS_STRIPE_LEN_SHIFT);

/* Used by sanity check for foxfs_raid_types. */
#define const_ffs(n) (__builtin_ctzll(n) + 1)

/*
 * The conversion from FOXFS_BLOCK_GROUP_* bits to foxfs_raid_type requires
 * RAID0 always to be the lowest profile bit.
 * Although it's part of on-disk format and should never change, do extra
 * compile-time sanity checks.
 */
static_assert(const_ffs(FOXFS_BLOCK_GROUP_RAID0) <
	      const_ffs(FOXFS_BLOCK_GROUP_PROFILE_MASK & ~FOXFS_BLOCK_GROUP_RAID0));

/* ilog2() can handle both constants and variables */
#define FOXFS_BG_FLAG_TO_INDEX(profile)					\
	ilog2((profile) >> (ilog2(FOXFS_BLOCK_GROUP_RAID0) - 1))

enum foxfs_raid_types {
	/* SINGLE is the special one as it doesn't have on-disk bit. */
	FOXFS_RAID_SINGLE  = 0,

	FOXFS_RAID_RAID0   = FOXFS_BG_FLAG_TO_INDEX(FOXFS_BLOCK_GROUP_RAID0),
	FOXFS_RAID_RAID1   = FOXFS_BG_FLAG_TO_INDEX(FOXFS_BLOCK_GROUP_RAID1),
	FOXFS_RAID_DUP	   = FOXFS_BG_FLAG_TO_INDEX(FOXFS_BLOCK_GROUP_DUP),
	FOXFS_RAID_RAID10  = FOXFS_BG_FLAG_TO_INDEX(FOXFS_BLOCK_GROUP_RAID10),
	FOXFS_RAID_RAID5   = FOXFS_BG_FLAG_TO_INDEX(FOXFS_BLOCK_GROUP_RAID5),
	FOXFS_RAID_RAID6   = FOXFS_BG_FLAG_TO_INDEX(FOXFS_BLOCK_GROUP_RAID6),
	FOXFS_RAID_RAID1C3 = FOXFS_BG_FLAG_TO_INDEX(FOXFS_BLOCK_GROUP_RAID1C3),
	FOXFS_RAID_RAID1C4 = FOXFS_BG_FLAG_TO_INDEX(FOXFS_BLOCK_GROUP_RAID1C4),

	FOXFS_NR_RAID_TYPES
};

static_assert(FOXFS_RAID_RAID0 == 1);
static_assert(FOXFS_RAID_RAID1 == 2);
static_assert(FOXFS_RAID_DUP == 3);
static_assert(FOXFS_RAID_RAID10 == 4);
static_assert(FOXFS_RAID_RAID5 == 5);
static_assert(FOXFS_RAID_RAID6 == 6);
static_assert(FOXFS_RAID_RAID1C3 == 7);
static_assert(FOXFS_RAID_RAID1C4 == 8);

/*
 * Use sequence counter to get consistent device stat data on
 * 32-bit processors.
 */
#if BITS_PER_LONG==32 && defined(CONFIG_SMP)
#include <linux/seqlock.h>
#define __FOXFS_NEED_DEVICE_DATA_ORDERED
#define foxfs_device_data_ordered_init(device)	\
	seqcount_init(&device->data_seqcount)
#else
#define foxfs_device_data_ordered_init(device) do { } while (0)
#endif

#define FOXFS_DEV_STATE_WRITEABLE	(0)
#define FOXFS_DEV_STATE_IN_FS_METADATA	(1)
#define FOXFS_DEV_STATE_MISSING		(2)
#define FOXFS_DEV_STATE_REPLACE_TGT	(3)
#define FOXFS_DEV_STATE_FLUSH_SENT	(4)
#define FOXFS_DEV_STATE_NO_READA	(5)
#define FOXFS_DEV_STATE_FLUSH_FAILED	(6)

/* Set when the device item is found in chunk tree, used to catch unexpected registered device. */
#define FOXFS_DEV_STATE_ITEM_FOUND	(7)

/* Special value encoding failure to write primary super block. */
#define FOXFS_SUPER_PRIMARY_WRITE_ERROR		(INT_MAX / 2)

struct foxfs_fs_devices;

struct foxfs_device {
	struct list_head dev_list; /* device_list_mutex */
	struct list_head dev_alloc_list; /* chunk mutex */
	struct list_head post_commit_list; /* chunk mutex */
	struct foxfs_fs_devices *fs_devices;
	struct foxfs_fs_info *fs_info;

	/* Device path or NULL if missing. */
	const char __rcu *name;

	u64 generation;

	struct file *bdev_file;
	struct block_device *bdev;

	struct foxfs_zoned_device_info *zone_info;

	unsigned long dev_state;

#ifdef __FOXFS_NEED_DEVICE_DATA_ORDERED
	seqcount_t data_seqcount;
#endif

	/* the internal foxfs device id */
	u64 devid;

	/* size of the device in memory */
	u64 total_bytes;

	/* size of the device on disk */
	u64 disk_total_bytes;

	/* bytes used */
	u64 bytes_used;

	/* optimal io alignment for this device */
	u32 io_align;

	/* optimal io width for this device */
	u32 io_width;
	/* type and info about this device */
	u64 type;

	/*
	 * Counter of super block write errors, values larger than
	 * FOXFS_SUPER_PRIMARY_WRITE_ERROR encode primary super block write failure.
	 */
	atomic_t sb_write_errors;

	/* minimal io size for this device */
	u32 sector_size;

	/* physical drive uuid (or lvm uuid) */
	u8 uuid[FOXFS_UUID_SIZE];

	/*
	 * size of the device on the current transaction
	 *
	 * This variant is update when committing the transaction,
	 * and protected by chunk mutex
	 */
	u64 commit_total_bytes;

	/* bytes used on the current transaction */
	u64 commit_bytes_used;

	/* Bio used for flushing device barriers */
	struct bio flush_bio;
	struct completion flush_wait;

	/* per-device scrub information */
	struct scrub_ctx *scrub_ctx;

	/* disk I/O failure stats. For detailed description refer to
	 * enum foxfs_dev_stat_values in ioctl.h */
	int dev_stats_valid;

	/* Counter to record the change of device stats */
	atomic_t dev_stats_ccnt;
	atomic_t dev_stat_values[FOXFS_DEV_STAT_VALUES_MAX];

	/*
	 * Device's major-minor number. Must be set even if the device is not
	 * opened (bdev == NULL), unless the device is missing.
	 */
	dev_t devt;

	struct extent_io_tree alloc_state;

	struct completion kobj_unregister;
	/* For sysfs/FSID/devinfo/devid/ */
	struct kobject devid_kobj;

	/* Bandwidth limit for scrub, in bytes */
	u64 scrub_speed_max;

	/*
	 * A temporary number of allocated space during per-profile
	 * available space calculation.
	 */
	u64 per_profile_allocated;
};

/*
 * Block group or device which contains an active swapfile. Used for preventing
 * unsafe operations while a swapfile is active.
 *
 * These are sorted on (ptr, inode) (note that a block group or device can
 * contain more than one swapfile). We compare the pointer values because we
 * don't actually care what the object is, we just need a quick check whether
 * the object exists in the rbtree.
 */
struct foxfs_swapfile_pin {
	struct rb_node node;
	void *ptr;
	struct inode *inode;
	/*
	 * If true, ptr points to a struct foxfs_block_group. Otherwise, ptr
	 * points to a struct foxfs_device.
	 */
	bool is_block_group;
	/*
	 * Only used when 'is_block_group' is true and it is the number of
	 * extents used by a swapfile for this block group ('ptr' field).
	 */
	int bg_extent_count;
};

/*
 * If we read those variants at the context of their own lock, we needn't
 * use the following helpers, reading them directly is safe.
 */
#if BITS_PER_LONG==32 && defined(CONFIG_SMP)
#define FOXFS_DEVICE_GETSET_FUNCS(name)					\
static inline u64							\
foxfs_device_get_##name(const struct foxfs_device *dev)			\
{									\
	u64 size;							\
	unsigned int seq;						\
									\
	do {								\
		seq = read_seqcount_begin(&dev->data_seqcount);		\
		size = dev->name;					\
	} while (read_seqcount_retry(&dev->data_seqcount, seq));	\
	return size;							\
}									\
									\
static inline void							\
foxfs_device_set_##name(struct foxfs_device *dev, u64 size)		\
{									\
	preempt_disable();						\
	write_seqcount_begin(&dev->data_seqcount);			\
	dev->name = size;						\
	write_seqcount_end(&dev->data_seqcount);			\
	preempt_enable();						\
}
#elif BITS_PER_LONG==32 && defined(CONFIG_PREEMPTION)
#define FOXFS_DEVICE_GETSET_FUNCS(name)					\
static inline u64							\
foxfs_device_get_##name(const struct foxfs_device *dev)			\
{									\
	u64 size;							\
									\
	preempt_disable();						\
	size = dev->name;						\
	preempt_enable();						\
	return size;							\
}									\
									\
static inline void							\
foxfs_device_set_##name(struct foxfs_device *dev, u64 size)		\
{									\
	preempt_disable();						\
	dev->name = size;						\
	preempt_enable();						\
}
#else
#define FOXFS_DEVICE_GETSET_FUNCS(name)					\
static inline u64							\
foxfs_device_get_##name(const struct foxfs_device *dev)			\
{									\
	return dev->name;						\
}									\
									\
static inline void							\
foxfs_device_set_##name(struct foxfs_device *dev, u64 size)		\
{									\
	dev->name = size;						\
}
#endif

FOXFS_DEVICE_GETSET_FUNCS(total_bytes);
FOXFS_DEVICE_GETSET_FUNCS(disk_total_bytes);
FOXFS_DEVICE_GETSET_FUNCS(bytes_used);

enum foxfs_chunk_allocation_policy {
	FOXFS_CHUNK_ALLOC_REGULAR,
	FOXFS_CHUNK_ALLOC_ZONED,
};

#define FOXFS_DEFAULT_RR_MIN_CONTIG_READ	(SZ_256K)
/* Keep in sync with raid_attr table, current maximum is RAID1C4. */
#define FOXFS_RAID1_MAX_MIRRORS			(4)
/*
 * Read policies for mirrored block group profiles, read picks the stripe based
 * on these policies.
 */
enum foxfs_read_policy {
	/* Use process PID to choose the stripe */
	FOXFS_READ_POLICY_PID,
#ifdef CONFIG_FOXFS_EXPERIMENTAL
	/* Balancing RAID1 reads across all striped devices (round-robin). */
	FOXFS_READ_POLICY_RR,
	/* Read from a specific device. */
	FOXFS_READ_POLICY_DEVID,
#endif
	FOXFS_NR_READ_POLICY,
};

struct foxfs_fs_devices {
	u8 fsid[FOXFS_FSID_SIZE]; /* FS specific uuid */

	/*
	 * UUID written into the btree blocks:
	 *
	 * - If metadata_uuid != fsid then super block must have
	 *   FOXFS_FEATURE_INCOMPAT_METADATA_UUID flag set.
	 *
	 * - Following shall be true at all times:
	 *   - metadata_uuid == foxfs_header::fsid
	 *   - metadata_uuid == foxfs_dev_item::fsid
	 *
	 * - Relations between fsid and metadata_uuid in sb and fs_devices:
	 *   - Normal:
	 *       fs_devices->fsid == fs_devices->metadata_uuid == sb->fsid
	 *       sb->metadata_uuid == 0
	 *
	 *   - When the FOXFS_FEATURE_INCOMPAT_METADATA_UUID flag is set:
	 *       fs_devices->fsid == sb->fsid
	 *       fs_devices->metadata_uuid == sb->metadata_uuid
	 *
	 *   - When in-memory fs_devices->temp_fsid is true
	 *	 fs_devices->fsid = random
	 *	 fs_devices->metadata_uuid == sb->fsid
	 */
	u8 metadata_uuid[FOXFS_FSID_SIZE];

	struct list_head fs_list;

	/*
	 * Number of devices under this fsid including missing and
	 * replace-target device and excludes seed devices.
	 */
	u64 num_devices;

	/*
	 * The number of devices that successfully opened, including
	 * replace-target, excludes seed devices.
	 */
	u64 open_devices;

	/* The number of devices that are under the chunk allocation list. */
	u64 rw_devices;

	/* Count of missing devices under this fsid excluding seed device. */
	u64 missing_devices;
	u64 total_rw_bytes;

	/*
	 * Count of devices from foxfs_super_block::num_devices for this fsid,
	 * which includes the seed device, excludes the transient replace-target
	 * device.
	 */
	u64 total_devices;

	/* Highest generation number of seen devices */
	u64 latest_generation;

	/*
	 * The mount device or a device with highest generation after removal
	 * or replace.
	 */
	struct foxfs_device *latest_dev;

	/*
	 * All of the devices in the filesystem, protected by a mutex so we can
	 * safely walk it to write out the super blocks without worrying about
	 * adding/removing by the multi-device code. Scrubbing super block can
	 * kick off supers writing by holding this mutex lock.
	 */
	struct mutex device_list_mutex;

	/* List of all devices, protected by device_list_mutex */
	struct list_head devices;

	/* Devices which can satisfy space allocation. Protected by * chunk_mutex. */
	struct list_head alloc_list;

	struct list_head seed_list;

	/* Count fs-devices opened. */
	int opened;

	/*
	 * Counter of the processes that are holding this fs_devices but not
	 * yet opened.
	 * This is for mounting handling, as we can only open the fs_devices
	 * after a super block is created.  But we cannot take uuid_mutex
	 * during sget_fc(), thus we have to hold the fs_devices (meaning it
	 * cannot be released) until a super block is returned.
	 */
	int holding;

	/* Set when we find or add a device that doesn't have the nonrot flag set. */
	bool rotating;
	/* Devices support TRIM/discard commands. */
	bool discardable;
	/* The filesystem is a seed filesystem. */
	bool seeding;
	/* The mount needs to use a randomly generated fsid. */
	bool temp_fsid;
	/* Enable/disable the filesystem stats tracking. */
	bool collect_fs_stats;

	struct foxfs_fs_info *fs_info;
	/* sysfs kobjects */
	struct kobject fsid_kobj;
	struct kobject *devices_kobj;
	struct kobject *devinfo_kobj;
	struct completion kobj_unregister;

	enum foxfs_chunk_allocation_policy chunk_alloc_policy;

	/* Policy used to read the mirrored stripes. */
	enum foxfs_read_policy read_policy;

#ifdef CONFIG_FOXFS_EXPERIMENTAL
	/*
	 * Minimum contiguous reads before switching to next device, the unit
	 * is one block/sectorsize.
	 */
	u32 rr_min_contig_read;

	/* Device to be used for reading in case of RAID1. */
	u64 read_devid;
#endif

	/*
	 * Each value indicates the available space for that profile.
	 * U64_MAX means the estimation is unavailable.
	 *
	 * Protected by per_profile_lock;
	 */
	u64 per_profile_avail[FOXFS_NR_RAID_TYPES];
	spinlock_t per_profile_lock;
};

#define FOXFS_MAX_DEVS(info) ((FOXFS_MAX_ITEM_SIZE(info)	\
			- sizeof(struct foxfs_chunk))		\
			/ sizeof(struct foxfs_stripe) + 1)

#define FOXFS_MAX_DEVS_SYS_CHUNK ((FOXFS_SYSTEM_CHUNK_ARRAY_SIZE	\
				- 2 * sizeof(struct foxfs_disk_key)	\
				- 2 * sizeof(struct foxfs_chunk))	\
				/ sizeof(struct foxfs_stripe) + 1)

struct foxfs_io_stripe {
	struct foxfs_device *dev;
	/* Block mapping. */
	u64 physical;
	bool rst_search_commit_root;
	/* For the endio handler. */
	struct foxfs_io_context *bioc;
};

struct foxfs_discard_stripe {
	struct foxfs_device *dev;
	u64 physical;
	u64 length;
};

/*
 * Context for IO submission for device stripe.
 *
 * - Track the unfinished mirrors for mirror based profiles
 *   Mirror based profiles are SINGLE/DUP/RAID1/RAID10.
 *
 * - Contain the logical -> physical mapping info
 *   Used by submit_stripe_bio() for mapping logical bio
 *   into physical device address.
 *
 * - Contain device replace info
 *   Used by handle_ops_on_dev_replace() to copy logical bios
 *   into the new device.
 *
 * - Contain RAID56 full stripe logical bytenrs
 */
struct foxfs_io_context {
	refcount_t refs;
	struct foxfs_fs_info *fs_info;
	/* Taken from struct foxfs_chunk_map::type. */
	u64 map_type;
	struct bio *orig_bio;
	atomic_t error;
	u16 max_errors;
	bool use_rst;

	u64 logical;
	u64 size;
	/* Raid stripe tree ordered entry. */
	struct list_head rst_ordered_entry;

	/*
	 * The total number of stripes, including the extra duplicated
	 * stripe for replace.
	 */
	u16 num_stripes;

	/*
	 * The mirror_num of this bioc.
	 *
	 * This is for reads which use 0 as mirror_num, thus we should return a
	 * valid mirror_num (>0) for the reader.
	 */
	u16 mirror_num;

	/*
	 * The following two members are for dev-replace case only.
	 *
	 * @replace_nr_stripes:	Number of duplicated stripes which need to be
	 *			written to replace target.
	 *			Should be <= 2 (2 for DUP, otherwise <= 1).
	 * @replace_stripe_src:	The array indicates where the duplicated stripes
	 *			are from.
	 *
	 * The @replace_stripe_src[] array is mostly for RAID56 cases.
	 * As non-RAID56 stripes share the same contents of the mapped range,
	 * thus no need to bother where the duplicated ones are from.
	 *
	 * But for RAID56 case, all stripes contain different contents, thus
	 * we need a way to know the mapping.
	 *
	 * There is an example for the two members, using a RAID5 write:
	 *
	 *   num_stripes:	4 (3 + 1 duplicated write)
	 *   stripes[0]:	dev = devid 1, physical = X
	 *   stripes[1]:	dev = devid 2, physical = Y
	 *   stripes[2]:	dev = devid 3, physical = Z
	 *   stripes[3]:	dev = devid 0, physical = Y
	 *
	 * replace_nr_stripes = 1
	 * replace_stripe_src = 1	<- Means stripes[1] is involved in replace.
	 *				   The duplicated stripe index would be
	 *				   (@num_stripes - 1).
	 *
	 * Note, that we can still have cases replace_nr_stripes = 2 for DUP.
	 * In that case, all stripes share the same content, thus we don't
	 * need to bother @replace_stripe_src value at all.
	 */
	u16 replace_nr_stripes;
	s16 replace_stripe_src;
	/*
	 * Logical bytenr of the full stripe start, only for RAID56 cases.
	 *
	 * When this value is set to other than (u64)-1, the stripes[] should
	 * follow this pattern:
	 *
	 * (real_stripes = num_stripes - replace_nr_stripes)
	 * (data_stripes = (is_raid6) ? (real_stripes - 2) : (real_stripes - 1))
	 *
	 * stripes[0]:			The first data stripe
	 * stripes[1]:			The second data stripe
	 * ...
	 * stripes[data_stripes - 1]:	The last data stripe
	 * stripes[data_stripes]:	The P stripe
	 * stripes[data_stripes + 1]:	The Q stripe (only for RAID6).
	 */
	u64 full_stripe_logical;
	struct foxfs_io_stripe stripes[];
};

struct foxfs_device_info {
	struct foxfs_device *dev;
	u64 dev_offset;
	u64 max_avail;
	u64 total_avail;
};

struct foxfs_raid_attr {
	u8 sub_stripes;		/* sub_stripes info for map */
	u8 dev_stripes;		/* stripes per dev */
	u8 devs_max;		/* max devs to use */
	u8 devs_min;		/* min devs needed */
	u8 tolerated_failures;	/* max tolerated fail devs */
	u8 devs_increment;	/* ndevs has to be a multiple of this */
	u8 ncopies;		/* how many copies to data has */
	u8 nparity;		/* number of stripes worth of bytes to store
				 * parity information */
	u8 mindev_error;	/* error code if min devs requisite is unmet */
	const char raid_name[8]; /* name of the raid */
	u64 bg_flag;		/* block group flag of the raid */
};

extern const struct foxfs_raid_attr foxfs_raid_array[FOXFS_NR_RAID_TYPES];

struct foxfs_chunk_map {
	struct rb_node rb_node;
	/* For mount time dev extent verification. */
	int verified_stripes;
	refcount_t refs;
	u64 start;
	u64 chunk_len;
	u64 stripe_size;
	/*
	 * The real type that is utilized during logical address mapping.
	 *
	 * For most profiles it matches @on_disk_type, but for single-data-RAID56,
	 * the real type will be set to RAID1/RAID1C3, to avoid unsupported
	 * operations from raid56 lib.
	 */
	u64 type;
	u64 on_disk_type;
	int num_stripes;
	int sub_stripes;
	struct foxfs_io_stripe stripes[];
};

#define foxfs_chunk_map_size(n) (sizeof(struct foxfs_chunk_map) + \
				 (sizeof(struct foxfs_io_stripe) * (n)))

static inline void foxfs_free_chunk_map(struct foxfs_chunk_map *map)
{
	if (map && refcount_dec_and_test(&map->refs)) {
		ASSERT(RB_EMPTY_NODE(&map->rb_node));
		kfree(map);
	}
}
DEFINE_FREE(foxfs_free_chunk_map, struct foxfs_chunk_map *, foxfs_free_chunk_map(_T))

struct foxfs_balance_control {
	struct foxfs_balance_args data;
	struct foxfs_balance_args meta;
	struct foxfs_balance_args sys;

	u64 flags;

	struct foxfs_balance_progress stat;
};

/*
 * Search for a given device by the set parameters
 */
struct foxfs_dev_lookup_args {
	u64 devid;
	u8 *uuid;
	u8 *fsid;
	/*
	 * If devt is specified, all other members will be ignored as it is
	 * enough to uniquely locate a device.
	 */
	dev_t devt;
	bool missing;
};

/* We have to initialize to -1 because FOXFS_DEV_REPLACE_DEVID is 0 */
#define FOXFS_DEV_LOOKUP_ARGS_INIT { .devid = (u64)-1 }

#define FOXFS_DEV_LOOKUP_ARGS(name) \
	struct foxfs_dev_lookup_args name = FOXFS_DEV_LOOKUP_ARGS_INIT

enum foxfs_map_op {
	FOXFS_MAP_READ,
	FOXFS_MAP_WRITE,
	FOXFS_MAP_GET_READ_MIRRORS,
};

static inline enum foxfs_map_op foxfs_op(const struct bio *bio)
{
	switch (bio_op(bio)) {
	case REQ_OP_WRITE:
	case REQ_OP_ZONE_APPEND:
		return FOXFS_MAP_WRITE;
	default:
		WARN_ON_ONCE(1);
		fallthrough;
	case REQ_OP_READ:
		return FOXFS_MAP_READ;
	}
}

static inline unsigned long foxfs_chunk_item_size(int num_stripes)
{
	return offsetof(struct foxfs_chunk, stripe) +
		sizeof(struct foxfs_stripe) * num_stripes;
}

/*
 * Do the type safe conversion from stripe_nr to offset inside the chunk.
 *
 * @stripe_nr is u32, with left shift it can overflow u32 for chunks larger
 * than 4G.  This does the proper type cast to avoid overflow.
 */
static inline u64 foxfs_stripe_nr_to_offset(u32 stripe_nr)
{
	return (u64)stripe_nr << FOXFS_STRIPE_LEN_SHIFT;
}

void foxfs_get_bioc(struct foxfs_io_context *bioc);
void foxfs_put_bioc(struct foxfs_io_context *bioc);
int foxfs_map_block(struct foxfs_fs_info *fs_info, enum foxfs_map_op op,
		    u64 logical, u64 *length,
		    struct foxfs_io_context **bioc_ret,
		    struct foxfs_io_stripe *smap, int *mirror_num_ret);
int foxfs_map_repair_block(struct foxfs_fs_info *fs_info,
			   struct foxfs_io_stripe *smap, u64 logical,
			   u32 length, int mirror_num);
struct foxfs_discard_stripe *foxfs_map_discard(struct foxfs_fs_info *fs_info,
					       u64 logical, u64 *length_ret,
					       u32 *num_stripes, bool do_remap);
int foxfs_read_sys_array(struct foxfs_fs_info *fs_info);
int foxfs_read_chunk_tree(struct foxfs_fs_info *fs_info);
struct foxfs_block_group *foxfs_create_chunk(struct foxfs_trans_handle *trans,
					     struct foxfs_space_info *space_info,
					     u64 type);
void foxfs_mapping_tree_free(struct foxfs_fs_info *fs_info);
int foxfs_open_devices(struct foxfs_fs_devices *fs_devices,
		       blk_mode_t flags, void *holder);
struct foxfs_device *foxfs_scan_one_device(const char *path, bool mount_arg_dev);
int foxfs_forget_devices(dev_t devt);
void foxfs_close_devices(struct foxfs_fs_devices *fs_devices);
void foxfs_release_device_allow_freeze(struct file *bdev_file);
void foxfs_free_extra_devids(struct foxfs_fs_devices *fs_devices);
void foxfs_assign_next_active_device(struct foxfs_device *device,
				     struct foxfs_device *this_dev);
struct foxfs_device *foxfs_find_device_by_devspec(struct foxfs_fs_info *fs_info,
						  u64 devid,
						  const char *devpath);
int foxfs_get_dev_args_from_path(struct foxfs_fs_info *fs_info,
				 struct foxfs_dev_lookup_args *args,
				 const char *path);
struct foxfs_device *foxfs_alloc_device(struct foxfs_fs_info *fs_info,
					const u64 *devid, const u8 *uuid,
					const char *path);
void foxfs_put_dev_args_from_path(struct foxfs_dev_lookup_args *args);
int foxfs_rm_device(struct foxfs_fs_info *fs_info,
		    struct foxfs_dev_lookup_args *args,
		    struct file **bdev_file);
void __exit foxfs_cleanup_fs_uuids(void);
int foxfs_num_copies(struct foxfs_fs_info *fs_info, u64 logical, u64 len);
int foxfs_grow_device(struct foxfs_trans_handle *trans,
		      struct foxfs_device *device, u64 new_size);
struct foxfs_device *foxfs_find_device(const struct foxfs_fs_devices *fs_devices,
				       const struct foxfs_dev_lookup_args *args);
int foxfs_shrink_device(struct foxfs_device *device, u64 new_size);
int foxfs_init_new_device(struct foxfs_fs_info *fs_info, const char *path);
struct file *foxfs_open_device_deny_freeze(const char *path,
					   struct super_block *sb);
int foxfs_balance(struct foxfs_fs_info *fs_info,
		  struct foxfs_balance_control *bctl,
		  struct foxfs_ioctl_balance_args *bargs);
void foxfs_describe_block_groups(u64 flags, char *buf, u32 size_buf);
int foxfs_resume_balance_async(struct foxfs_fs_info *fs_info);
int foxfs_recover_balance(struct foxfs_fs_info *fs_info);
int foxfs_pause_balance(struct foxfs_fs_info *fs_info);
int foxfs_relocate_chunk(struct foxfs_fs_info *fs_info, u64 chunk_offset,
			 bool verbose);
int foxfs_cancel_balance(struct foxfs_fs_info *fs_info);
bool foxfs_chunk_writeable(struct foxfs_fs_info *fs_info, u64 chunk_offset);
void foxfs_dev_stat_inc_and_print(struct foxfs_device *dev, int index);
int foxfs_get_dev_stats(struct foxfs_fs_info *fs_info,
			struct foxfs_ioctl_get_dev_stats *stats);
int foxfs_init_devices_late(struct foxfs_fs_info *fs_info);
int foxfs_init_dev_stats(struct foxfs_fs_info *fs_info);
int foxfs_init_writeback_bio_size(struct foxfs_fs_info *fs_info);
int foxfs_run_dev_stats(struct foxfs_trans_handle *trans);
void foxfs_rm_dev_replace_remove_srcdev(struct foxfs_device *srcdev);
void foxfs_rm_dev_replace_free_srcdev(struct foxfs_device *srcdev);
void foxfs_destroy_dev_replace_tgtdev(struct foxfs_device *tgtdev,
				      bool allow_freeze);
void foxfs_free_device(struct foxfs_device *device);
unsigned long foxfs_full_stripe_len(struct foxfs_fs_info *fs_info,
				    u64 logical);
u64 foxfs_calc_stripe_length(const struct foxfs_chunk_map *map);
int foxfs_nr_parity_stripes(u64 type);
int foxfs_chunk_alloc_add_chunk_item(struct foxfs_trans_handle *trans,
				     struct foxfs_block_group *bg);
int foxfs_remove_dev_extents(struct foxfs_trans_handle *trans, struct foxfs_chunk_map *map);
int foxfs_remove_chunk(struct foxfs_trans_handle *trans, u64 chunk_offset);

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
struct foxfs_chunk_map *foxfs_alloc_chunk_map(int num_stripes, gfp_t gfp);
int foxfs_add_chunk_map(struct foxfs_fs_info *fs_info, struct foxfs_chunk_map *map);
#endif

struct foxfs_chunk_map *foxfs_find_chunk_map(struct foxfs_fs_info *fs_info,
					     u64 logical, u64 length);
struct foxfs_chunk_map *foxfs_find_chunk_map_nolock(struct foxfs_fs_info *fs_info,
						    u64 logical, u64 length);
struct foxfs_chunk_map *foxfs_get_chunk_map(struct foxfs_fs_info *fs_info,
					    u64 logical, u64 length);
void foxfs_remove_chunk_map(struct foxfs_fs_info *fs_info, struct foxfs_chunk_map *map);
struct foxfs_super_block *foxfs_read_disk_super(struct block_device *bdev,
						int copy_num, bool drop_cache);
void foxfs_release_disk_super(struct foxfs_super_block *super);

static inline void foxfs_dev_stat_inc(struct foxfs_device *dev,
				      int index)
{
	atomic_inc(dev->dev_stat_values + index);
	/*
	 * This memory barrier orders stores updating statistics before stores
	 * updating dev_stats_ccnt.
	 *
	 * It pairs with smp_rmb() in foxfs_run_dev_stats().
	 */
	smp_mb__before_atomic();
	atomic_inc(&dev->dev_stats_ccnt);
}

static inline int foxfs_dev_stat_read(struct foxfs_device *dev,
				      int index)
{
	return atomic_read(dev->dev_stat_values + index);
}

static inline int foxfs_dev_stat_read_and_reset(struct foxfs_device *dev,
						int index)
{
	int ret;

	ret = atomic_xchg(dev->dev_stat_values + index, 0);
	/*
	 * atomic_xchg implies a full memory barriers as per atomic_t.txt:
	 * - RMW operations that have a return value are fully ordered;
	 *
	 * This implicit memory barriers is paired with the smp_rmb in
	 * foxfs_run_dev_stats
	 */
	atomic_inc(&dev->dev_stats_ccnt);
	return ret;
}

static inline void foxfs_dev_stat_set(struct foxfs_device *dev,
				      int index, unsigned long val)
{
	atomic_set(dev->dev_stat_values + index, val);
	/*
	 * This memory barrier orders stores updating statistics before stores
	 * updating dev_stats_ccnt.
	 *
	 * It pairs with smp_rmb() in foxfs_run_dev_stats().
	 */
	smp_mb__before_atomic();
	atomic_inc(&dev->dev_stats_ccnt);
}

static inline const char *foxfs_dev_name(const struct foxfs_device *device)
{
	if (!device || test_bit(FOXFS_DEV_STATE_MISSING, &device->dev_state))
		return "<missing disk>";
	else
		return rcu_dereference(device->name);
}

static inline void foxfs_warn_unknown_chunk_allocation(enum foxfs_chunk_allocation_policy pol)
{
	WARN_ONCE(1, "unknown allocation policy %d, fallback to regular", pol);
}

static inline void foxfs_fs_devices_inc_holding(struct foxfs_fs_devices *fs_devices)
{
	lockdep_assert_held(&uuid_mutex);
	ASSERT(fs_devices->holding >= 0);
	fs_devices->holding++;
}

static inline void foxfs_fs_devices_dec_holding(struct foxfs_fs_devices *fs_devices)
{
	lockdep_assert_held(&uuid_mutex);
	ASSERT(fs_devices->holding > 0);
	fs_devices->holding--;
}

void foxfs_commit_device_sizes(struct foxfs_transaction *trans);

struct list_head * __attribute_const__ foxfs_get_fs_uuids(void);
bool foxfs_check_rw_degradable(struct foxfs_fs_info *fs_info,
					struct foxfs_device *failing_dev);
void foxfs_scratch_superblocks(struct foxfs_fs_info *fs_info, struct foxfs_device *device);

enum foxfs_raid_types __attribute_const__ foxfs_bg_flags_to_raid_index(u64 flags);
int foxfs_bg_type_to_factor(u64 flags);
const char *foxfs_bg_type_to_raid_name(u64 flags);
int foxfs_verify_dev_extents(struct foxfs_fs_info *fs_info);
bool foxfs_verify_dev_items(const struct foxfs_fs_info *fs_info);
void foxfs_update_per_profile_avail(struct foxfs_fs_info *fs_info);

static inline bool foxfs_get_per_profile_avail(struct foxfs_fs_info *fs_info,
					       u64 profile, u64 *avail_ret)
{
	enum foxfs_raid_types index = foxfs_bg_flags_to_raid_index(profile);
	struct foxfs_fs_devices *fs_devices = fs_info->fs_devices;
	bool uptodate = false;

	spin_lock(&fs_devices->per_profile_lock);
	if (fs_devices->per_profile_avail[index] != U64_MAX) {
		uptodate = true;
		*avail_ret = fs_devices->per_profile_avail[index];
	}
	spin_unlock(&fs_info->fs_devices->per_profile_lock);
	return uptodate;
}

bool foxfs_repair_one_zone(struct foxfs_fs_info *fs_info, u64 logical);

bool foxfs_pinned_by_swapfile(struct foxfs_fs_info *fs_info, void *ptr);
const u8 *foxfs_sb_fsid_ptr(const struct foxfs_super_block *sb);
int foxfs_update_device(struct foxfs_trans_handle *trans, struct foxfs_device *device);
void foxfs_chunk_map_device_clear_bits(struct foxfs_chunk_map *map, unsigned int bits);

bool foxfs_first_pending_extent(struct foxfs_device *device, u64 start, u64 len,
				u64 *pending_start, u64 *pending_end);
bool foxfs_find_hole_in_pending_extents(struct foxfs_device *device,
					u64 *start, u64 *len, u64 min_hole_size);
int foxfs_remove_dev_stat_item(struct foxfs_trans_handle *trans, u64 devid);

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
struct foxfs_io_context *alloc_foxfs_io_context(struct foxfs_fs_info *fs_info,
						u64 logical, u16 total_stripes);
#endif

#endif
