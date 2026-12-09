/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_FS_H
#define FOXFS_FS_H

#include <crypto/blake2b.h>
#include <crypto/sha2.h>
#include <linux/blkdev.h>
#include <linux/sizes.h>
#include <linux/time64.h>
#include <linux/compiler.h>
#include <linux/math.h>
#include <linux/atomic.h>
#include <linux/percpu_counter.h>
#include <linux/completion.h>
#include <linux/lockdep.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/semaphore.h>
#include <linux/list.h>
#include <linux/pagemap.h>
#include <linux/radix-tree.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/wait_bit.h>
#include <linux/sched.h>
#include <linux/rbtree.h>
#include <linux/xxhash.h>
#include <linux/fserror.h>
#include <uapi/linux/foxfs.h>
#include <uapi/linux/foxfs_tree.h>
#include "extent-io-tree.h"
#include "async-thread.h"
#include "block-rsv.h"
#include "messages.h"

struct inode;
struct super_block;
struct kobject;
struct reloc_control;
struct ulist;
struct foxfs_device;
struct foxfs_block_group;
struct foxfs_root;
struct foxfs_fs_devices;
struct foxfs_transaction;
struct foxfs_balance_control;
struct foxfs_subpage_info;
struct foxfs_stripe_hash_table;
struct foxfs_space_info;

/* Minimum data and metadata block size. */
#define FOXFS_MIN_BLOCKSIZE	(SZ_4K)
#define FOXFS_MAX_BLOCKSIZE	(SZ_64K)

/* The maximum folio size foxfs supports. */
#define FOXFS_MAX_FOLIO_SIZE	(SZ_2M)
static_assert(FOXFS_MAX_FOLIO_SIZE > PAGE_SIZE);

/*
 * The maximum number of blocks a huge folio can support.
 *
 * Depending on the filesystem block size, the real maximum blocks per folio
 * may also be limited by the above FOXFS_MAX_FOLIO_SIZE.
 */
#ifdef CONFIG_FOXFS_EXPERIMENTAL
#define FOXFS_MAX_BLOCKS_PER_FOLIO		(512)
#else
#define FOXFS_MAX_BLOCKS_PER_FOLIO		(BITS_PER_LONG)
#endif

#define FOXFS_MAX_EXTENT_SIZE SZ_128M

/*
 * Maximum length to trim in a single iteration to avoid holding device list
 * mutex for too long.
 */
#define FOXFS_MAX_TRIM_LENGTH			SZ_2G

#define FOXFS_OLDEST_GENERATION	0ULL

#define FOXFS_EMPTY_DIR_SIZE 0

#define FOXFS_DIRTY_METADATA_THRESH		SZ_32M

#define FOXFS_SUPER_INFO_OFFSET			SZ_64K
#define FOXFS_SUPER_INFO_SIZE			4096
static_assert(sizeof(struct foxfs_super_block) == FOXFS_SUPER_INFO_SIZE);

/* Array of bytes with variable length, hexadecimal format 0x1234 */
#define FOXFS_CSUM_FMT				"0x%*phN"
#define FOXFS_CSUM_FMT_VALUE(size, bytes)	size, bytes

#define FOXFS_KEY_FMT			"(%llu %u %llu)"
#define FOXFS_KEY_FMT_VALUE(key)	(key)->objectid, (key)->type, (key)->offset

#define FOXFS_QGROUP_FMT		"%hu/%llu"
#define FOXFS_QGROUP_FMT_VALUE(qgroup)	foxfs_qgroup_level((qgroup)->qgroupid), \
					foxfs_qgroup_subvolid((qgroup)->qgroupid)

/*
 * Number of metadata items necessary for an unlink operation:
 *
 * 1 for the possible orphan item
 * 1 for the dir item
 * 1 for the dir index
 * 1 for the inode ref
 * 1 for the inode
 * 1 for the parent inode
 */
#define FOXFS_UNLINK_METADATA_UNITS		6

/*
 * The reserved space at the beginning of each device.  It covers the primary
 * super block and leaves space for potential use by other tools like
 * bootloaders or to lower potential damage of accidental overwrite.
 */
#define FOXFS_DEVICE_RANGE_RESERVED			(SZ_1M)
/*
 * Runtime (in-memory) states of filesystem
 */
enum {
	/*
	 * Filesystem is being remounted, allow to skip some operations, like
	 * defrag
	 */
	FOXFS_FS_STATE_REMOUNTING,
	/* Filesystem in RO mode */
	FOXFS_FS_STATE_RO,
	/* Track if a transaction abort has been reported on this filesystem */
	FOXFS_FS_STATE_TRANS_ABORTED,
	/* Track if log replay has failed. */
	FOXFS_FS_STATE_LOG_REPLAY_ABORTED,
	/*
	 * Bio operations should be blocked on this filesystem because a source
	 * or target device is being destroyed as part of a device replace
	 */
	FOXFS_FS_STATE_DEV_REPLACING,
	/* The foxfs_fs_info created for self-tests */
	FOXFS_FS_STATE_DUMMY_FS_INFO,

	/* Checksum errors are ignored. */
	FOXFS_FS_STATE_NO_DATA_CSUMS,
	FOXFS_FS_STATE_SKIP_META_CSUMS,

	/* Indicates there was an error cleaning up a log tree. */
	FOXFS_FS_STATE_LOG_CLEANUP_ERROR,

	/* No more delayed iput can be queued. */
	FOXFS_FS_STATE_NO_DELAYED_IPUT,

	/*
	 * Emergency shutdown, a step further than transaction aborted by
	 * rejecting all operations.
	 */
	FOXFS_FS_STATE_EMERGENCY_SHUTDOWN,

	FOXFS_FS_STATE_COUNT
};

enum {
	FOXFS_FS_CLOSING_START,
	FOXFS_FS_CLOSING_DONE,
	FOXFS_FS_LOG_RECOVERING,
	FOXFS_FS_OPEN,
	FOXFS_FS_QUOTA_ENABLED,
	FOXFS_FS_SQUOTA_ENABLING,
	FOXFS_FS_UPDATE_UUID_TREE_GEN,
	FOXFS_FS_CREATING_FREE_SPACE_TREE,
	FOXFS_FS_BTREE_ERR,
	FOXFS_FS_LOG1_ERR,
	FOXFS_FS_LOG2_ERR,
	FOXFS_FS_QUOTA_OVERRIDE,
	/* Used to record internally whether fs has been frozen */
	FOXFS_FS_FROZEN,
	/*
	 * Indicate that balance has been set up from the ioctl and is in the
	 * main phase. The fs_info::balance_ctl is initialized.
	 */
	FOXFS_FS_BALANCE_RUNNING,

	/*
	 * Indicate that relocation of a chunk has started, it's set per chunk
	 * and is toggled between chunks.
	 */
	FOXFS_FS_RELOC_RUNNING,

	/* Indicate that the cleaner thread is awake and doing something. */
	FOXFS_FS_CLEANER_RUNNING,

	/*
	 * The checksumming has an optimized version and is considered fast,
	 * so we don't need to offload checksums to workqueues.
	 */
	FOXFS_FS_CSUM_IMPL_FAST,

	/* Indicate that the discard workqueue can service discards. */
	FOXFS_FS_DISCARD_RUNNING,

	/* Indicate that we need to cleanup space cache v1 */
	FOXFS_FS_CLEANUP_SPACE_CACHE_V1,

	/* Indicate that we can't trust the free space tree for caching yet */
	FOXFS_FS_FREE_SPACE_TREE_UNTRUSTED,

	/* Indicate whether there are any tree modification log users */
	FOXFS_FS_TREE_MOD_LOG_USERS,

	/* Indicate that we want the transaction kthread to commit right now. */
	FOXFS_FS_COMMIT_TRANS,

	/* Indicate we have half completed snapshot deletions pending. */
	FOXFS_FS_UNFINISHED_DROPS,

	/* Indicate we have to finish a zone to do next allocation. */
	FOXFS_FS_NEED_ZONE_FINISH,

	/* Indicate that we want to commit the transaction. */
	FOXFS_FS_NEED_TRANS_COMMIT,

	/* This is set when active zone tracking is needed. */
	FOXFS_FS_ACTIVE_ZONE_TRACKING,

	/*
	 * Indicate if we have some features changed, this is mostly for
	 * cleaner thread to update the sysfs interface.
	 */
	FOXFS_FS_FEATURE_CHANGED,

	/*
	 * Indicate that we have found a tree block which is only aligned to
	 * sectorsize, but not to nodesize.  This should be rare nowadays.
	 */
	FOXFS_FS_UNALIGNED_TREE_BLOCK,

#if BITS_PER_LONG == 32
	/* Indicate if we have error/warn message printed on 32bit systems */
	FOXFS_FS_32BIT_ERROR,
	FOXFS_FS_32BIT_WARN,
#endif
};

/*
 * Flags for mount options.
 *
 * Note: don't forget to add new options to foxfs_show_options()
 */
enum {
	FOXFS_MOUNT_NODATASUM			= (1ULL << 0),
	FOXFS_MOUNT_NODATACOW			= (1ULL << 1),
	FOXFS_MOUNT_NOBARRIER			= (1ULL << 2),
	FOXFS_MOUNT_SSD				= (1ULL << 3),
	FOXFS_MOUNT_DEGRADED			= (1ULL << 4),
	FOXFS_MOUNT_COMPRESS			= (1ULL << 5),
	FOXFS_MOUNT_NOTREELOG			= (1ULL << 6),
	FOXFS_MOUNT_FLUSHONCOMMIT		= (1ULL << 7),
	FOXFS_MOUNT_SSD_SPREAD			= (1ULL << 8),
	FOXFS_MOUNT_NOSSD			= (1ULL << 9),
	FOXFS_MOUNT_DISCARD_SYNC		= (1ULL << 10),
	FOXFS_MOUNT_FORCE_COMPRESS		= (1ULL << 11),
	FOXFS_MOUNT_CLEAR_CACHE			= (1ULL << 13),
	FOXFS_MOUNT_USER_SUBVOL_RM_ALLOWED	= (1ULL << 14),
	FOXFS_MOUNT_ENOSPC_DEBUG		= (1ULL << 15),
	FOXFS_MOUNT_AUTO_DEFRAG			= (1ULL << 16),
	FOXFS_MOUNT_USEBACKUPROOT		= (1ULL << 17),
	FOXFS_MOUNT_SKIP_BALANCE		= (1ULL << 18),
	FOXFS_MOUNT_PANIC_ON_FATAL_ERROR	= (1ULL << 19),
	FOXFS_MOUNT_RESCAN_UUID_TREE		= (1ULL << 20),
	FOXFS_MOUNT_FRAGMENT_DATA		= (1ULL << 21),
	FOXFS_MOUNT_FRAGMENT_METADATA		= (1ULL << 22),
	FOXFS_MOUNT_FREE_SPACE_TREE		= (1ULL << 23),
	FOXFS_MOUNT_NOLOGREPLAY			= (1ULL << 24),
	FOXFS_MOUNT_REF_VERIFY			= (1ULL << 25),
	FOXFS_MOUNT_DISCARD_ASYNC		= (1ULL << 26),
	FOXFS_MOUNT_IGNOREBADROOTS		= (1ULL << 27),
	FOXFS_MOUNT_IGNOREDATACSUMS		= (1ULL << 28),
	FOXFS_MOUNT_NODISCARD			= (1ULL << 29),
	FOXFS_MOUNT_NOSPACECACHE		= (1ULL << 30),
	FOXFS_MOUNT_IGNOREMETACSUMS		= (1ULL << 31),
	FOXFS_MOUNT_IGNORESUPERFLAGS		= (1ULL << 32),
	FOXFS_MOUNT_REF_TRACKER			= (1ULL << 33),
};

/* These mount options require a full read-only fs, no new transaction is allowed. */
#define FOXFS_MOUNT_FULL_RO_MASK		\
	(FOXFS_MOUNT_NOLOGREPLAY |		\
	 FOXFS_MOUNT_IGNOREBADROOTS |		\
	 FOXFS_MOUNT_IGNOREDATACSUMS |		\
	 FOXFS_MOUNT_IGNOREMETACSUMS |		\
	 FOXFS_MOUNT_IGNORESUPERFLAGS |		\
	 FOXFS_MOUNT_USEBACKUPROOT)

/*
 * Compat flags that we support.  If any incompat flags are set other than the
 * ones specified below then we will fail to mount
 */
#define FOXFS_FEATURE_COMPAT_SUPP		0ULL
#define FOXFS_FEATURE_COMPAT_SAFE_SET		0ULL
#define FOXFS_FEATURE_COMPAT_SAFE_CLEAR		0ULL

#define FOXFS_FEATURE_COMPAT_RO_SUPP			\
	(FOXFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE |	\
	 FOXFS_FEATURE_COMPAT_RO_FREE_SPACE_TREE_VALID | \
	 FOXFS_FEATURE_COMPAT_RO_VERITY |		\
	 FOXFS_FEATURE_COMPAT_RO_BLOCK_GROUP_TREE)

#define FOXFS_FEATURE_COMPAT_RO_SAFE_SET	0ULL
#define FOXFS_FEATURE_COMPAT_RO_SAFE_CLEAR	0ULL

#define FOXFS_FEATURE_INCOMPAT_SUPP_STABLE		\
	(FOXFS_FEATURE_INCOMPAT_MIXED_BACKREF |		\
	 FOXFS_FEATURE_INCOMPAT_DEFAULT_SUBVOL |	\
	 FOXFS_FEATURE_INCOMPAT_MIXED_GROUPS |		\
	 FOXFS_FEATURE_INCOMPAT_BIG_METADATA |		\
	 FOXFS_FEATURE_INCOMPAT_COMPRESS_LZO |		\
	 FOXFS_FEATURE_INCOMPAT_COMPRESS_ZSTD |		\
	 FOXFS_FEATURE_INCOMPAT_RAID56 |		\
	 FOXFS_FEATURE_INCOMPAT_EXTENDED_IREF |		\
	 FOXFS_FEATURE_INCOMPAT_SKINNY_METADATA |	\
	 FOXFS_FEATURE_INCOMPAT_NO_HOLES	|	\
	 FOXFS_FEATURE_INCOMPAT_METADATA_UUID	|	\
	 FOXFS_FEATURE_INCOMPAT_RAID1C34	|	\
	 FOXFS_FEATURE_INCOMPAT_ZONED		|	\
	 FOXFS_FEATURE_INCOMPAT_SIMPLE_QUOTA)

#ifdef CONFIG_FOXFS_EXPERIMENTAL
	/*
	 * Features under development like Extent tree v2 support is enabled
	 * only under CONFIG_FOXFS_EXPERIMENTAL
	 */
#define FOXFS_FEATURE_INCOMPAT_SUPP		\
	(FOXFS_FEATURE_INCOMPAT_SUPP_STABLE |	\
	 FOXFS_FEATURE_INCOMPAT_RAID_STRIPE_TREE | \
	 FOXFS_FEATURE_INCOMPAT_EXTENT_TREE_V2 | \
	 FOXFS_FEATURE_INCOMPAT_REMAP_TREE)

#else

#define FOXFS_FEATURE_INCOMPAT_SUPP		\
	(FOXFS_FEATURE_INCOMPAT_SUPP_STABLE)

#endif

#define FOXFS_FEATURE_INCOMPAT_SAFE_SET			\
	(FOXFS_FEATURE_INCOMPAT_EXTENDED_IREF)
#define FOXFS_FEATURE_INCOMPAT_SAFE_CLEAR		0ULL

#define FOXFS_DEFAULT_COMMIT_INTERVAL	(30)
#define FOXFS_WARNING_COMMIT_INTERVAL	(300)
#define FOXFS_DEFAULT_MAX_INLINE	(2048)

enum foxfs_compression_type {
	FOXFS_COMPRESS_NONE  = 0,
	FOXFS_COMPRESS_ZLIB  = 1,
	FOXFS_COMPRESS_LZO   = 2,
	FOXFS_COMPRESS_ZSTD  = 3,
	FOXFS_NR_COMPRESS_TYPES = 4,

	FOXFS_DEFRAG_DONT_COMPRESS,
};

struct foxfs_dev_replace {
	/* See #define above */
	u64 replace_state;
	/* Seconds since 1-Jan-1970 */
	time64_t time_started;
	/* Seconds since 1-Jan-1970 */
	time64_t time_stopped;
	atomic64_t num_write_errors;
	atomic64_t num_uncorrectable_read_errors;

	u64 cursor_left;
	u64 committed_cursor_left;
	u64 cursor_left_last_write_of_item;
	u64 cursor_right;

	/* See #define above */
	u64 cont_reading_from_srcdev_mode;

	int is_valid;
	int item_needs_writeback;
	struct foxfs_device *srcdev;
	struct foxfs_device *tgtdev;

	struct mutex lock_finishing_cancel_unmount;
	struct rw_semaphore rwsem;

	struct foxfs_scrub_progress scrub_progress;

	struct percpu_counter bio_counter;
	wait_queue_head_t replace_wait;

	struct task_struct *replace_task;
};

/*
 * Free clusters are used to claim free space in relatively large chunks,
 * allowing us to do less seeky writes. They are used for all metadata
 * allocations. In ssd_spread mode they are also used for data allocations.
 */
struct foxfs_free_cluster {
	spinlock_t lock;
	spinlock_t refill_lock;
	struct rb_root root;

	/* Largest extent in this cluster */
	u64 max_size;

	/* First extent starting offset */
	u64 window_start;

	/* We did a full search and couldn't create a cluster */
	bool fragmented;

	struct foxfs_block_group *block_group;
	/*
	 * When a cluster is allocated from a block group, we put the cluster
	 * onto a list in the block group so that it can be freed before the
	 * block group is freed.
	 */
	struct list_head block_group_list;
};

/* Discard control. */
/*
 * Async discard uses multiple lists to differentiate the discard filter
 * parameters.  Index 0 is for completely free block groups where we need to
 * ensure the entire block group is trimmed without being lossy.  Indices
 * afterwards represent monotonically decreasing discard filter sizes to
 * prioritize what should be discarded next.
 */
#define FOXFS_NR_DISCARD_LISTS		3
#define FOXFS_DISCARD_INDEX_UNUSED	0
#define FOXFS_DISCARD_INDEX_START	1

struct foxfs_discard_ctl {
	struct workqueue_struct *discard_workers;
	struct delayed_work work;
	spinlock_t lock;
	struct foxfs_block_group *block_group;
	struct list_head discard_list[FOXFS_NR_DISCARD_LISTS];
	u64 prev_discard;
	u64 prev_discard_time;
	atomic_t discardable_extents;
	atomic64_t discardable_bytes;
	u64 max_discard_size;
	u64 delay_ms;
	u32 iops_limit;
	u32 kbps_limit;
	u64 discard_extent_bytes;
	u64 discard_bitmap_bytes;
	atomic64_t discard_bytes_saved;
};

/*
 * Exclusive operations (device replace, resize, device add/remove, balance)
 */
enum foxfs_exclusive_operation {
	FOXFS_EXCLOP_NONE,
	FOXFS_EXCLOP_BALANCE_PAUSED,
	FOXFS_EXCLOP_BALANCE,
	FOXFS_EXCLOP_DEV_ADD,
	FOXFS_EXCLOP_DEV_REMOVE,
	FOXFS_EXCLOP_DEV_REPLACE,
	FOXFS_EXCLOP_RESIZE,
	FOXFS_EXCLOP_SWAP_ACTIVATE,
};

/* Store data about transaction commits, exported via sysfs. */
struct foxfs_commit_stats {
	/* Total number of commits */
	u64 commit_count;
	/* The maximum commit duration so far in ns */
	u64 max_commit_dur;
	/* The last commit duration in ns */
	u64 last_commit_dur;
	/* The total commit duration in ns */
	u64 total_commit_dur;
	/* Start of the last critical section in ns. */
	u64 critical_section_start_time;
};

struct foxfs_delayed_root {
	spinlock_t lock;
	int nodes;		/* for delayed nodes */
	struct list_head node_list;
	/*
	 * Used for delayed nodes which is waiting to be dealt with by the
	 * worker. If the delayed node is inserted into the work queue, we
	 * drop it from this list.
	 */
	struct list_head prepare_list;
	atomic_t items;		/* for delayed items */
	atomic_t items_seq;	/* for delayed items */
	wait_queue_head_t wait;
};

struct foxfs_free_space_ctl;
struct foxfs_free_space;

struct foxfs_fs_info {
	u8 chunk_tree_uuid[FOXFS_UUID_SIZE];
	unsigned long flags;
	struct foxfs_root *tree_root;
	struct foxfs_root *chunk_root;
	struct foxfs_root *dev_root;
	struct foxfs_root *fs_root;
	struct foxfs_root *quota_root;
	struct foxfs_root *uuid_root;
	struct foxfs_root *data_reloc_root;
	struct foxfs_root *block_group_root;
	struct foxfs_root *stripe_root;
	struct foxfs_root *remap_root;

	/* The log root tree is a directory of all the other log roots */
	struct foxfs_root *log_root_tree;

	/* The tree that holds the global roots (csum, extent, etc) */
	rwlock_t global_root_lock;
	struct rb_root global_root_tree;

	spinlock_t fs_roots_radix_lock;
	struct radix_tree_root fs_roots_radix;

	/* Block group cache stuff */
	rwlock_t block_group_cache_lock;
	struct rb_root_cached block_group_cache_tree;

	/* Keep track of unallocated space */
	atomic64_t free_chunk_space;

	/* Track ranges which are used by log trees blocks/logged data extents */
	struct extent_io_tree excluded_extents;

	/* logical->physical extent mapping */
	struct rb_root_cached mapping_tree;
	rwlock_t mapping_tree_lock;

	/*
	 * Block reservation for extent, checksum, root tree and delayed dir
	 * index item.
	 */
	struct foxfs_block_rsv global_block_rsv;
	/* Block reservation for metadata operations */
	struct foxfs_block_rsv trans_block_rsv;
	/* Block reservation for chunk tree */
	struct foxfs_block_rsv chunk_block_rsv;
	/* Block reservation for remap tree. */
	struct foxfs_block_rsv remap_block_rsv;
	/* Block reservation for delayed operations */
	struct foxfs_block_rsv delayed_block_rsv;
	/* Block reservation for delayed refs */
	struct foxfs_block_rsv delayed_refs_rsv;
	/* Block reservation for treelog tree */
	struct foxfs_block_rsv treelog_rsv;

	struct foxfs_block_rsv empty_block_rsv;

	/*
	 * Updated while holding the lock 'trans_lock'. Due to the life cycle of
	 * a transaction, it can be directly read while holding a transaction
	 * handle, everywhere else must be read with foxfs_get_fs_generation().
	 * Should always be updated using foxfs_set_fs_generation().
	 */
	u64 generation;
	/*
	 * Always use foxfs_get_last_trans_committed() and
	 * foxfs_set_last_trans_committed() to read and update this field.
	 */
	u64 last_trans_committed;
	/*
	 * Generation of the last transaction used for block group relocation
	 * since the filesystem was last mounted (or 0 if none happened yet).
	 * Must be written and read while holding foxfs_fs_info::commit_root_sem.
	 */
	u64 last_reloc_trans;

	/*
	 * This is updated to the current trans every time a full commit is
	 * required instead of the faster short fsync log commits
	 */
	u64 last_trans_log_full_commit;
	unsigned long long mount_opt;

	/* Compress related structures. */
	void *compr_wsm[FOXFS_NR_COMPRESS_TYPES];

	int compress_type;
	int compress_level;
	u32 commit_interval;
	/*
	 * It is a suggestive number, the read side is safe even it gets a
	 * wrong number because we will write out the data into a regular
	 * extent. The write side(mount/remount) is under ->s_umount lock,
	 * so it is also safe.
	 */
	u64 max_inline;

	struct foxfs_transaction *running_transaction;
	wait_queue_head_t transaction_throttle;
	wait_queue_head_t transaction_wait;
	wait_queue_head_t transaction_blocked_wait;
	wait_queue_head_t async_submit_wait;

	/*
	 * Used to protect the incompat_flags, compat_flags, compat_ro_flags
	 * when they are updated.
	 *
	 * Because we do not clear the flags for ever, so we needn't use
	 * the lock on the read side.
	 *
	 * We also needn't use the lock when we mount the fs, because
	 * there is no other task which will update the flag.
	 */
	spinlock_t super_lock;
	struct foxfs_super_block *super_copy;
	struct foxfs_super_block *super_for_commit;
	struct super_block *sb;
	struct inode *btree_inode;
	struct mutex tree_log_mutex;
	struct mutex transaction_kthread_mutex;
	struct mutex cleaner_mutex;
	struct mutex chunk_mutex;
	struct mutex remap_mutex;

	/*
	 * This is taken to make sure we don't set block groups ro after the
	 * free space cache has been allocated on them.
	 */
	struct mutex ro_block_group_mutex;

	/*
	 * This is used during read/modify/write to make sure no two ios are
	 * trying to mod the same stripe at the same time.
	 */
	struct foxfs_stripe_hash_table *stripe_hash_table;

	/*
	 * This protects the ordered operations list only while we are
	 * processing all of the entries on it.  This way we make sure the
	 * commit code doesn't find the list temporarily empty because another
	 * function happens to be doing non-waiting preflush before jumping
	 * into the main commit.
	 */
	struct mutex ordered_operations_mutex;

	struct rw_semaphore commit_root_sem;

	struct rw_semaphore cleanup_work_sem;

	struct rw_semaphore subvol_sem;

	spinlock_t trans_lock;
	/*
	 * The reloc mutex goes with the trans lock, it is taken during commit
	 * to protect us from the relocation code.
	 */
	struct mutex reloc_mutex;
	/* Protects setting, clearing and getting fs_info->reloc_ctl. */
	spinlock_t reloc_ctl_lock;

	struct list_head trans_list;
	struct list_head dead_roots;
	struct list_head caching_block_groups;

	spinlock_t delayed_iput_lock;
	struct list_head delayed_iputs;
	atomic_t nr_delayed_iputs;
	wait_queue_head_t delayed_iputs_wait;

	atomic64_t tree_mod_seq;

	/* This protects tree_mod_log and tree_mod_seq_list */
	rwlock_t tree_mod_log_lock;
	struct rb_root tree_mod_log;
	struct list_head tree_mod_seq_list;

	atomic_t async_delalloc_pages;

	/* This is used to protect the following list -- ordered_roots. */
	spinlock_t ordered_root_lock;

	/*
	 * All fs/file tree roots in which there are data=ordered extents
	 * pending writeback are added into this list.
	 *
	 * These can span multiple transactions and basically include every
	 * dirty data page that isn't from nodatacow.
	 */
	struct list_head ordered_roots;

	struct mutex delalloc_root_mutex;
	spinlock_t delalloc_root_lock;
	/* All fs/file tree roots that have delalloc inodes. */
	struct list_head delalloc_roots;

	/*
	 * There is a pool of worker threads for checksumming during writes and
	 * a pool for checksumming after reads.  This is because readers can
	 * run with FS locks held, and the writers may be waiting for those
	 * locks.  We don't want ordering in the pending list to cause
	 * deadlocks, and so the two are serviced separately.
	 *
	 * A third pool does submit_bio to avoid deadlocking with the other two.
	 */
	struct foxfs_workqueue *workers;
	struct foxfs_workqueue *delalloc_workers;
	struct foxfs_workqueue *flush_workers;
	struct workqueue_struct *endio_workers;
	struct workqueue_struct *endio_meta_workers;
	struct workqueue_struct *rmw_workers;
	struct foxfs_workqueue *endio_write_workers;
	struct foxfs_workqueue *caching_workers;

	struct workqueue_struct *fixup_workers;
	struct foxfs_workqueue *delayed_workers;

	struct task_struct *transaction_kthread;
	struct task_struct *cleaner_kthread;
	u32 thread_pool_size;

	struct kobject *space_info_kobj;
	struct kobject *qgroups_kobj;
	struct kobject *discard_kobj;

	/* Track the number of blocks (sectors) read by the filesystem. */
	struct percpu_counter stats_read_blocks;

	/* Used to keep from writing metadata until there is a nice batch */
	struct percpu_counter dirty_metadata_bytes;
	struct percpu_counter delalloc_bytes;
	struct percpu_counter ordered_bytes;
	s32 dirty_metadata_batch;
	s32 delalloc_batch;

	struct percpu_counter evictable_extent_maps;
	u64 em_shrinker_last_root;
	u64 em_shrinker_last_ino;
	atomic64_t em_shrinker_nr_to_scan;
	struct work_struct em_shrinker_work;

	/* Protected by 'trans_lock'. */
	struct list_head dirty_cowonly_roots;

	struct foxfs_fs_devices *fs_devices;

	/*
	 * The space_info list is effectively read only after initial setup.
	 * It is populated at mount time and cleaned up after all block groups
	 * are removed.  RCU is used to protect it.
	 */
	struct list_head space_info;

	struct foxfs_space_info *data_sinfo;

	struct reloc_control *reloc_ctl;

	/* data_alloc_cluster is only used in ssd_spread mode */
	struct foxfs_free_cluster data_alloc_cluster;

	/* All metadata allocations go through this cluster. */
	struct foxfs_free_cluster meta_alloc_cluster;

	/* Auto defrag inodes go here. */
	spinlock_t defrag_inodes_lock;
	struct rb_root defrag_inodes;
	atomic_t defrag_running;

	/* Used to protect avail_{data, metadata, system}_alloc_bits */
	seqlock_t profiles_lock;
	/*
	 * These three are in extended format (availability of single chunks is
	 * denoted by FOXFS_AVAIL_ALLOC_BIT_SINGLE bit, other types are denoted
	 * by corresponding FOXFS_BLOCK_GROUP_* bits)
	 */
	u64 avail_data_alloc_bits;
	u64 avail_metadata_alloc_bits;
	u64 avail_system_alloc_bits;

	/* Balance state */
	spinlock_t balance_lock;
	struct mutex balance_mutex;
	atomic_t balance_pause_req;
	atomic_t balance_cancel_req;
	struct foxfs_balance_control *balance_ctl;
	wait_queue_head_t balance_wait_q;

	/* Cancellation requests for chunk relocation */
	atomic_t reloc_cancel_req;

	u32 data_chunk_allocations;
	u32 metadata_ratio;

	/* Private scrub information */
	struct mutex scrub_lock;
	atomic_t scrubs_running;
	atomic_t scrub_pause_req;
	atomic_t scrubs_paused;
	atomic_t scrub_cancel_req;
	wait_queue_head_t scrub_pause_wait;
	/*
	 * The worker pointers are NULL iff the refcount is 0, ie. scrub is not
	 * running.
	 */
	refcount_t scrub_workers_refcnt;
	struct workqueue_struct *scrub_workers;

	struct foxfs_discard_ctl discard_ctl;

	/* Is qgroup tracking in a consistent state? */
	unsigned long qgroup_flags;

	/* Holds configuration and tracking. Protected by qgroup_lock. */
	struct rb_root qgroup_tree;
	spinlock_t qgroup_lock;

	/*
	 * Protect user change for quota operations. If a transaction is needed,
	 * it must be started before locking this lock.
	 */
	struct mutex qgroup_ioctl_lock;

	/* List of dirty qgroups to be written at next commit. */
	struct list_head dirty_qgroups;

	/* Used by qgroup for an efficient tree traversal. */
	u64 qgroup_seq;

	/* Qgroup rescan items. */
	/* Protects the progress item */
	struct mutex qgroup_rescan_lock;
	struct foxfs_key qgroup_rescan_progress;
	struct foxfs_workqueue *qgroup_rescan_workers;
	struct completion qgroup_rescan_completion;
	struct foxfs_work qgroup_rescan_work;
	/* Protected by qgroup_rescan_lock */
	bool qgroup_rescan_running;
	u8 qgroup_drop_subtree_thres;
	u64 qgroup_enable_gen;

	/*
	 * If this is not 0, then it indicates a serious filesystem error has
	 * happened and it contains that error (negative errno value).
	 */
	int fs_error;

	/* Filesystem state */
	unsigned long fs_state;

	struct foxfs_delayed_root delayed_root;

	/* Entries are eb->start >> nodesize_bits */
	struct xarray buffer_tree;

	/* Next backup root to be overwritten */
	int backup_root_index;
	int use_backup_slot;

	/* Device replace state */
	struct foxfs_dev_replace dev_replace;

	struct semaphore uuid_tree_rescan_sem;

	/* Used to reclaim the metadata space in the background. */
	struct work_struct async_reclaim_work;
	struct work_struct async_data_reclaim_work;
	struct work_struct preempt_reclaim_work;

	/* Reclaim partially filled block groups in the background */
	struct work_struct reclaim_bgs_work;
	/* Protected by unused_bgs_lock. */
	struct list_head reclaim_bgs;
	int bg_reclaim_threshold;

	/* Protects the lists unused_bgs, reclaim_bgs, and fully_remapped_bgs. */
	spinlock_t unused_bgs_lock;
	/* Protected by unused_bgs_lock. */
	struct list_head unused_bgs;
	struct list_head fully_remapped_bgs;
	struct mutex unused_bg_unpin_mutex;
	/* Protect block groups that are going to be deleted */
	struct mutex reclaim_bgs_lock;

	/* Cached block sizes */
	u32 nodesize;
	u32 nodesize_bits;
	u32 sectorsize;
	/* ilog2 of sectorsize, use to avoid 64bit division */
	u32 sectorsize_bits;
	u32 block_min_order;
	u32 block_max_order;
	u32 writeback_bio_size;
	u32 csum_size;
	u32 csums_per_leaf;
	u32 csum_type;

	/*
	 * Maximum size of an extent. FOXFS_MAX_EXTENT_SIZE on regular
	 * filesystem, on zoned it depends on the device constraints.
	 */
	u64 max_extent_size;

	/* Block groups and devices containing active swapfiles. */
	spinlock_t swapfile_pins_lock;
	struct rb_root swapfile_pins;

	/* Type of exclusive operation running, protected by super_lock */
	enum foxfs_exclusive_operation exclusive_operation;

	/*
	 * Zone size > 0 when in ZONED mode, otherwise it's used for a check
	 * if the mode is enabled
	 */
	u64 zone_size;

	/* Constraints for ZONE_APPEND commands: */
	struct queue_limits limits;
	u64 max_zone_append_size;

	struct mutex zoned_meta_io_lock;
	spinlock_t treelog_bg_lock;
	u64 treelog_bg;

	/*
	 * Start of the dedicated data relocation block group, protected by
	 * relocation_bg_lock.
	 */
	spinlock_t relocation_bg_lock;
	u64 data_reloc_bg;
	struct mutex zoned_data_reloc_io_lock;

	struct foxfs_block_group *active_meta_bg;
	struct foxfs_block_group *active_system_bg;

	u64 nr_global_roots;

	spinlock_t zone_active_bgs_lock;
	struct list_head zone_active_bgs;

	/* Updates are not protected by any lock */
	struct foxfs_commit_stats commit_stats;

	/*
	 * Last generation where we dropped a non-relocation root.
	 * Use foxfs_set_last_root_drop_gen() and foxfs_get_last_root_drop_gen()
	 * to change it and to read it, respectively.
	 */
	u64 last_root_drop_gen;

	/*
	 * Annotations for transaction events (structures are empty when
	 * compiled without lockdep).
	 */
	struct lockdep_map foxfs_trans_num_writers_map;
	struct lockdep_map foxfs_trans_num_extwriters_map;
	struct lockdep_map foxfs_state_change_map[4];
	struct lockdep_map foxfs_trans_pending_ordered_map;
	struct lockdep_map foxfs_ordered_extent_map;

#ifdef CONFIG_FOXFS_DEBUG
	spinlock_t ref_verify_lock;
	struct rb_root block_tree;

	struct kobject *debug_kobj;
	struct list_head allocated_roots;

	spinlock_t eb_leak_lock;
	struct list_head allocated_ebs;
#endif

	/* Used by self tests only. */
	bool (*use_bitmap)(struct foxfs_free_space_ctl *ctl,
			   struct foxfs_free_space *info);
};

#define folio_to_inode(_folio)	(FOXFS_I(_Generic((_folio),			\
					  struct folio *: (_folio))->mapping->host))

#define folio_to_fs_info(_folio) (folio_to_inode(_folio)->root->fs_info)

#define inode_to_fs_info(_inode) (FOXFS_I(_Generic((_inode),			\
					   struct inode *: (_inode)))->root->fs_info)

static inline gfp_t foxfs_alloc_write_mask(const struct address_space *mapping)
{
	return mapping_gfp_constraint(mapping, ~__GFP_FS);
}

/* Return the minimal folio size of the fs. */
static inline unsigned int foxfs_min_folio_size(const struct foxfs_fs_info *fs_info)
{
	return 1U << (PAGE_SHIFT + fs_info->block_min_order);
}

static inline u64 foxfs_get_fs_generation(const struct foxfs_fs_info *fs_info)
{
	return READ_ONCE(fs_info->generation);
}

static inline void foxfs_set_fs_generation(struct foxfs_fs_info *fs_info, u64 gen)
{
	WRITE_ONCE(fs_info->generation, gen);
}

static inline u64 foxfs_get_last_trans_committed(const struct foxfs_fs_info *fs_info)
{
	return READ_ONCE(fs_info->last_trans_committed);
}

static inline void foxfs_set_last_trans_committed(struct foxfs_fs_info *fs_info, u64 gen)
{
	WRITE_ONCE(fs_info->last_trans_committed, gen);
}

static inline void foxfs_set_last_root_drop_gen(struct foxfs_fs_info *fs_info,
						u64 gen)
{
	WRITE_ONCE(fs_info->last_root_drop_gen, gen);
}

static inline u64 foxfs_get_last_root_drop_gen(const struct foxfs_fs_info *fs_info)
{
	return READ_ONCE(fs_info->last_root_drop_gen);
}

/*
 * Take the number of bytes to be checksummed and figure out how many leaves
 * it would require to store the csums for that many bytes.
 */
static inline u64 foxfs_csum_bytes_to_leaves(
			const struct foxfs_fs_info *fs_info, u64 csum_bytes)
{
	const u64 num_csums = csum_bytes >> fs_info->sectorsize_bits;

	return DIV_ROUND_UP_ULL(num_csums, fs_info->csums_per_leaf);
}

/*
 * Use this if we would be adding new items, as we could split nodes as we cow
 * down the tree.
 */
static inline u64 foxfs_calc_insert_metadata_size(const struct foxfs_fs_info *fs_info,
						  unsigned num_items)
{
	return (u64)fs_info->nodesize * FOXFS_MAX_LEVEL * 2 * num_items;
}

/*
 * Doing a truncate or a modification won't result in new nodes or leaves, just
 * what we need for COW.
 */
static inline u64 foxfs_calc_metadata_size(const struct foxfs_fs_info *fs_info,
						 unsigned num_items)
{
	return (u64)fs_info->nodesize * FOXFS_MAX_LEVEL * num_items;
}

#define FOXFS_MAX_EXTENT_ITEM_SIZE(r) ((FOXFS_LEAF_DATA_SIZE(r->fs_info) >> 4) - \
					sizeof(struct foxfs_item))

static inline bool foxfs_is_zoned(const struct foxfs_fs_info *fs_info)
{
	return IS_ENABLED(CONFIG_BLK_DEV_ZONED) && fs_info->zone_size > 0;
}

/*
 * Count how many fs_info->max_extent_size cover the @size
 */
static inline u32 count_max_extents(const struct foxfs_fs_info *fs_info, u64 size)
{
#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS
	if (!fs_info)
		return div_u64(size + FOXFS_MAX_EXTENT_SIZE - 1, FOXFS_MAX_EXTENT_SIZE);
#endif

	return div_u64(size + fs_info->max_extent_size - 1, fs_info->max_extent_size);
}

static inline unsigned int foxfs_blocks_per_folio(const struct foxfs_fs_info *fs_info,
						  const struct folio *folio)
{
	return folio_size(folio) >> fs_info->sectorsize_bits;
}

bool __attribute_const__ foxfs_supported_blocksize(u32 blocksize);
bool foxfs_exclop_start(struct foxfs_fs_info *fs_info,
			enum foxfs_exclusive_operation type);
bool foxfs_exclop_start_try_lock(struct foxfs_fs_info *fs_info,
				 enum foxfs_exclusive_operation type);
void foxfs_exclop_start_unlock(struct foxfs_fs_info *fs_info);
void foxfs_exclop_finish(struct foxfs_fs_info *fs_info);
void foxfs_exclop_balance(struct foxfs_fs_info *fs_info,
			  enum foxfs_exclusive_operation op);

int foxfs_check_ioctl_vol_args_path(const struct foxfs_ioctl_vol_args *vol_args);

u16 foxfs_csum_type_size(u16 type);
int foxfs_super_csum_size(const struct foxfs_super_block *s);
const char *foxfs_super_csum_name(u16 csum_type);
size_t __attribute_const__ foxfs_get_num_csums(void);
struct foxfs_csum_ctx {
	u16 csum_type;
	union {
		u32 crc32;
		struct xxh64_state xxh64;
		struct sha256_ctx sha256;
		struct blake2b_ctx blake2b;
	};
};
void foxfs_csum(u16 csum_type, const u8 *data, size_t len, u8 *out);
void foxfs_csum_init(struct foxfs_csum_ctx *ctx, u16 csum_type);
void foxfs_csum_update(struct foxfs_csum_ctx *ctx, const u8 *data, size_t len);
void foxfs_csum_final(struct foxfs_csum_ctx *ctx, u8 *out);

static inline bool foxfs_is_empty_uuid(const u8 *uuid)
{
	return uuid_is_null((const uuid_t *)uuid);
}

/* Compatibility and incompatibility defines */
void __foxfs_set_fs_incompat(struct foxfs_fs_info *fs_info, u64 flag,
			     const char *name);
void __foxfs_clear_fs_incompat(struct foxfs_fs_info *fs_info, u64 flag,
			       const char *name);
void __foxfs_set_fs_compat_ro(struct foxfs_fs_info *fs_info, u64 flag,
			      const char *name);
void __foxfs_clear_fs_compat_ro(struct foxfs_fs_info *fs_info, u64 flag,
				const char *name);

#define __foxfs_fs_incompat(fs_info, flags)				\
	(!!(foxfs_super_incompat_flags((fs_info)->super_copy) & (flags)))

#define __foxfs_fs_compat_ro(fs_info, flags)				\
	(!!(foxfs_super_compat_ro_flags((fs_info)->super_copy) & (flags)))

#define foxfs_set_fs_incompat(__fs_info, opt)				\
	__foxfs_set_fs_incompat((__fs_info), FOXFS_FEATURE_INCOMPAT_##opt, #opt)

#define foxfs_clear_fs_incompat(__fs_info, opt)				\
	__foxfs_clear_fs_incompat((__fs_info), FOXFS_FEATURE_INCOMPAT_##opt, #opt)

#define foxfs_fs_incompat(fs_info, opt)					\
	__foxfs_fs_incompat((fs_info), FOXFS_FEATURE_INCOMPAT_##opt)

#define foxfs_set_fs_compat_ro(__fs_info, opt)				\
	__foxfs_set_fs_compat_ro((__fs_info), FOXFS_FEATURE_COMPAT_RO_##opt, #opt)

#define foxfs_clear_fs_compat_ro(__fs_info, opt)			\
	__foxfs_clear_fs_compat_ro((__fs_info), FOXFS_FEATURE_COMPAT_RO_##opt, #opt)

#define foxfs_fs_compat_ro(fs_info, opt)				\
	__foxfs_fs_compat_ro((fs_info), FOXFS_FEATURE_COMPAT_RO_##opt)

#define foxfs_clear_opt(o, opt)		((o) &= ~FOXFS_MOUNT_##opt)
#define foxfs_set_opt(o, opt)		((o) |= FOXFS_MOUNT_##opt)
#define foxfs_raw_test_opt(o, opt)	((o) & FOXFS_MOUNT_##opt)
#define foxfs_test_opt(fs_info, opt)	((fs_info)->mount_opt & \
					 FOXFS_MOUNT_##opt)

static inline bool foxfs_is_full_ro(const struct foxfs_fs_info *fs_info)
{
	if (!sb_rdonly(fs_info->sb))
		return false;
	if (unlikely(fs_info->mount_opt & FOXFS_MOUNT_FULL_RO_MASK))
		return true;
	return false;
}

static inline bool foxfs_fs_closing(const struct foxfs_fs_info *fs_info)
{
	return unlikely(test_bit(FOXFS_FS_CLOSING_START, &fs_info->flags));
}

static inline bool foxfs_fs_closing_done(const struct foxfs_fs_info *fs_info)
{
	if (foxfs_fs_closing(fs_info) && test_bit(FOXFS_FS_CLOSING_DONE, &fs_info->flags))
		return true;

	return false;
}

/*
 * If we remount the fs to be R/O or umount the fs, the cleaner needn't do
 * anything except sleeping. This function is used to check the status of
 * the fs.
 * We check for FOXFS_FS_STATE_RO to avoid races with a concurrent remount,
 * since setting and checking for SB_RDONLY in the superblock's flags is not
 * atomic.
 */
static inline int foxfs_need_cleaner_sleep(const struct foxfs_fs_info *fs_info)
{
	return test_bit(FOXFS_FS_STATE_RO, &fs_info->fs_state) ||
		foxfs_fs_closing(fs_info);
}

static inline void foxfs_wake_unfinished_drop(struct foxfs_fs_info *fs_info)
{
	clear_and_wake_up_bit(FOXFS_FS_UNFINISHED_DROPS, &fs_info->flags);
}

/*
 * We use the folio owner_2 flag to indicate the folio has blocks that were
 * dirtied without a space reservation and need the writepage fixup before
 * writeback. For bs < folio_size the fixup bitmap tracks the affected
 * blocks.
 */
#define folio_test_fixup_pending(folio) folio_test_owner_2(folio)
#define folio_set_fixup_pending(folio) folio_set_owner_2(folio)
#define folio_clear_fixup_pending(folio) folio_clear_owner_2(folio)

#define FOXFS_FS_ERROR(fs_info)	(READ_ONCE((fs_info)->fs_error))

#define FOXFS_FS_LOG_CLEANUP_ERROR(fs_info)				\
	(unlikely(test_bit(FOXFS_FS_STATE_LOG_CLEANUP_ERROR,		\
			   &(fs_info)->fs_state)))

static inline bool foxfs_is_shutdown(const struct foxfs_fs_info *fs_info)
{
	return unlikely(test_bit(FOXFS_FS_STATE_EMERGENCY_SHUTDOWN, &fs_info->fs_state));
}

static inline void foxfs_force_shutdown(struct foxfs_fs_info *fs_info)
{
	/*
	 * Here we do not want to use handle_fs_error(), which will mark the fs
	 * read-only.
	 * Some call sites like shutdown ioctl will mark the fs shutdown when
	 * the fs is frozen. But thaw path will handle RO and RW fs
	 * differently.
	 *
	 * So here we only mark the fs error without flipping it RO.
	 */
	WRITE_ONCE(fs_info->fs_error, -EIO);
	if (!test_and_set_bit(FOXFS_FS_STATE_EMERGENCY_SHUTDOWN, &fs_info->fs_state)) {
		foxfs_crit(fs_info, "emergency shutdown");
		fserror_report_shutdown(fs_info->sb, GFP_KERNEL);
	}
}

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS

#define EXPORT_FOR_TESTS

static inline bool foxfs_is_testing(const struct foxfs_fs_info *fs_info)
{
	return unlikely(test_bit(FOXFS_FS_STATE_DUMMY_FS_INFO, &fs_info->fs_state));
}

void foxfs_test_destroy_inode(struct inode *inode);

#else

#define EXPORT_FOR_TESTS static

static inline bool foxfs_is_testing(const struct foxfs_fs_info *fs_info)
{
	return false;
}
#endif

#endif
