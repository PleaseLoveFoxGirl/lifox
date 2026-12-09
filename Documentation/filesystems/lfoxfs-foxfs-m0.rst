LfoxFS and FoxFS M0
====================

These are experimental, deliberately incompatible storage derivatives.  M0 is
intended to establish a build/boot/format/mount test closed loop, not to claim
a production-ready new storage design.

* LfoxFS inherits the ext4 extent, journal, sparse-file, ACL and metadata
  checksum implementation.  Its disk superblock magic is 0x4c46 and its VFS
  name is ``lfoxfs``.  Standard ext4 tools and kernels must not be used on it.
* FoxFS inherits the btrfs copy-on-write, checksummed extent, subvolume and
  snapshot implementation.  Its disk magic is ``_FOXFS_M`` (little-endian
  0x4d5f5346584f465f) and its VFS name is ``foxfs``.  Standard btrfs kernels
  must not be used on it.

Both primary Kconfig symbols are non-prompt booleans defaulting to y, so these
M0 research kernels always carry both drivers.  Original ext4 and btrfs remain
separate.  FoxFS uses a dynamically allocated control-device minor and the
``foxfs.`` xattr namespace.

Dedicated userspace tools are built in independent source trees and installed
under /opt/lfoxfs and /opt/foxfs.  mkfs.lfoxfs invokes the dedicated mke2fs with
the ext4 feature/layout defaults; mkfs.foxfs is the dedicated patched
mkfs.btrfs.  The tool builds calculate checksums over the changed magic rather
than patching a formatted image afterwards.

M0 does not implement the planned 128-bit Lifox object namespace, rootfs
switch_root integration, xfstests qualification, power-fail qualification or a
new storage engine.  Those remain separate design and verification stages.
