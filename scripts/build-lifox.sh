#!/usr/bin/env bash
# 配置并编译 Lifox 内核，打印产物体积与符号数量。
# 用法: scripts/build-lifox.sh /path/to/linux-tree [jobs]
set -euo pipefail

tree=${1:-}
jobs=${2:-$(nproc)}
[ -f "$tree/Makefile" ] || { echo "usage: $0 <kernel-tree> [jobs]" >&2; exit 2; }
cd "$tree"

make olddefconfig
for c in CONFIG_LIFOX_MATH CONFIG_LIFOXFS CONFIG_SECURITY_LIFOX; do
	grep -qx "$c=y" .config || { echo "$c is not =y (must be built-in)" >&2; exit 1; }
done

make -j"$jobs" vmlinux
make -j"$jobs" bzImage

for f in vmlinux arch/x86/boot/bzImage; do
	[ -f "$f" ] && printf '%-24s %s B\n' "$f" "$(stat -c%s "$f")"
done
printf 'lifox symbols          %s\n' "$(nm vmlinux | grep -ciE 'lifox|lfx_|lfs_')"
