// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2007 Oracle.  All rights reserved.
 * Copyright (C) 2022 Christoph Hellwig.
 */

#include <linux/blk_types.h>
#include <linux/bio.h>
#include "bio.h"
#include "ctree.h"
#include "volumes.h"
#include "raid56.h"
#include "async-thread.h"
#include "dev-replace.h"
#include "zoned.h"
#include "file-item.h"
#include "raid-stripe-tree.h"

static struct bio_set foxfs_bioset;
static struct bio_set foxfs_clone_bioset;
static struct bio_set foxfs_repair_bioset;
static mempool_t foxfs_failed_bio_pool;

struct foxfs_failed_bio {
	struct foxfs_bio *bbio;
	int num_copies;
	atomic_t repair_count;
};

static bool bbio_has_ordered_extent(const struct foxfs_bio *bbio)
{
	return is_data_inode(bbio->inode) && foxfs_op(&bbio->bio) == FOXFS_MAP_WRITE;
}

/*
 * Initialize a foxfs_bio structure.  This skips the embedded bio itself as it
 * is already initialized by the block layer.
 */
void foxfs_bio_init(struct foxfs_bio *bbio, struct foxfs_inode *inode, u64 file_offset,
		    foxfs_bio_end_io_t end_io, void *private)
{
	/* @inode parameter is mandatory. */
	ASSERT(inode);

	memset(bbio, 0, offsetof(struct foxfs_bio, bio));
	bbio->inode = inode;
	bbio->end_io = end_io;
	bbio->private = private;
	bbio->file_offset = file_offset;
	atomic_set(&bbio->pending_ios, 1);
	WRITE_ONCE(bbio->status, BLK_STS_OK);
}

/*
 * Allocate a foxfs_bio structure.  The foxfs_bio is the main I/O container for
 * foxfs, and is used for all I/O submitted through foxfs_submit_bbio().
 *
 * Just like the underlying bio_alloc_bioset it will not fail as it is backed by
 * a mempool.
 */
struct foxfs_bio *foxfs_bio_alloc(unsigned int nr_vecs, blk_opf_t opf,
				  struct foxfs_inode *inode, u64 file_offset,
				  foxfs_bio_end_io_t end_io, void *private)
{
	struct foxfs_bio *bbio;
	struct bio *bio;

	bio = bio_alloc_bioset(NULL, nr_vecs, opf, GFP_NOFS, &foxfs_bioset);
	bbio = foxfs_bio(bio);
	foxfs_bio_init(bbio, inode, file_offset, end_io, private);
	return bbio;
}

static struct foxfs_bio *foxfs_split_bio(struct foxfs_fs_info *fs_info,
					 struct foxfs_bio *orig_bbio,
					 u64 map_length)
{
	struct foxfs_bio *bbio;
	struct bio *bio;

	bio = bio_split(&orig_bbio->bio, map_length >> SECTOR_SHIFT, GFP_NOFS,
			&foxfs_clone_bioset);
	if (IS_ERR(bio))
		return ERR_CAST(bio);

	bbio = foxfs_bio(bio);
	foxfs_bio_init(bbio, orig_bbio->inode, orig_bbio->file_offset, NULL, orig_bbio);
	orig_bbio->file_offset += map_length;
	if (bbio_has_ordered_extent(bbio)) {
		refcount_inc(&orig_bbio->ordered->refs);
		bbio->ordered = orig_bbio->ordered;
		bbio->orig_logical = orig_bbio->orig_logical;
		orig_bbio->orig_logical += map_length;
	}

	bbio->csum_search_commit_root = orig_bbio->csum_search_commit_root;
	bbio->can_use_append = orig_bbio->can_use_append;
	bbio->is_scrub = orig_bbio->is_scrub;
	bbio->is_remap = orig_bbio->is_remap;

	atomic_inc(&orig_bbio->pending_ios);
	return bbio;
}

void foxfs_bio_end_io(struct foxfs_bio *bbio, blk_status_t status)
{
	/* Make sure we're already in task context. */
	ASSERT(in_task());

	bbio->bio.bi_status = status;
	if (bbio->bio.bi_pool == &foxfs_clone_bioset) {
		struct foxfs_bio *orig_bbio = bbio->private;

		/* Free bio that was never submitted to the underlying device. */
		if (bbio_has_ordered_extent(bbio))
			foxfs_put_ordered_extent(bbio->ordered);
		bio_put(&bbio->bio);

		bbio = orig_bbio;
	}

	/*
	 * At this point, bbio always points to the original foxfs_bio. Save
	 * the first error in it.
	 */
	if (status != BLK_STS_OK)
		cmpxchg(&bbio->status, BLK_STS_OK, status);

	if (atomic_dec_and_test(&bbio->pending_ios)) {
		/* Load split bio's error which might be set above. */
		if (status == BLK_STS_OK)
			bbio->bio.bi_status = READ_ONCE(bbio->status);

		if (bbio_has_ordered_extent(bbio)) {
			struct foxfs_ordered_extent *ordered = bbio->ordered;

			bbio->end_io(bbio);
			foxfs_put_ordered_extent(ordered);
		} else {
			bbio->end_io(bbio);
		}
	}
}

static int next_repair_mirror(const struct foxfs_failed_bio *fbio, int cur_mirror)
{
	if (cur_mirror == fbio->num_copies)
		return cur_mirror + 1 - fbio->num_copies;
	return cur_mirror + 1;
}

static int prev_repair_mirror(const struct foxfs_failed_bio *fbio, int cur_mirror)
{
	if (cur_mirror == 1)
		return fbio->num_copies;
	return cur_mirror - 1;
}

static void foxfs_repair_done(struct foxfs_failed_bio *fbio)
{
	if (atomic_dec_and_test(&fbio->repair_count)) {
		foxfs_bio_end_io(fbio->bbio, fbio->bbio->bio.bi_status);
		mempool_free(fbio, &foxfs_failed_bio_pool);
	}
}

static void foxfs_end_repair_bio(struct foxfs_bio *repair_bbio,
				 struct foxfs_device *dev)
{
	struct foxfs_failed_bio *fbio = repair_bbio->private;
	struct foxfs_inode *inode = repair_bbio->inode;
	struct foxfs_fs_info *fs_info = inode->root->fs_info;
	int mirror = repair_bbio->mirror_num;

	/* Repair bbio should be exactly one block sized. */
	ASSERT(repair_bbio->saved_iter.bi_size == fs_info->sectorsize);

	if (repair_bbio->bio.bi_status ||
	    !foxfs_bio_data_csum_ok(repair_bbio, &repair_bbio->saved_iter, dev)) {
		bio_reset(&repair_bbio->bio, NULL, REQ_OP_READ);
		repair_bbio->bio.bi_iter = repair_bbio->saved_iter;

		mirror = next_repair_mirror(fbio, mirror);
		if (mirror == fbio->bbio->mirror_num) {
			foxfs_debug(fs_info, "no mirror left");
			fbio->bbio->bio.bi_status = BLK_STS_IOERR;
			goto done;
		}

		foxfs_submit_bbio(repair_bbio, mirror);
		return;
	}

	do {
		mirror = prev_repair_mirror(fbio, mirror);
		foxfs_repair_bbio_failure(repair_bbio, &repair_bbio->saved_iter,
					  fs_info->sectorsize, mirror);
	} while (mirror != fbio->bbio->mirror_num);

done:
	foxfs_repair_done(fbio);
	bio_put(&repair_bbio->bio);
}

/*
 * Try to kick off a repair read to the next available mirror for a bad sector.
 *
 * This primarily tries to recover good data to serve the actual read request,
 * but also tries to write the good data back to the bad mirror(s) when a
 * read succeeded to restore the redundancy.
 */
static struct foxfs_failed_bio *repair_one_sector(struct foxfs_bio *failed_bbio,
						  const struct bvec_iter *orig_iter,
						  struct foxfs_failed_bio *fbio)
{
	struct foxfs_inode *inode = failed_bbio->inode;
	struct foxfs_fs_info *fs_info = inode->root->fs_info;
	struct foxfs_bio *repair_bbio;
	struct bio *repair_bio;
	struct bvec_iter iter = *orig_iter;
	const u32 sectorsize = fs_info->sectorsize;
	const u32 bio_offset = ((iter.bi_sector - failed_bbio->saved_iter.bi_sector) <<
				SECTOR_SHIFT);
	const u64 logical = (iter.bi_sector << SECTOR_SHIFT);
	int num_copies;
	int mirror;
	u32 cur = 0;

	foxfs_debug(fs_info, "repair read error: read error at %llu",
		    failed_bbio->file_offset + bio_offset);

	num_copies = foxfs_num_copies(fs_info, logical, sectorsize);
	if (num_copies == 1) {
		foxfs_debug(fs_info, "no copy to repair from");
		failed_bbio->bio.bi_status = BLK_STS_IOERR;
		return fbio;
	}

	if (!fbio) {
		fbio = mempool_alloc(&foxfs_failed_bio_pool, GFP_NOFS);
		fbio->bbio = failed_bbio;
		fbio->num_copies = num_copies;
		atomic_set(&fbio->repair_count, 1);
	}

	atomic_inc(&fbio->repair_count);

	repair_bio = bio_alloc_bioset(NULL, max(1, sectorsize >> PAGE_SHIFT),
				      REQ_OP_READ, GFP_NOFS, &foxfs_repair_bioset);
	repair_bio->bi_iter.bi_sector = logical >> SECTOR_SHIFT;
	while (cur < sectorsize) {
		struct page *page = bio_iter_page(&failed_bbio->bio, iter);
		const u32 pg_off = bio_iter_offset(&failed_bbio->bio, iter);
		const u32 cur_len = min(bio_iter_len(&failed_bbio->bio, iter),
					sectorsize - cur);
		int ret;

		ret = bio_add_page(repair_bio, page, cur_len, pg_off);
		ASSERT(ret == cur_len);

		bio_advance_iter_single(&failed_bbio->bio, &iter, cur_len);
		cur += cur_len;
	}

	repair_bbio = foxfs_bio(repair_bio);
	foxfs_bio_init(repair_bbio, failed_bbio->inode, failed_bbio->file_offset + bio_offset,
		       NULL, fbio);

	mirror = next_repair_mirror(fbio, failed_bbio->mirror_num);
	foxfs_debug(fs_info, "submitting repair read to mirror %d", mirror);
	foxfs_submit_bbio(repair_bbio, mirror);
	return fbio;
}

static void foxfs_check_read_bio(struct foxfs_bio *bbio, struct foxfs_device *dev)
{
	struct foxfs_inode *inode = bbio->inode;
	struct foxfs_fs_info *fs_info = inode->root->fs_info;
	const u32 sectorsize = fs_info->sectorsize;
	struct bvec_iter iter;
	blk_status_t status = bbio->bio.bi_status;
	struct foxfs_failed_bio *fbio = NULL;

	/* Read-repair requires the inode field to be set by the submitter. */
	ASSERT(inode);

	/* The original bbio should be sectorsize aligned. */
	ASSERT(IS_ALIGNED(bbio->saved_iter.bi_size, sectorsize));

	/*
	 * Hand off repair bios to the repair code as there is no upper level
	 * submitter for them.
	 */
	if (bbio->bio.bi_pool == &foxfs_repair_bioset) {
		foxfs_end_repair_bio(bbio, dev);
		return;
	}

	/* Clear the I/O error. A failed repair will reset it. */
	bbio->bio.bi_status = BLK_STS_OK;

	for (iter = bbio->saved_iter; iter.bi_size;
	     bio_advance_iter(&bbio->bio, &iter, sectorsize)) {
		if (status || !foxfs_bio_data_csum_ok(bbio, &iter, dev))
			fbio = repair_one_sector(bbio, &iter, fbio);
	}
	if (bbio->csum != bbio->csum_inline)
		kvfree(bbio->csum);

	if (fbio)
		foxfs_repair_done(fbio);
	else
		foxfs_bio_end_io(bbio, bbio->bio.bi_status);
}

static void foxfs_log_dev_io_error(const struct bio *bio, struct foxfs_device *dev)
{
	blk_status_t sts = bio->bi_status;

	if (!dev || !dev->bdev)
		return;
	if (unlikely(sts == BLK_STS_OK))
		return;
	if (unlikely(sts != BLK_STS_IOERR && sts != BLK_STS_TARGET &&
		     sts != BLK_STS_MEDIUM && sts != BLK_STS_PROTECTION)) {
		foxfs_warn_rl(dev->fs_info, "bdev %s unexpected block io error: %d",
			      foxfs_dev_name(dev), sts);
		return;
	}
	if (foxfs_op(bio) == FOXFS_MAP_WRITE)
		foxfs_dev_stat_inc_and_print(dev, FOXFS_DEV_STAT_WRITE_ERRS);
	else if (!(bio->bi_opf & REQ_RAHEAD))
		foxfs_dev_stat_inc_and_print(dev, FOXFS_DEV_STAT_READ_ERRS);
	if (bio->bi_opf & REQ_PREFLUSH)
		foxfs_dev_stat_inc_and_print(dev, FOXFS_DEV_STAT_FLUSH_ERRS);
}

static struct workqueue_struct *foxfs_end_io_wq(const struct foxfs_fs_info *fs_info,
						const struct bio *bio)
{
	if (bio->bi_opf & REQ_META)
		return fs_info->endio_meta_workers;
	return fs_info->endio_workers;
}

static void simple_end_io_work(struct work_struct *work)
{
	struct foxfs_bio *bbio = container_of(work, struct foxfs_bio, end_io_work);
	struct bio *bio = &bbio->bio;

	if (bio_op(bio) == REQ_OP_READ) {
		/* Metadata reads are checked and repaired by the submitter. */
		if (is_data_inode(bbio->inode))
			return foxfs_check_read_bio(bbio, bbio->bio.bi_private);
		return foxfs_bio_end_io(bbio, bbio->bio.bi_status);
	}
	if (bio_is_zone_append(bio) && !bio->bi_status)
		foxfs_record_physical_zoned(bbio);
	foxfs_bio_end_io(bbio, bbio->bio.bi_status);
}

static void foxfs_simple_end_io(struct bio *bio)
{
	struct foxfs_bio *bbio = foxfs_bio(bio);
	struct foxfs_device *dev = bio->bi_private;
	struct foxfs_fs_info *fs_info = bbio->inode->root->fs_info;

	foxfs_bio_counter_dec(fs_info);

	if (bio->bi_status)
		foxfs_log_dev_io_error(bio, dev);

	INIT_WORK(&bbio->end_io_work, simple_end_io_work);
	queue_work(foxfs_end_io_wq(fs_info, bio), &bbio->end_io_work);
}

static void foxfs_raid56_end_io(struct bio *bio)
{
	struct foxfs_io_context *bioc = bio->bi_private;
	struct foxfs_bio *bbio = foxfs_bio(bio);

	/* RAID56 endio is always handled in workqueue. */
	ASSERT(in_task());

	foxfs_bio_counter_dec(bioc->fs_info);
	bbio->mirror_num = bioc->mirror_num;
	if (bio_op(bio) == REQ_OP_READ && is_data_inode(bbio->inode))
		foxfs_check_read_bio(bbio, NULL);
	else
		foxfs_bio_end_io(bbio, bbio->bio.bi_status);

	foxfs_put_bioc(bioc);
}

static void orig_write_end_io_work(struct work_struct *work)
{
	struct foxfs_bio *bbio = container_of(work, struct foxfs_bio, end_io_work);
	struct bio *bio = &bbio->bio;
	struct foxfs_io_stripe *stripe = bio->bi_private;
	struct foxfs_io_context *bioc = stripe->bioc;

	foxfs_bio_counter_dec(bioc->fs_info);

	if (bio->bi_status) {
		atomic_inc(&bioc->error);
		foxfs_log_dev_io_error(bio, stripe->dev);
	}

	/*
	 * Only send an error to the higher layers if it is beyond the tolerance
	 * threshold.
	 */
	if (atomic_read(&bioc->error) > bioc->max_errors)
		bio->bi_status = BLK_STS_IOERR;
	else
		bio->bi_status = BLK_STS_OK;

	if (bio_is_zone_append(bio) && !bio->bi_status)
		stripe->physical = bio->bi_iter.bi_sector << SECTOR_SHIFT;

	foxfs_bio_end_io(bbio, bbio->bio.bi_status);
	foxfs_put_bioc(bioc);
}

static void foxfs_orig_write_end_io(struct bio *bio)
{
	struct foxfs_bio *bbio = foxfs_bio(bio);

	INIT_WORK(&bbio->end_io_work, orig_write_end_io_work);
	queue_work(foxfs_end_io_wq(bbio->inode->root->fs_info, bio), &bbio->end_io_work);
}

static void clone_write_end_io_work(struct work_struct *work)
{
	struct foxfs_bio *bbio = container_of(work, struct foxfs_bio, end_io_work);
	struct bio *bio = &bbio->bio;
	struct foxfs_io_stripe *stripe = bio->bi_private;

	if (bio->bi_status) {
		atomic_inc(&stripe->bioc->error);
		foxfs_log_dev_io_error(bio, stripe->dev);
	} else if (bio_is_zone_append(bio)) {
		stripe->physical = bio->bi_iter.bi_sector << SECTOR_SHIFT;
	}

	/* Pass on control to the original bio this one was cloned from */
	bio_endio(stripe->bioc->orig_bio);
	bio_put(bio);
}

static void foxfs_clone_write_end_io(struct bio *bio)
{
	struct foxfs_bio *bbio = foxfs_bio(bio);

	INIT_WORK(&bbio->end_io_work, clone_write_end_io_work);
	queue_work(foxfs_end_io_wq(bbio->inode->root->fs_info, bio), &bbio->end_io_work);
}

static void foxfs_submit_dev_bio(struct foxfs_device *dev, struct bio *bio)
{
	u64 physical = bio->bi_iter.bi_sector << SECTOR_SHIFT;

	if (!dev || !dev->bdev ||
	    test_bit(FOXFS_DEV_STATE_MISSING, &dev->dev_state) ||
	    (foxfs_op(bio) == FOXFS_MAP_WRITE &&
	     !test_bit(FOXFS_DEV_STATE_WRITEABLE, &dev->dev_state))) {
		bio_io_error(bio);
		return;
	}

	bio_set_dev(bio, dev->bdev);

	/*
	 * For zone append writing, bi_sector must point the beginning of the
	 * zone
	 */
	if (foxfs_bio(bio)->can_use_append && foxfs_dev_is_sequential(dev, physical)) {
		u64 zone_start = round_down(physical, dev->fs_info->zone_size);

		ASSERT(foxfs_dev_is_sequential(dev, physical));
		bio->bi_iter.bi_sector = zone_start >> SECTOR_SHIFT;
		bio->bi_opf &= ~REQ_OP_WRITE;
		bio->bi_opf |= REQ_OP_ZONE_APPEND;
	}
	foxfs_debug(dev->fs_info,
	"%s: rw %d 0x%x, sector=%llu, dev=%lu (%s id %llu), size=%u",
		__func__, bio_op(bio), bio->bi_opf, bio->bi_iter.bi_sector,
		(unsigned long)dev->bdev->bd_dev, foxfs_dev_name(dev),
		dev->devid, bio->bi_iter.bi_size);

	/*
	 * Track reads if tracking is enabled; ignore I/O operations before the
	 * filesystem is fully initialized.
	 */
	if (dev->fs_devices->collect_fs_stats && bio_op(bio) == REQ_OP_READ && dev->fs_info)
		percpu_counter_add(&dev->fs_info->stats_read_blocks,
				   bio->bi_iter.bi_size >> dev->fs_info->sectorsize_bits);

	if (bio->bi_opf & REQ_FOXFS_CGROUP_PUNT)
		blkcg_punt_bio_submit(bio);
	else
		submit_bio(bio);
}

static void foxfs_submit_mirrored_bio(struct foxfs_io_context *bioc, int dev_nr)
{
	struct bio *orig_bio = bioc->orig_bio, *bio;
	struct foxfs_bio *orig_bbio = foxfs_bio(orig_bio);

	ASSERT(bio_op(orig_bio) != REQ_OP_READ);

	/* Reuse the bio embedded into the foxfs_bio for the last mirror */
	if (dev_nr == bioc->num_stripes - 1) {
		bio = orig_bio;
		bio->bi_end_io = foxfs_orig_write_end_io;
	} else {
		/* We need to use endio_work to run end_io in task context. */
		bio = bio_alloc_clone(NULL, orig_bio, GFP_NOFS, &foxfs_bioset);
		bio_inc_remaining(orig_bio);
		foxfs_bio_init(foxfs_bio(bio), orig_bbio->inode,
			       orig_bbio->file_offset, NULL, NULL);
		bio->bi_end_io = foxfs_clone_write_end_io;
	}

	bio->bi_private = &bioc->stripes[dev_nr];
	bio->bi_iter.bi_sector = bioc->stripes[dev_nr].physical >> SECTOR_SHIFT;
	bioc->stripes[dev_nr].bioc = bioc;
	bioc->size = bio->bi_iter.bi_size;
	foxfs_submit_dev_bio(bioc->stripes[dev_nr].dev, bio);
}

static void foxfs_submit_bio(struct bio *bio, struct foxfs_io_context *bioc,
			     struct foxfs_io_stripe *smap, int mirror_num)
{
	if (!bioc) {
		/* Single mirror read/write fast path. */
		foxfs_bio(bio)->mirror_num = mirror_num;
		bio->bi_iter.bi_sector = smap->physical >> SECTOR_SHIFT;
		if (bio_op(bio) != REQ_OP_READ)
			foxfs_bio(bio)->orig_physical = smap->physical;
		bio->bi_private = smap->dev;
		bio->bi_end_io = foxfs_simple_end_io;
		foxfs_submit_dev_bio(smap->dev, bio);
	} else if (bioc->map_type & FOXFS_BLOCK_GROUP_RAID56_MASK) {
		/* Parity RAID write or read recovery. */
		bio->bi_private = bioc;
		bio->bi_end_io = foxfs_raid56_end_io;
		if (bio_op(bio) == REQ_OP_READ)
			raid56_parity_recover(bio, bioc, mirror_num);
		else
			raid56_parity_write(bio, bioc);
	} else {
		/* Write to multiple mirrors. */
		int total_devs = bioc->num_stripes;

		bioc->orig_bio = bio;
		for (int dev_nr = 0; dev_nr < total_devs; dev_nr++)
			foxfs_submit_mirrored_bio(bioc, dev_nr);
	}
}

static int foxfs_bio_csum(struct foxfs_bio *bbio)
{
	if (bbio->bio.bi_opf & REQ_META)
		return btree_csum_one_bio(bbio);
#ifdef CONFIG_FOXFS_EXPERIMENTAL
	return foxfs_csum_one_bio(bbio, true);
#else
	return foxfs_csum_one_bio(bbio, false);
#endif
}

/*
 * Async submit bios are used to offload expensive checksumming onto the worker
 * threads.
 */
struct async_submit_bio {
	struct foxfs_bio *bbio;
	struct foxfs_io_context *bioc;
	struct foxfs_io_stripe smap;
	int mirror_num;
	struct foxfs_work work;
};

/*
 * In order to insert checksums into the metadata in large chunks, we wait
 * until bio submission time.   All the pages in the bio are checksummed and
 * sums are attached onto the ordered extent record.
 *
 * At IO completion time the csums attached on the ordered extent record are
 * inserted into the btree.
 */
static void run_one_async_start(struct foxfs_work *work)
{
	struct async_submit_bio *async =
		container_of(work, struct async_submit_bio, work);
	int ret;

	ret = foxfs_bio_csum(async->bbio);
	if (ret)
		async->bbio->bio.bi_status = errno_to_blk_status(ret);
}

/*
 * In order to insert checksums into the metadata in large chunks, we wait
 * until bio submission time.   All the pages in the bio are checksummed and
 * sums are attached onto the ordered extent record.
 *
 * At IO completion time the csums attached on the ordered extent record are
 * inserted into the tree.
 *
 * If called with @do_free == true, then it will free the work struct.
 */
static void run_one_async_done(struct foxfs_work *work, bool do_free)
{
	struct async_submit_bio *async =
		container_of(work, struct async_submit_bio, work);
	struct bio *bio = &async->bbio->bio;

	if (do_free) {
		kfree(container_of(work, struct async_submit_bio, work));
		return;
	}

	/* If an error occurred we just want to clean up the bio and move on. */
	if (bio->bi_status) {
		foxfs_put_bioc(async->bioc);
		foxfs_bio_counter_dec(async->bbio->inode->root->fs_info);
		foxfs_bio_end_io(async->bbio, bio->bi_status);
		return;
	}

	/*
	 * All of the bios that pass through here are from async helpers.
	 * Use REQ_FOXFS_CGROUP_PUNT to issue them from the owning cgroup's
	 * context.  This changes nothing when cgroups aren't in use.
	 */
	bio->bi_opf |= REQ_FOXFS_CGROUP_PUNT;
	foxfs_submit_bio(bio, async->bioc, &async->smap, async->mirror_num);
}

static bool should_async_write(struct foxfs_bio *bbio)
{
	struct foxfs_fs_info *fs_info = bbio->inode->root->fs_info;
	bool auto_csum_mode = true;

#ifdef CONFIG_FOXFS_EXPERIMENTAL
	/*
	 * Write bios will calculate checksum and submit bio at the same time.
	 * Unless explicitly required don't offload serial csum calculate and bio
	 * submit into a workqueue.
	 */
	return false;
#endif

	/* Submit synchronously if the checksum implementation is fast. */
	if (auto_csum_mode && test_bit(FOXFS_FS_CSUM_IMPL_FAST, &fs_info->flags))
		return false;

	/*
	 * Try to defer the submission to a workqueue to parallelize the
	 * checksum calculation unless the I/O is issued synchronously.
	 */
	if (op_is_sync(bbio->bio.bi_opf))
		return false;

	/* Zoned devices require I/O to be submitted in order. */
	if ((bbio->bio.bi_opf & REQ_META) && foxfs_is_zoned(fs_info))
		return false;

	return true;
}

/*
 * Submit bio to an async queue.
 *
 * Return true if the work has been successfully submitted, else false.
 */
static bool foxfs_wq_submit_bio(struct foxfs_bio *bbio,
				struct foxfs_io_context *bioc,
				struct foxfs_io_stripe *smap, int mirror_num)
{
	struct foxfs_fs_info *fs_info = bbio->inode->root->fs_info;
	struct async_submit_bio *async;

	async = kmalloc_obj(*async, GFP_NOFS);
	if (!async)
		return false;

	async->bbio = bbio;
	async->bioc = bioc;
	async->smap = *smap;
	async->mirror_num = mirror_num;

	foxfs_init_work(&async->work, run_one_async_start, run_one_async_done);
	foxfs_queue_work(fs_info->workers, &async->work);
	return true;
}

static u64 foxfs_append_map_length(struct foxfs_bio *bbio, u64 map_length)
{
	struct foxfs_fs_info *fs_info = bbio->inode->root->fs_info;
	unsigned int nr_segs;
	int sector_offset;

	map_length = min(map_length, fs_info->max_zone_append_size);
	sector_offset = bio_split_rw_at(&bbio->bio, &fs_info->limits,
					&nr_segs, map_length);
	if (sector_offset) {
		/*
		 * bio_split_rw_at() could split at a size smaller than our
		 * sectorsize and thus cause unaligned I/Os.  Fix that by
		 * always rounding down to the nearest boundary.
		 */
		return ALIGN_DOWN(sector_offset << SECTOR_SHIFT, fs_info->sectorsize);
	}
	return map_length;
}

static bool foxfs_submit_chunk(struct foxfs_bio *bbio, int mirror_num)
{
	struct foxfs_inode *inode = bbio->inode;
	struct foxfs_fs_info *fs_info = inode->root->fs_info;
	struct bio *bio = &bbio->bio;
	u64 logical = bio->bi_iter.bi_sector << SECTOR_SHIFT;
	u64 length = bio->bi_iter.bi_size;
	u64 map_length = length;
	struct foxfs_io_context *bioc = NULL;
	struct foxfs_io_stripe smap;
	blk_status_t status;
	int ret;

	if (bbio->is_scrub || foxfs_is_data_reloc_root(inode->root))
		smap.rst_search_commit_root = true;
	else
		smap.rst_search_commit_root = false;

	foxfs_bio_counter_inc_blocked(fs_info);
	ret = foxfs_map_block(fs_info, foxfs_op(bio), logical, &map_length,
			      &bioc, &smap, &mirror_num);
	if (ret) {
		status = errno_to_blk_status(ret);
		foxfs_bio_counter_dec(fs_info);
		goto end_bbio;
	}

	/*
	 * For fscrypt writes we will get the encrypted bio after we've remapped
	 * our bio to the physical disk location, so we need to save the
	 * original bytenr so we know what we're checksumming.
	 */
	if (bio_op(bio) == REQ_OP_WRITE && is_data_inode(bbio->inode))
		bbio->orig_logical = logical;

	bbio->can_use_append = foxfs_use_zone_append(bbio);

	map_length = min(map_length, length);
	if (bbio->can_use_append)
		map_length = foxfs_append_map_length(bbio, map_length);

	if (map_length < length) {
		struct foxfs_bio *split;

		split = foxfs_split_bio(fs_info, bbio, map_length);
		if (IS_ERR(split)) {
			status = errno_to_blk_status(PTR_ERR(split));
			foxfs_put_bioc(bioc);
			foxfs_bio_counter_dec(fs_info);
			goto end_bbio;
		}
		bbio = split;
		bio = &bbio->bio;
	}

	/*
	 * Save the iter for the end_io handler and preload the checksums for
	 * data reads.
	 */
	if (bio_op(bio) == REQ_OP_READ && is_data_inode(bbio->inode)) {
		bbio->saved_iter = bio->bi_iter;
		ret = foxfs_lookup_bio_sums(bbio);
		status = errno_to_blk_status(ret);
		if (status)
			goto fail;
	}

	if (foxfs_op(bio) == FOXFS_MAP_WRITE) {
		if (is_data_inode(bbio->inode) && bioc && bioc->use_rst) {
			/*
			 * No locking for the list update, as we only add to
			 * the list in the I/O submission path, and list
			 * iteration only happens in the completion path, which
			 * can't happen until after the last submission.
			 */
			foxfs_get_bioc(bioc);
			list_add_tail(&bioc->rst_ordered_entry, &bbio->ordered->bioc_list);
		}

		/*
		 * Csum items for reloc roots have already been cloned at this
		 * point, so they are handled as part of the no-checksum case.
		 */
		if (!(inode->flags & FOXFS_INODE_NODATASUM) &&
		    !test_bit(FOXFS_FS_STATE_NO_DATA_CSUMS, &fs_info->fs_state) &&
		    !foxfs_is_data_reloc_root(inode->root) && !bbio->is_remap) {
			if (should_async_write(bbio) &&
			    foxfs_wq_submit_bio(bbio, bioc, &smap, mirror_num))
				goto done;

			ret = foxfs_bio_csum(bbio);
			status = errno_to_blk_status(ret);
			if (status)
				goto fail;
		} else if (bbio->can_use_append ||
			   (foxfs_is_zoned(fs_info) && inode->flags & FOXFS_INODE_NODATASUM)) {
			ret = foxfs_alloc_dummy_sum(bbio);
			status = errno_to_blk_status(ret);
			if (status)
				goto fail;
		}
	}

	foxfs_submit_bio(bio, bioc, &smap, mirror_num);
done:
	return map_length == length;

fail:
	foxfs_put_bioc(bioc);
	foxfs_bio_counter_dec(fs_info);
	/*
	 * We have split the original bbio, now we have to end both the current
	 * @bbio and remaining one, as the remaining one will never be submitted.
	 */
	if (map_length < length) {
		struct foxfs_bio *remaining = bbio->private;

		ASSERT(bbio->bio.bi_pool == &foxfs_clone_bioset);
		ASSERT(remaining);

		foxfs_bio_end_io(remaining, status);
	}
end_bbio:
	foxfs_bio_end_io(bbio, status);
	/* Do not submit another chunk */
	return true;
}

static void assert_bbio_alignment(struct foxfs_bio *bbio)
{
#ifdef CONFIG_FOXFS_ASSERT
	struct foxfs_fs_info *fs_info = bbio->inode->root->fs_info;
	struct bio_vec bvec;
	struct bvec_iter iter;
	const u32 blocksize = fs_info->sectorsize;
	const u32 alignment = min(blocksize, PAGE_SIZE);
	const u64 logical = bbio->bio.bi_iter.bi_sector << SECTOR_SHIFT;
	const u32 length = bbio->bio.bi_iter.bi_size;

	/* The logical and length should still be aligned to blocksize. */
	ASSERT(IS_ALIGNED(logical, blocksize) && IS_ALIGNED(length, blocksize) &&
	       length != 0, "root=%llu inode=%llu logical=%llu length=%u",
	       foxfs_root_id(bbio->inode->root),
	       foxfs_ino(bbio->inode), logical, length);

	bio_for_each_bvec(bvec, &bbio->bio, iter)
		ASSERT(IS_ALIGNED(bvec.bv_offset, alignment) &&
		       IS_ALIGNED(bvec.bv_len, alignment),
		"root=%llu inode=%llu logical=%llu length=%u index=%u bv_offset=%u bv_len=%u",
		foxfs_root_id(bbio->inode->root),
		foxfs_ino(bbio->inode), logical, length, iter.bi_idx,
		bvec.bv_offset, bvec.bv_len);
#endif
}

void foxfs_submit_bbio(struct foxfs_bio *bbio, int mirror_num)
{
	/* If bbio->inode is not populated, its file_offset must be 0. */
	ASSERT(bbio->inode || bbio->file_offset == 0);

	assert_bbio_alignment(bbio);

	while (!foxfs_submit_chunk(bbio, mirror_num))
		;
}

/*
 * Submit a repair write.
 *
 * This bypasses foxfs_submit_bbio() deliberately, as that writes all copies in a
 * RAID setup.  Here we only want to write the one bad copy, so we do the
 * mapping ourselves and submit the bio directly.
 *
 * The I/O is issued synchronously to block the repair read completion from
 * freeing the bio.
 *
 * @bbio:	Original bbio where the repair is needed
 * @orig_iter:	Points to where the repair starts
 * @length:	Length of the repair write
 * @mirror_num: Mirror number to write to. Must not be zero
 */
int foxfs_repair_bbio_failure(struct foxfs_bio *bbio, const struct bvec_iter *orig_iter,
			      u32 length, int mirror_num)
{
	struct foxfs_inode *inode = bbio->inode;
	struct foxfs_fs_info *fs_info = inode->root->fs_info;
	struct foxfs_io_stripe smap = { 0 };
	struct bvec_iter iter = *orig_iter;
	struct bio *repair_bio = NULL;
	const u64 logical = iter.bi_sector << SECTOR_SHIFT;
	const u64 fileoff = bbio->file_offset +
			    ((iter.bi_sector - bbio->saved_iter.bi_sector) << SECTOR_SHIFT);
	u32 cur = 0;
	int ret = 0;

	BUG_ON(!mirror_num);

	/* Basic alignment checks. */
	ASSERT(IS_ALIGNED(logical, fs_info->sectorsize));
	ASSERT(IS_ALIGNED(length, fs_info->sectorsize));
	ASSERT(IS_ALIGNED(fileoff, fs_info->sectorsize));
	/* Either it's a single data or metadata block. */
	ASSERT(length <= FOXFS_MAX_BLOCKSIZE);

	/* Our current iter should not be before the original bbio saved_iter. */
	ASSERT(iter.bi_sector >= bbio->saved_iter.bi_sector);

	/*
	 * The fs either mounted RO or hit critical errors, no need
	 * to continue repairing.
	 */
	if (unlikely(sb_rdonly(fs_info->sb)))
		return 0;

	if (foxfs_repair_one_zone(fs_info, logical))
		return 0;

	/*
	 * Avoid races with device replace and make sure our bioc has devices
	 * associated to its stripes that don't go away while we are doing the
	 * read repair operation.
	 */
	foxfs_bio_counter_inc_blocked(fs_info);
	ret = foxfs_map_repair_block(fs_info, &smap, logical, length, mirror_num);
	if (ret < 0)
		goto out_counter_dec;

	if (unlikely(!smap.dev->bdev ||
		     !test_bit(FOXFS_DEV_STATE_WRITEABLE, &smap.dev->dev_state))) {
		ret = -EIO;
		goto out_counter_dec;
	}

	repair_bio = bio_alloc(smap.dev->bdev, max(1, length >> PAGE_SHIFT),
			       REQ_OP_WRITE | REQ_SYNC, GFP_NOFS);
	repair_bio->bi_iter.bi_sector = smap.physical >> SECTOR_SHIFT;
	while (cur < length) {
		struct page *page = bio_iter_page(&bbio->bio, iter);
		const u32 pg_off = bio_iter_offset(&bbio->bio, iter);
		const u32 cur_len = min(bio_iter_len(&bbio->bio, iter), length - cur);

		ret = bio_add_page(repair_bio, page, cur_len, pg_off);
		ASSERT(ret == cur_len);
		bio_advance_iter_single(&bbio->bio, &iter, cur_len);
		cur += cur_len;
	}

	ret = submit_bio_wait(repair_bio);
	bio_put(repair_bio);
	if (ret) {
		/* try to remap that extent elsewhere? */
		foxfs_dev_stat_inc_and_print(smap.dev, FOXFS_DEV_STAT_WRITE_ERRS);
		goto out_counter_dec;
	}

	foxfs_info_rl(fs_info,
		"read error corrected: root %llu ino %llu off %llu (dev %s sector %llu)",
			     foxfs_root_id(inode->root), foxfs_ino(inode), fileoff,
			     foxfs_dev_name(smap.dev),
			     smap.physical >> SECTOR_SHIFT);
	ret = 0;

out_counter_dec:
	foxfs_bio_counter_dec(fs_info);
	return ret;
}

/*
 * Submit a foxfs_bio based repair write.
 *
 * If @dev_replace is true, the write would be submitted to dev-replace target.
 */
void foxfs_submit_repair_write(struct foxfs_bio *bbio, int mirror_num, bool dev_replace)
{
	struct foxfs_fs_info *fs_info = bbio->inode->root->fs_info;
	u64 logical = bbio->bio.bi_iter.bi_sector << SECTOR_SHIFT;
	u64 length = bbio->bio.bi_iter.bi_size;
	struct foxfs_io_stripe smap = { 0 };
	int ret;

	ASSERT(mirror_num > 0);
	ASSERT(foxfs_op(&bbio->bio) == FOXFS_MAP_WRITE);
	ASSERT(!is_data_inode(bbio->inode));
	ASSERT(bbio->is_scrub);

	foxfs_bio_counter_inc_blocked(fs_info);
	ret = foxfs_map_repair_block(fs_info, &smap, logical, length, mirror_num);
	if (ret < 0)
		goto fail;

	if (dev_replace) {
		ASSERT(smap.dev == fs_info->dev_replace.srcdev);
		smap.dev = fs_info->dev_replace.tgtdev;
	}
	foxfs_submit_bio(&bbio->bio, NULL, &smap, mirror_num);
	return;

fail:
	foxfs_bio_counter_dec(fs_info);
	foxfs_bio_end_io(bbio, errno_to_blk_status(ret));
}

int __init foxfs_bioset_init(void)
{
	if (bioset_init(&foxfs_bioset, BIO_POOL_SIZE,
			offsetof(struct foxfs_bio, bio),
			BIOSET_NEED_BVECS))
		return -ENOMEM;
	if (bioset_init(&foxfs_clone_bioset, BIO_POOL_SIZE,
			offsetof(struct foxfs_bio, bio), 0))
		goto out;
	if (bioset_init(&foxfs_repair_bioset, BIO_POOL_SIZE,
			offsetof(struct foxfs_bio, bio),
			BIOSET_NEED_BVECS))
		goto out;
	if (mempool_init_kmalloc_pool(&foxfs_failed_bio_pool, BIO_POOL_SIZE,
				      sizeof(struct foxfs_failed_bio)))
		goto out;
	return 0;

out:
	foxfs_bioset_exit();
	return -ENOMEM;
}

void __cold foxfs_bioset_exit(void)
{
	mempool_exit(&foxfs_failed_bio_pool);
	bioset_exit(&foxfs_repair_bioset);
	bioset_exit(&foxfs_clone_bioset);
	bioset_exit(&foxfs_bioset);
}
