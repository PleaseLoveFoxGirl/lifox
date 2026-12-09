/* SPDX-License-Identifier: GPL-2.0 */

#ifndef FOXFS_DIRECT_IO_H
#define FOXFS_DIRECT_IO_H

#include <linux/types.h>

struct kiocb;

int __init foxfs_init_dio(void);
void __cold foxfs_destroy_dio(void);

ssize_t foxfs_direct_write(struct kiocb *iocb, struct iov_iter *from);
ssize_t foxfs_direct_read(struct kiocb *iocb, struct iov_iter *to);

#endif /* FOXFS_DIRECT_IO_H */
