/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2012 Alexander Block.  All rights reserved.
 * Copyright (C) 2012 STRATO.  All rights reserved.
 */

#ifndef FOXFS_SEND_H
#define FOXFS_SEND_H

#include <linux/types.h>
#include <linux/sizes.h>
#include <linux/align.h>

struct foxfs_root;
struct foxfs_ioctl_send_args;

#define FOXFS_SEND_STREAM_MAGIC "foxfs-stream"
/* Conditional support for the upcoming protocol version. */
#ifdef CONFIG_FOXFS_EXPERIMENTAL
#define FOXFS_SEND_STREAM_VERSION 3
#else
#define FOXFS_SEND_STREAM_VERSION 2
#endif

/*
 * In send stream v1, no command is larger than 64K. In send stream v2, no
 * limit should be assumed, the buffer size is set to be a header with
 * compressed extent size.
 */
#define FOXFS_SEND_BUF_SIZE_V1				SZ_64K
#define FOXFS_SEND_BUF_SIZE_V2	ALIGN(SZ_16K + FOXFS_MAX_COMPRESSED, PAGE_SIZE)

enum foxfs_tlv_type {
	FOXFS_TLV_U8,
	FOXFS_TLV_U16,
	FOXFS_TLV_U32,
	FOXFS_TLV_U64,
	FOXFS_TLV_BINARY,
	FOXFS_TLV_STRING,
	FOXFS_TLV_UUID,
	FOXFS_TLV_TIMESPEC,
};

struct foxfs_stream_header {
	char magic[sizeof(FOXFS_SEND_STREAM_MAGIC)];
	__le32 version;
} __attribute__ ((__packed__));

struct foxfs_cmd_header {
	/* len excluding the header */
	__le32 len;
	__le16 cmd;
	/* crc including the header with zero crc field */
	__le32 crc;
} __attribute__ ((__packed__));

struct foxfs_tlv_header {
	__le16 tlv_type;
	/* len excluding the header */
	__le16 tlv_len;
} __attribute__ ((__packed__));

/* commands */
enum foxfs_send_cmd {
	FOXFS_SEND_C_UNSPEC		= 0,

	/* Version 1 */
	FOXFS_SEND_C_SUBVOL		= 1,
	FOXFS_SEND_C_SNAPSHOT		= 2,

	FOXFS_SEND_C_MKFILE		= 3,
	FOXFS_SEND_C_MKDIR		= 4,
	FOXFS_SEND_C_MKNOD		= 5,
	FOXFS_SEND_C_MKFIFO		= 6,
	FOXFS_SEND_C_MKSOCK		= 7,
	FOXFS_SEND_C_SYMLINK		= 8,

	FOXFS_SEND_C_RENAME		= 9,
	FOXFS_SEND_C_LINK		= 10,
	FOXFS_SEND_C_UNLINK		= 11,
	FOXFS_SEND_C_RMDIR		= 12,

	FOXFS_SEND_C_SET_XATTR		= 13,
	FOXFS_SEND_C_REMOVE_XATTR	= 14,

	FOXFS_SEND_C_WRITE		= 15,
	FOXFS_SEND_C_CLONE		= 16,

	FOXFS_SEND_C_TRUNCATE		= 17,
	FOXFS_SEND_C_CHMOD		= 18,
	FOXFS_SEND_C_CHOWN		= 19,
	FOXFS_SEND_C_UTIMES		= 20,

	FOXFS_SEND_C_END		= 21,
	FOXFS_SEND_C_UPDATE_EXTENT	= 22,
	FOXFS_SEND_C_MAX_V1		= 22,

	/* Version 2 */
	FOXFS_SEND_C_FALLOCATE		= 23,
	FOXFS_SEND_C_FILEATTR		= 24,
	FOXFS_SEND_C_ENCODED_WRITE	= 25,
	FOXFS_SEND_C_MAX_V2		= 25,

	/* Version 3 */
	FOXFS_SEND_C_ENABLE_VERITY	= 26,
	FOXFS_SEND_C_MAX_V3		= 26,
	/* End */
	FOXFS_SEND_C_MAX		= 26,
};

/* attributes in send stream */
enum {
	FOXFS_SEND_A_UNSPEC		= 0,

	/* Version 1 */
	FOXFS_SEND_A_UUID		= 1,
	FOXFS_SEND_A_CTRANSID		= 2,

	FOXFS_SEND_A_INO		= 3,
	FOXFS_SEND_A_SIZE		= 4,
	FOXFS_SEND_A_MODE		= 5,
	FOXFS_SEND_A_UID		= 6,
	FOXFS_SEND_A_GID		= 7,
	FOXFS_SEND_A_RDEV		= 8,
	FOXFS_SEND_A_CTIME		= 9,
	FOXFS_SEND_A_MTIME		= 10,
	FOXFS_SEND_A_ATIME		= 11,
	FOXFS_SEND_A_OTIME		= 12,

	FOXFS_SEND_A_XATTR_NAME		= 13,
	FOXFS_SEND_A_XATTR_DATA		= 14,

	FOXFS_SEND_A_PATH		= 15,
	FOXFS_SEND_A_PATH_TO		= 16,
	FOXFS_SEND_A_PATH_LINK		= 17,

	FOXFS_SEND_A_FILE_OFFSET	= 18,
	/*
	 * As of send stream v2, this attribute is special: it must be the last
	 * attribute in a command, its header contains only the type, and its
	 * length is implicitly the remaining length of the command.
	 */
	FOXFS_SEND_A_DATA		= 19,

	FOXFS_SEND_A_CLONE_UUID		= 20,
	FOXFS_SEND_A_CLONE_CTRANSID	= 21,
	FOXFS_SEND_A_CLONE_PATH		= 22,
	FOXFS_SEND_A_CLONE_OFFSET	= 23,
	FOXFS_SEND_A_CLONE_LEN		= 24,

	FOXFS_SEND_A_MAX_V1		= 24,

	/* Version 2 */
	FOXFS_SEND_A_FALLOCATE_MODE	= 25,

	/*
	 * File attributes from the FS_*_FL namespace (i_flags, xflags),
	 * translated to FOXFS_INODE_* bits (FOXFS_INODE_FLAG_MASK) and stored
	 * in foxfs_inode_item::flags (represented by foxfs_inode::flags and
	 * foxfs_inode::ro_flags).
	 */
	FOXFS_SEND_A_FILEATTR		= 26,

	FOXFS_SEND_A_UNENCODED_FILE_LEN	= 27,
	FOXFS_SEND_A_UNENCODED_LEN	= 28,
	FOXFS_SEND_A_UNENCODED_OFFSET	= 29,
	/*
	 * COMPRESSION and ENCRYPTION default to NONE (0) if omitted from
	 * FOXFS_SEND_C_ENCODED_WRITE.
	 */
	FOXFS_SEND_A_COMPRESSION	= 30,
	FOXFS_SEND_A_ENCRYPTION		= 31,
	FOXFS_SEND_A_MAX_V2		= 31,

	/* Version 3 */
	FOXFS_SEND_A_VERITY_ALGORITHM	= 32,
	FOXFS_SEND_A_VERITY_BLOCK_SIZE	= 33,
	FOXFS_SEND_A_VERITY_SALT_DATA	= 34,
	FOXFS_SEND_A_VERITY_SIG_DATA	= 35,
	FOXFS_SEND_A_MAX_V3		= 35,

	__FOXFS_SEND_A_MAX		= 35,
};

long foxfs_ioctl_send(struct foxfs_root *send_root, const struct foxfs_ioctl_send_args *arg);

#endif
