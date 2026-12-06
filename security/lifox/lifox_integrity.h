/* SPDX-License-Identifier: GPL-2.0 */
/*
 * lifox_integrity.h - in-memory chunk hash table for executed files
 */
#ifndef _LIFOX_INTEGRITY_H
#define _LIFOX_INTEGRITY_H

#include <linux/fs.h>
#include <linux/types.h>

#define LIFOX_INT_CHUNK		4096
#define LIFOX_INT_MAX_SIZE	(8UL << 20)	/* 8 MiB, keeps the table small */
#define LIFOX_INT_MAX_RECORDS	1024

/* register the chunk hashes of @file under its inode, replacing any old entry */
int lifox_integrity_record(struct file *file);

/* compare @file with the stored entry; returns 0 when identical, -ENOENT when
 * no entry exists, -EBADE when the content differs.  @bad_off receives the
 * offset of the first differing chunk, or 0 when the entry is missing. */
int lifox_integrity_verify(struct file *file, u64 *bad_off);

/* forget an inode, called when the inode leaves the cache */
void lifox_integrity_forget(unsigned long i_ino);

/* number of records currently held */
unsigned int lifox_integrity_count(void);

#endif /* _LIFOX_INTEGRITY_H */
