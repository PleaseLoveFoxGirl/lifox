# SPDX-License-Identifier: GPL-2.0
#
# Makefile for the linux lfoxfs-filesystem routines.
#

obj-$(CONFIG_LFOXFS_FS) += lfoxfs.o

lfoxfs-y	:= balloc.o bitmap.o block_validity.o dir.o lfoxfs_jbd2.o extents.o \
		extents_status.o file.o fsmap.o fsync.o hash.o ialloc.o \
		indirect.o inline.o inode.o ioctl.o mballoc.o migrate.o \
		mmp.o move_extent.o namei.o page-io.o readpage.o resize.o \
		super.o symlink.o sysfs.o xattr.o xattr_hurd.o xattr_trusted.o \
		xattr_user.o fast_commit.o orphan.o

lfoxfs-$(CONFIG_LFOXFS_FS_POSIX_ACL)	+= acl.o
lfoxfs-$(CONFIG_LFOXFS_FS_SECURITY)		+= xattr_security.o
lfoxfs-test-objs				+= inode-test.o mballoc-test.o \
					   extents-test.o hash-test.o \
					   extents_status-test.o xattr-test.o \
					   namei-test.o inline-test.o \
					   fast_commit-test.o ialloc-test.o \
					   balloc-test.o orphan-test.o \
					   block_validity-test.o super-test.o \
					   sysfs-test.o ioctl-test.o \
					   resize-test.o migrate-test.o \
					   indirect-test.o fsmap-test.o \
					   move_extent-test.o mmp-test.o \
					   dir-test.o
obj-$(CONFIG_LFOXFS_KUNIT_TESTS)		+= lfoxfs-test.o
lfoxfs-$(CONFIG_FS_VERITY)		+= verity.o
lfoxfs-$(CONFIG_FS_ENCRYPTION)		+= crypto.o
