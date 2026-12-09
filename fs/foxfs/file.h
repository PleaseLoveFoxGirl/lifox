/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_FILE_H
#define FOXFS_FILE_H

#include <linux/types.h>

struct file;
struct extent_state;
struct kiocb;
struct iov_iter;
struct inode;
struct folio;
struct page;
struct foxfs_ioctl_encoded_io_args;
struct foxfs_drop_extents_args;
struct foxfs_inode;
struct foxfs_root;
struct foxfs_path;
struct foxfs_replace_extent_info;
struct foxfs_trans_handle;

extern const struct file_operations foxfs_file_operations;

int foxfs_sync_file(struct file *file, loff_t start, loff_t end, int datasync);
int foxfs_drop_extents(struct foxfs_trans_handle *trans,
		       struct foxfs_root *root, struct foxfs_inode *inode,
		       struct foxfs_drop_extents_args *args);
int foxfs_replace_file_extents(struct foxfs_inode *inode,
			   struct foxfs_path *path, const u64 start,
			   const u64 end,
			   struct foxfs_replace_extent_info *extent_info,
			   struct foxfs_trans_handle **trans_out);
int foxfs_mark_extent_written(struct foxfs_trans_handle *trans,
			      struct foxfs_inode *inode, u64 start, u64 end);
ssize_t foxfs_do_write_iter(struct kiocb *iocb, struct iov_iter *from,
			    const struct foxfs_ioctl_encoded_io_args *encoded);
int foxfs_release_file(struct inode *inode, struct file *file);
int foxfs_dirty_folio(struct foxfs_inode *inode, struct folio *folio, loff_t pos,
		      size_t write_bytes, struct extent_state **cached, bool noreserve);
int foxfs_fdatawrite_range(struct foxfs_inode *inode, loff_t start, loff_t end);
int foxfs_check_nocow_lock(struct foxfs_inode *inode, loff_t pos,
			   size_t *write_bytes, bool nowait);
void foxfs_check_nocow_unlock(struct foxfs_inode *inode);
bool foxfs_find_delalloc_in_range(struct foxfs_inode *inode, u64 start, u64 end,
				  struct extent_state **cached_state,
				  u64 *delalloc_start_ret, u64 *delalloc_end_ret);
int foxfs_write_check(struct kiocb *iocb, size_t count);
ssize_t foxfs_buffered_write(struct kiocb *iocb, struct iov_iter *i);

#endif
