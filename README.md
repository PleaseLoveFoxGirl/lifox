# Lifox Kernel — TEMP 提交（2026-12-06）

> **这是临时提交（temp commit），不是可发布版本。**
> 它只保证"能在 Linux 7.4-rc4 上编译并链接出 `vmlinux`/`bzImage`"，
> 不保证任何运行时行为正确。合入主线前必须完成第 5 节的全部验证项。

---

## 1. 为什么标记为 TEMP

| # | 原因 | 影响 |
|---|---|---|
| 1 | **只有编译期证据，没有运行期证据** | 未在 QEMU/裸机引导过该 `bzImage`；启动自检、参数解析、debugfs 接口全部未实测 |
| 2 | **lifoxfs 磁盘布局未冻结** | `mkfs.lifoxfs` 未编译、未格式化过任何镜像；超级块/inode/extent 字段仍可能调整，**此版本写出的盘不保证被后续版本读取** |
| 3 | **加密未接入块层** | `lifox_core` 提供 SHA-256/HMAC/KDF/ChaCha20+Poly1305 AEAD 原语，但卷加密、卷隐藏、原地加密目前只有参数与闸门，**没有真正加密任何数据** |
| 4 | **128 位寻址只是内核内原语** | `lifox_waddr` 实现了算术/比较/适配判定，但**未接入页表、未接入块层**，不存在"远地址直接执行"通路 |
| 5 | **用户态两件工具未验证** | `tools/lifox/lifox-init.c`、`tools/lifox/mkfs.lifoxfs.c` 只写了源码，未编译、未运行 |
| 6 | **桌面整合未完成** | lightdm + xfce + x11 + D-Bus 的统一构建停在 level 5（exo/xfwm4），与"dbus 起 → lightdm 活动 → xfce 亮灯"的目标尚有距离，详见第 7 节 |
| 7 | **基线树被裁剪** | 移除 `net/ipv6` 后仍需 `net/core/in6addr.c` 兜底链接，说明裁剪边界尚未收敛，后续可能回补或继续裁剪 |

结论：**代码结构成立、编译通过、符号齐全；功能真实性未经证明。** 任何"已支持卷加密 / 已支持 128 位寻址 / 已有第四种文件系统"的表述，在本提交上都应读作"接口与骨架已就位"。

---

## 2. 基线

| 项 | 值 |
|---|---|
| 上游内核 | Linux **7.4-rc4**（`VERSION=7 PATCHLEVEL=4 SUBLEVEL=0`） |
| 基线仓库 | `https://github.com/LoveFoxxo/lifox` |
| 基线提交 | `e08fdcdd17107d9cb8068fa8db6d3dbd1d183ee8`（2026-11-29，`chore: update security reference submodule`） |
| 架构 | x86_64 |
| 配置 | `make olddefconfig`；`CONFIG_LIFOX_MATH=y`、`CONFIG_LIFOXFS=y`、`CONFIG_SECURITY_LIFOX=y` |
| 必选性 | 三项均为 `def_bool y`，**不可裁剪为可选**（符合"必须编入"的要求） |

### 构建产物（实测）

```
vmlinux              53,722,152 B
arch/x86/boot/bzImage 14,743,040 B
lifox 相关符号       330 个（其中函数/文本符号 93 个）
```

---

## 3. 目录与职责

```
math/                        内核数学与密码（唯一目录，无 lib_math 并存）
  lifox_core.c               SHA-256 / HMAC / 4096 轮 KDF / ChaCha20 / AEAD（encrypt-then-MAC）+ 启动自检
  lifox_wide.c               128 位宽地址运算 lifox_waddr + 自检
  Kconfig Makefile
include/linux/lifox_math.h   对上接口
include/linux/lifox_param.h  启动参数结构

security/lifox/              完整性与卷参数（唯一目录，无 lib_security 并存）
  lifox_integrity.c/.h       内核私有 rbtree：按 inode 记录 4 KiB 分块哈希与根哈希
  lifox_lsm.c                参数解析、fork 事件账本、exec/file_open 闸门、debugfs
  Kconfig Makefile

fs/lifoxfs/                  第四种文件系统（NTFS 的 extent + exFAT 的大簇/位图）
  lifoxfs.h super.c inode.c file.c dir.c

tools/lifox/
  mkfs.lifoxfs.c             用户态格式化（支持 -p 密封口令）—— 未编译验证
  lifox-init.c               systemd + D-BUS 合一的监督/总线 —— 未编译验证

net/core/in6addr.c           裁剪 net/ipv6 后为 netfilter/9p/sctp 提供 in6addr_any 的兜底符号
```

### 接线（已合入基线的 7 个文件）

`Kbuild`、`Kconfig`、`fs/Kconfig`、`fs/Makefile`、`net/core/Makefile`、`security/Kconfig`、`security/Makefile`
——每处仅增 1~2 行（`obj-y += math/`、`source "fs/lifoxfs/Kconfig"` 之类）。
本提交同时提供 `patches/0001-lifox-integration.patch`，可直接打到干净的 7.4-rc4 上。

---

## 4. lifoxfs 磁盘布局（**未冻结**）

面向"极大文件 + 大量稀疏/密集混合文件"：取 NTFS 的 extent 思路，取 exFAT 的大簇与简单位图。

| 项 | 值 |
|---|---|
| 块大小 | 4096 B = 4080 B 载荷 + 16 B 认证标签 |
| 超级块 | 0 号块，魔数/几何/cipher/flags/root，尾部 `pad[4096-120]` |
| 分配器 | 位图，O(1) 分配，无树平衡开销 |
| inode | 定长 256 B 表，8 个内联 extent |
| extent 溢出 | 链式块，170 项/块，逻辑连续自动合并 |
| 目录项 | 定长 408 B，10 项/块 |

写入路径不走页缓存（`read_iter`/`write_iter` 直通），避免大文件场景的 page cache 抖动；`fsync`/`flush` 显式落盘。
**注意**：以上为设计意图，尚无一次成功的 mkfs+mount 记录。

---

## 5. 启动参数与调试接口（代码存在，未实测）

```
lifox.volume=/dev/sda2      要校验/密封的卷
lifox.password=...          口令（KDF 4096 轮）
lifox.cipher=chacha20       当前为 ChaCha20+Poly1305 风格 AEAD
lifox.enforce=1             1=强制拒绝，0=仅记录
```

debugfs：`/sys/kernel/debug/lifox/{params,proctree,forks,control}`

---

## 6. 复现方式

```bash
# 1) 取干净基线
git clone https://github.com/LoveFoxxo/lifox.git
cd lifox && git checkout e08fdcdd17107d9cb8068fa8db6d3dbd1d183ee8

# 2) 打上本提交的接线补丁 + 覆盖自研目录
git apply /path/to/0001-lifox-integration.patch
cp -a /path/to/{math,security/lifox,fs/lifoxfs,tools/lifox,include/linux/lifox_*.h,net/core/in6addr.c} .

# 3) 配置与编译
make olddefconfig
make -j8            # vmlinux
make -j8 bzImage
```

或直接使用 `scripts/apply-lifox.sh`（一键完成 2~3 步）与 `scripts/verify-symbols.sh`（校验 330 个符号是否齐备）。

---

## 7. 关联工作：统一桌面（未完成，另分支）

目标：`D-Bus 起 → lightdm 活动 → xfce 亮灯` 的单一整体用户态。
当前进度：分层构建器已按"依赖最少的顶点先建"跑通 level 0–4
（glib 2.80、gobject-introspection 1.80、gtk+ 3.24.43、libxfce4util、xfconf、libxfce4windowing、tumbler、lightdm、libxfce4ui），
**level 5 仍未通过**：`xfwm4` 已过（`-D_GNU_SOURCE` 修复 `strcasestr` 隐式声明），`exo` 因发行包无 `meson.build` 需改走 autotools 构建；level 6/7 未开始。
`lifox-dbus`（固定 socket `/run/lifox/bus` + 崩溃重生 + 指数退避）与 `lifox-desktop` 入口脚本已写出，**未实机联调**。

---

## 8. 与原设想的对齐

| 设想 | 状态 |
|---|---|
| math / security 各只留一个目录，且真正编入内核 | 已完成（编译验证） |
| 第四种文件系统，必须编入 | 已完成（编译验证，运行未验证） |
| 128 位寻址机制 | 原语已落地，未接页表/块层 |
| AppArmor 复现并补强 | 未动，保持上游实现，避免与 lifox LSM 钩子冲突 |
| 树形分叉内核内"类数据库" | 以 rbtree 账本实现（fork 账本 + inode 完整性树），接口在 debugfs |
| 卷加密/隐藏/原地加密由内核参数控制 | 参数与闸门就绪，加密未接块层 |
| 重写 systemd / D-BUS | 未重写上游；改为合一的 `lifox-init`（监督 + unix socket 总线 + 崩溃重启） |
| 重写 GRUB / glibc / gVisor | 未做，属独立大工程 |

---

## 9. 转正前必须完成的验证

1. QEMU 引导 `bzImage`，抓启动日志，确认三项自检通过、无 panic。
2. `mkfs.lifoxfs` 编译并格式化 1 GiB 镜像，挂载、读写、稀疏文件、`fsync`、umount 全矩阵。
3. 错误口令 / 篡改块 / 截断文件三种异常路径的拒绝行为（`enforce=0/1` 各一遍）。
4. 把 AEAD 接入块层，做一次真实的卷加密与解密。
5. `lifox_waddr` 接入页表或块层，给出可测的远地址访问用例。
6. `lifox-init` 替换测试机 systemd+dbus，连续重启 20 次验证一致性。
7. 桌面：exo 走 autotools 构建 → level 6/7 → 端到端"dbus 起、lightdm 活动、xfce 亮灯"。

---

## 10. 许可证

内核部分随上游 GPLv2；`math/`、`security/lifox/`、`fs/lifoxfs/`、`tools/lifox/` 同为 GPLv2。
