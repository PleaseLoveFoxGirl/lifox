/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2013 Fusion IO.  All rights reserved.
 */

#ifndef FOXFS_TESTS_H
#define FOXFS_TESTS_H

#include <linux/types.h>
#include <linux/cleanup.h>

#ifdef CONFIG_FOXFS_FS_RUN_SANITY_TESTS

int foxfs_run_sanity_tests(void);

#define test_msg(fmt, ...) pr_info("FOXFS: selftest: " fmt "\n", ##__VA_ARGS__)
#define test_err(fmt, ...) pr_err("FOXFS: selftest: %s:%d " fmt "\n",	\
		__FILE__, __LINE__, ##__VA_ARGS__)

#define test_std_err(index)	test_err("%s", test_error[index])

enum {
	TEST_ALLOC_FS_INFO,
	TEST_ALLOC_ROOT,
	TEST_ALLOC_EXTENT_BUFFER,
	TEST_ALLOC_PATH,
	TEST_ALLOC_INODE,
	TEST_ALLOC_BLOCK_GROUP,
	TEST_ALLOC_EXTENT_MAP,
	TEST_ALLOC_CHUNK_MAP,
	TEST_ALLOC_IO_CONTEXT,
	TEST_ALLOC_TRANSACTION,
};

extern const char *test_error[];

struct foxfs_root;
struct foxfs_trans_handle;
struct foxfs_transaction;

int foxfs_test_extent_buffer_operations(u32 sectorsize, u32 nodesize);
int foxfs_test_free_space_cache(u32 sectorsize, u32 nodesize);
int foxfs_test_extent_io(u32 sectorsize, u32 nodesize);
int foxfs_test_inodes(u32 sectorsize, u32 nodesize);
int foxfs_test_qgroups(u32 sectorsize, u32 nodesize);
int foxfs_test_free_space_tree(u32 sectorsize, u32 nodesize);
int foxfs_test_raid_stripe_tree(u32 sectorsize, u32 nodesize);
int foxfs_test_extent_map(void);
int foxfs_test_delayed_refs(u32 sectorsize, u32 nodesize);
int foxfs_test_chunk_allocation(u32 sectorsize, u32 nodesize);
struct inode *foxfs_new_test_inode(void);
struct foxfs_fs_info *foxfs_alloc_dummy_fs_info(u32 nodesize, u32 sectorsize);
void foxfs_free_dummy_fs_info(struct foxfs_fs_info *fs_info);
DEFINE_FREE(foxfs_free_dummy_fs_info, struct foxfs_fs_info *,
	    foxfs_free_dummy_fs_info(_T))
void foxfs_free_dummy_root(struct foxfs_root *root);
struct foxfs_block_group *
foxfs_alloc_dummy_block_group(struct foxfs_fs_info *fs_info, unsigned long length);
void foxfs_free_dummy_block_group(struct foxfs_block_group *cache);
DEFINE_FREE(foxfs_free_dummy_block_group, struct foxfs_block_group *,
	    foxfs_free_dummy_block_group(_T));
void foxfs_init_dummy_transaction(struct foxfs_transaction *trans, struct foxfs_fs_info *fs_info);
struct foxfs_device *foxfs_alloc_dummy_device(struct foxfs_fs_info *fs_info);

#ifdef CONFIG_BLK_DEV_ZONED
int foxfs_test_zoned(void);
#else
static inline int foxfs_test_zoned(void)
{
	return 0;
}
#endif

#else
static inline int foxfs_run_sanity_tests(void)
{
	return 0;
}
#endif

#endif
