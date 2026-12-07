#!/usr/bin/env bash
# 把 Lifox 覆盖层合入一棵干净的 Linux 7.4-rc4 树。
# 用法: scripts/apply-lifox.sh /path/to/linux-tree [--no-patch]
set -euo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
tree=${1:-}
[ -n "$tree" ] || { echo "usage: $0 <kernel-tree> [--no-patch]" >&2; exit 2; }
[ -f "$tree/Makefile" ] || { echo "not a kernel tree: $tree" >&2; exit 2; }
tree=$(cd "$tree" && pwd)

# 1) 接线补丁：Kbuild/Kconfig 与各子系统的 Makefile
if [ "${2:-}" != "--no-patch" ] && [ -f "$here/patches/0001-lifox-integration.patch" ]; then
	if ! git -C "$tree" apply --check "$here/patches/0001-lifox-integration.patch" 2>/dev/null; then
		if git -C "$tree" apply --reverse --check "$here/patches/0001-lifox-integration.patch" 2>/dev/null; then
			echo "integration patch already applied"
		else
			echo "patch does not apply cleanly and is not fully applied" >&2
			exit 1
		fi
	else
		git -C "$tree" apply "$here/patches/0001-lifox-integration.patch"
	fi
fi

# 2) 自研目录与头文件
for d in math security/lifox fs/lifoxfs tools/lifox; do
	mkdir -p "$tree/$d"
	cp -a "$here/$d/." "$tree/$d/"
done
cp -a "$here/include/linux/lifox_math.h" "$here/include/linux/lifox_param.h" "$tree/include/linux/"
[ -f "$tree/net/core/in6addr.c" ] || cp -a "$here/net/core/in6addr.c" "$tree/net/core/"

# 3) 校验：三项必须为必选
grep -Eq 'obj-y[[:space:]]*\+=[[:space:]]*math/' "$tree/Kbuild" || { echo "Kbuild not wired" >&2; exit 1; }
echo "ok: lifox overlay applied to $tree"
