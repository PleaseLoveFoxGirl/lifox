#!/usr/bin/env bash
# Configure the built-in drivers needed by tools/lifox/qemu-test.py.
set -euo pipefail
tree=${1:-}
[ -n "$tree" ] && [ -x "$tree/scripts/config" ] || {
	echo "usage: $0 /path/to/configured/linux-tree" >&2
	exit 2
}
"$tree/scripts/config" --file "$tree/.config" \
	-e LIFOX_MATH -e LIFOXFS -e SECURITY_LIFOX \
	-e BLK_DEV -e VIRTIO_MENU -e VIRTIO_PCI -e VIRTIO_BLK \
	-e DEVTMPFS -e DEVTMPFS_MOUNT -e TMPFS -e RD_GZIP \
	-e BINFMT_ELF -e SERIAL_8250 -e SERIAL_8250_CONSOLE
make -C "$tree" olddefconfig
for symbol in LIFOX_MATH LIFOXFS SECURITY_LIFOX VIRTIO_PCI VIRTIO_BLK DEVTMPFS RD_GZIP SERIAL_8250_CONSOLE; do
	grep -q "^CONFIG_${symbol}=y$" "$tree/.config" || {
		echo "CONFIG_${symbol}=y was not preserved by olddefconfig" >&2
		exit 1
	}
done
