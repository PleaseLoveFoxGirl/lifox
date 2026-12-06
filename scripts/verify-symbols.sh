#!/usr/bin/env bash
# 校验 vmlinux 中 Lifox 符号是否齐备（阈值取自 2026-12-06 的实测值）。
# 用法: scripts/verify-symbols.sh /path/to/linux-tree [min-count]
set -euo pipefail

tree=${1:-}
min=${2:-300}
[ -f "$tree/vmlinux" ] || { echo "no vmlinux in $tree" >&2; exit 2; }

n=$(nm "$tree/vmlinux" | grep -ciE 'lifox|lfx_|lfs_' || true)
printf 'lifox symbols: %s (min %s)\n' "$n" "$min"
[ "$n" -ge "$min" ] || { echo "FAIL: symbol count below threshold" >&2; exit 1; }

for s in lifox_aead_seal lifox_aead_open lifox_waddr_add lfs_mount; do
	nm "$tree/vmlinux" | grep -qw "$s" && echo "  ok  $s" || echo "  MISSING $s"
done
