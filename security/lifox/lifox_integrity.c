/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifox_integrity.c - chunked content hashes kept inside the kernel
 *
 * The table is the kernel-private "database" part of Lifox: it is only
 * reachable from kernel space, keyed by inode number and never exposed for
 * writing from user space.  Records are built by streaming the file in 4 KiB
 * chunks, so no large buffer is ever allocated.
 */
#include <linux/lifox_math.h>
#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/file.h>

#include "lifox_integrity.h"

struct lifox_int_rec {
	struct rb_node		node;
	unsigned long		i_ino;
	u64			size;
	u32			nchunks;
	u8			root[32];
	u8			*chunks;	/* nchunks * 32 */
};

static struct rb_root		int_root = RB_ROOT;
static DEFINE_SPINLOCK(int_lock);
static unsigned int		int_records;

static struct lifox_int_rec *int_find(unsigned long i_ino)
{
	struct rb_node *n = int_root.rb_node;

	while (n) {
		struct lifox_int_rec *r = rb_entry(n, struct lifox_int_rec, node);

		if (i_ino < r->i_ino)
			n = n->rb_left;
		else if (i_ino > r->i_ino)
			n = n->rb_right;
		else
			return r;
	}
	return NULL;
}

/* caller holds int_lock; @rec is not linked yet */
static void int_insert(struct lifox_int_rec *rec)
{
	struct rb_node **p = &int_root.rb_node, *parent = NULL;

	while (*p) {
		struct lifox_int_rec *r = rb_entry(*p, struct lifox_int_rec, node);

		parent = *p;
		if (rec->i_ino < r->i_ino)
			p = &(*p)->rb_left;
		else
			p = &(*p)->rb_right;
	}
	rb_link_node(&rec->node, parent, p);
	rb_insert_color(&rec->node, &int_root);
}

/* hash @file chunk by chunk; returns the number of chunks or a negative error */
static int int_scan(struct file *file, u8 *chunks, u32 max_chunks,
		    u32 *nchunks, u8 root[32], u64 *size)
{
	struct lifox_sha256_state root_st;
	u8 *buf;
	loff_t pos = 0;
	u32 n = 0;
	u64 total = 0;
	ssize_t got;
	int err = 0;

	buf = kmalloc(LIFOX_INT_CHUNK, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (;;) {
		got = kernel_read(file, buf, LIFOX_INT_CHUNK, &pos);
		if (got < 0) {
			err = (int)got;
			goto out;
		}
		if (got == 0)
			break;
		total += got;
		if (n >= max_chunks) {
			err = -EFBIG;
			goto out;
		}
		lifox_sha256(buf, got, chunks + n * 32);
		n++;
	}

	lifox_sha256_init(&root_st);
	lifox_sha256_update(&root_st, chunks, (size_t)n * 32);
	lifox_sha256_final(&root_st, root);

	*nchunks = n;
	*size = total;
out:
	kfree(buf);
	return err;
}

int lifox_integrity_record(struct file *file)
{
	struct inode *inode = file_inode(file);
	struct lifox_int_rec *rec, *old;
	u8 root[32];
	u32 nchunks = 0;
	u64 size = 0;
	u8 *chunks;
	int err;

	if (!S_ISREG(inode->i_mode) || i_size_read(inode) > LIFOX_INT_MAX_SIZE)
		return -EFBIG;

	chunks = kcalloc((size_t)i_size_read(inode) / LIFOX_INT_CHUNK + 2, 32, GFP_KERNEL);
	if (!chunks)
		return -ENOMEM;

	err = int_scan(file, chunks, (u32)(i_size_read(inode) / LIFOX_INT_CHUNK + 2),
		       &nchunks, root, &size);
	if (err) {
		kfree(chunks);
		return err;
	}

	rec = kmalloc(sizeof(*rec), GFP_KERNEL);
	if (!rec) {
		kfree(chunks);
		return -ENOMEM;
	}
	rec->i_ino = inode->i_ino;
	rec->size = size;
	rec->nchunks = nchunks;
	memcpy(rec->root, root, 32);
	rec->chunks = chunks;

	spin_lock(&int_lock);
	old = int_find(rec->i_ino);
	if (old) {
		rb_erase(&old->node, &int_root);
		kfree(old->chunks);
		kfree(old);
		int_records--;
	}
	int_insert(rec);
	int_records++;
	spin_unlock(&int_lock);
	return 0;
}

int lifox_integrity_verify(struct file *file, u64 *bad_off)
{
	struct inode *inode = file_inode(file);
	struct lifox_int_rec *rec;
	u8 root[32];
	u32 nchunks = 0;
	u64 size = 0;
	u8 *chunks;
	u32 i;
	int err;

	if (bad_off)
		*bad_off = 0;

	spin_lock(&int_lock);
	rec = int_find(inode->i_ino);
	spin_unlock(&int_lock);
	if (!rec)
		return -ENOENT;
	if (i_size_read(inode) > LIFOX_INT_MAX_SIZE)
		return -EFBIG;

	chunks = kcalloc((size_t)rec->nchunks + 1, 32, GFP_KERNEL);
	if (!chunks)
		return -ENOMEM;

	err = int_scan(file, chunks, rec->nchunks + 1, &nchunks, root, &size);
	if (err)
		goto out;

	if (nchunks != rec->nchunks || size != rec->size) {
		if (bad_off)
			*bad_off = min_t(u64, size, rec->size);
		err = -EBADE;
		goto out;
	}
	if (memcmp(root, rec->root, 32)) {
		err = -EBADE;
		for (i = 0; i < nchunks; i++) {
			if (memcmp(chunks + i * 32, rec->chunks + i * 32, 32)) {
				if (bad_off)
					*bad_off = (u64)i * LIFOX_INT_CHUNK;
				break;
			}
		}
	}
out:
	kfree(chunks);
	return err;
}

void lifox_integrity_forget(unsigned long i_ino)
{
	struct lifox_int_rec *rec;

	spin_lock(&int_lock);
	rec = int_find(i_ino);
	if (rec) {
		rb_erase(&rec->node, &int_root);
		kfree(rec->chunks);
		kfree(rec);
		int_records--;
	}
	spin_unlock(&int_lock);
}

unsigned int lifox_integrity_count(void)
{
	return READ_ONCE(int_records);
}
