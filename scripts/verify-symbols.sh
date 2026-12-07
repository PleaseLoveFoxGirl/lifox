#!/usr/bin/env bash
# Verify required Lifox code is linked into vmlinux, not merely present as source.
set -euo pipefail

tree=${1:-}
[ -f "$tree/vmlinux" ] || { echo "no vmlinux in $tree" >&2; exit 2; }

symbols=$(nm "$tree/vmlinux")
count=$(printf '%s\n' "$symbols" | grep -ciE 'lifox|lfx_|lfs_' || true)
printf 'lifox symbols: %s\n' "$count"
missing=0
for s in lifox_aead_seal lifox_aead_open lifox_aead_encrypt lifox_aead_decrypt \
	lifox_chacha20_block lifox_sha256 lifox_waddr_add \
	lfx_read_payload lfx_write_payload lfx_release_inode \
	lfs_file_operations lfs_dir_operations; do
	if printf '%s\n' "$symbols" | grep -w "$s" >/dev/null; then
		echo "  ok  $s"
	else
		echo "  MISSING $s" >&2
		missing=1
	fi
done
exit "$missing"
