<div align="center">

# LIFOX

### 面向 IPv4-only 场景的实验性 Linux 内核硬化分支

**删繁就简 · 失败关闭 · 模块签名 · 可复现验证**

[![Base](https://img.shields.io/badge/Base-Linux%207.4.0--rc4-1f6feb)](https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git)
[![QEMU](https://img.shields.io/badge/QEMU%20Smoke-PASS-2ea44f)](#验证结果)
[![Platform](https://img.shields.io/badge/Verified-x86__64-8250df)](#验证结果)
[![License](https://img.shields.io/badge/License-GPL--2.0--only-d97706)](./COPYING)

</div>

> [!WARNING]
> **Lifox 目前仍是研究、教学与安全实验版本，不是可直接投产的发行版。**
> 当前通过的是特定 x86_64 配置的 QEMU 与单台 VirtIO 实验机验证，不等同于硬件兼容性验证、模糊测试、并发压力测试或完整安全审计。

## 项目概览

Lifox 基于上游 Linux 内核，围绕“减少遗留攻击面、保留明确需要的通路、让不支持的功能失败关闭”进行改造。

当前核心硬化提交以 `lifox-base-20261129` 为基线，共涉及 **249 个文件**，新增 **5,404 行**、删除 **142,954 行**。主要变化集中在文件系统、网络协议裁剪、构建配置和模块签名策略。

| 项目 | 当前状态 |
| --- | --- |
| 上游基线 | `lifox-base-20261129`（`4f069ab1ec24`） |
| 核心改造 | `600bebac5d57`（`lifox: build hardened IPv4-only modular kernel`） |
| 开发分支 | `lifox/hardened-20261129` |
| 已验证平台 | QEMU x86_64／TCG；Vultr VirtIO 实验机 |
| 内核标识 | 硬化基线 `7.4.0-rc4-lifox-01055-g600bebac5d57`；M0 实测 `7.4.0-rc4-lifox-ge08fdcdd1710-dirty` |
| M0 存储实现 | `e637a1849c6c`（LfoxFS／FoxFS 内建、独立格式与双盘验证） |

## 当前已落地

| 领域 | 实现内容 | 验证方式 |
| --- | --- | --- |
| ext2 | 删除 `fs/ext2/`，同步清理 `fs/Kconfig` 与 `fs/Makefile` | 文件系统未注册，挂载被拒绝 |
| ext3 | 移除 ext4 对 ext2/ext3 的兼容入口与挂载识别逻辑 | ext3 未注册，挂载被拒绝 |
| IPv4 / IPv6 | 保留 IPv4；删除 `net/ipv6/` 及上下游构建引用 | IPv6 缺席，VirtIO IPv4 连通 |
| 失败关闭 | 新增 `net/core/no_ipv6.c`，为仍引用 IPv6 ABI 的模块提供保守失败语义 | 模块链接与 QEMU 启动验证 |
| 遗留协议 | 删除 X.25、RDS、TIPC 源码、Kconfig/Makefile 引用及对应 RDS 自测 | 构建与配置检查 |
| 模块化 | 保留可卸载模块和按需加载基础，VirtIO 块设备与网络内置 | VirtIO ext4 与 IPv4 测试 |
| 模块签名 | 强制签名，采用 RSA + SHA-512；未签名模块拒绝加载 | 未签名拒绝、已签名接受 |
| 调试面收敛 | 关闭 `/proc/kcore`，`debugfs` 默认不允许访问 | QEMU 运行检查 |

核心配置见 [`linux-native-ai.config`](./linux-native-ai.config)，IPv6 失败关闭实现见 [`net/core/no_ipv6.c`](./net/core/no_ipv6.c)。

## 2026-12-10：LfoxFS / FoxFS M0 存储闭环

本次实现提交为 `e637a1849c6cd1901de3013dd519cbf88026fea1`。目标不是用一夜时间伪造两个生产级存储引擎，而是先建立**可复现构建、独立磁盘格式、真实启动、真实格式化、读写与重挂验证**的 M0 闭环。

### 实现与磁盘格式

| 文件系统 | 成熟实现来源 | VFS 名称 | 独立磁盘标识 | M0 继承能力 |
| --- | --- | --- | --- | --- |
| LfoxFS | ext4 | `lfoxfs` | 16 位超级块魔数 `0x4C46` | extent、日志、稀疏／大文件、ACL、扩展属性、元数据校验 |
| FoxFS | btrfs | `foxfs` | `_FOXFS_M`，小端数值 `0x4D5F5346584F465F` | CoW、数据和元数据校验、extent、子卷、快照及多设备框架 |

另有 `FOXFS_SUPER_MAGIC = 0x464F5846`，用于 `statfs` 标识。上述能力来自各自成熟上游实现；**列入继承范围不代表所有高级功能均已在 M0 上重新验收**。

两套文件系统的主 Kconfig 符号均为无提示 `bool` 且 `default y`，因此当前研究配置始终内建：

```text
CONFIG_LFOXFS_FS=y
CONFIG_LFOXFS_FS_POSIX_ACL=y
CONFIG_LFOXFS_FS_SECURITY=y
CONFIG_FOXFS_FS=y
CONFIG_FOXFS_FS_POSIX_ACL=y
```

原 ext4 与 btrfs 源码保留，不与新名称混用。LfoxFS 对继承代码中的全局符号做了独立命名空间处理，包括不带原 `ext4` 前缀、在最终链接时才可能冲突的符号。FoxFS 使用动态分配的 `/dev/foxfs-control` 控制设备、`foxfs.` 扩展属性前缀，并沿用相同的文件句柄编码。

主要内核改动位置：

- `fs/lfoxfs/`、`fs/foxfs/`；
- `include/uapi/linux/lfoxfs.h`、`foxfs.h`、`foxfs_tree.h`；
- `include/uapi/linux/magic.h`、`xattr.h`；
- `include/linux/foxfs.h`、`exportfs.h`；
- `include/trace/events/lfoxfs.h`、`foxfs.h`；
- `fs/Kconfig`、`fs/Makefile`、`linux-native-ai.config`；
- `Documentation/filesystems/lfoxfs-foxfs-m0.rst`。

### 专用用户态工具

标准 ext4／btrfs 工具不认识新魔数，不能混用。此次在 B001 的独立源码树中修改并构建工具，安装前缀分别为 `/opt/lfoxfs` 与 `/opt/foxfs`，没有覆盖发行版默认工具。

| 工具树 | 上游基线 | 本次构建机本地派生提交 | 必要改动 |
| --- | --- | --- | --- |
| `e2fsprogs` | `76b5934` | `1f1762aa24e10d6f7afb1dd63b2054c7bd3ae9b0` | `EXT2_SUPER_MAGIC` 改为 `0x4C46`，使格式化及校验和计算原生使用 LfoxFS 魔数 |
| `btrfs-progs` | `b32e966` | `c732915eda6811673cfd33fed2d98f143859e061` | 磁盘 `BTRFS_MAGIC` 定义改为 FoxFS 值；控制设备改为 `/dev/foxfs-control` |

这些用户态派生提交目前只保存在构建机，尚未冒充已经发布的独立 GitHub 仓库。对应源码路径为 `/usr/src/lifox-stack/e2fsprogs` 与 `/usr/src/lifox-stack/btrfs-progs`。

LfoxFS 的 `mkfs.lfoxfs` 使用专用 `mke2fs -t ext4`；FoxFS 的 `mkfs.foxfs` 链接到专用 `mkfs.btrfs`。魔数在格式化时写入并参与正常校验和计算，不是事后修改镜像字节。

```bash
# 示例会清空目标设备，只允许用于明确的实验盘。
/opt/lfoxfs/sbin/mkfs.lfoxfs -F -L LFOXFS_TEST /dev/vdb1
/opt/foxfs/bin/mkfs.foxfs -f -L FOXFS_TEST /dev/vdc1

mount -t lfoxfs /dev/vdb1 /mnt/G_A
mount -t foxfs /dev/vdc1 /mnt/G_B
```

只读检查分别使用 `/opt/lfoxfs/sbin/e2fsck -fn` 与 `/opt/foxfs/bin/btrfs check --readonly`。负向测试确认标准 `dumpe2fs` 和标准 btrfs 工具均拒绝新格式。

### 构建与验证证据

本次实际构建产物标识为：

```text
7.4.0-rc4-lifox-ge08fdcdd1710-dirty
```

`-dirty` 来自构建时尚未提交的工作树状态，不代表当前 Git 工作树仍有未提交修改。

| 阶段 | 实际覆盖 | 结果 |
| --- | --- | --- |
| 独立目录构建 | `fs/lfoxfs/`、`fs/foxfs/` 分别编译 | PASS |
| 完整内核 | 全量链接、bzImage、模块安装、模块签名 | PASS |
| 工具与格式 | 两个镜像格式化、独立魔数、FoxFS 超级块校验和、专用只读 fsck | PASS |
| QEMU／TCG | 两块 512MiB VirtIO 镜像；内建注册、挂载、读写、16MiB 密集文件、1TiB 稀疏文件、SHA-256、卸载重挂 | `QEMU_TEST_RESULT=PASS` |
| G001 第一轮 | `G_A=/dev/vdb1=LfoxFS`，`G_B=/dev/vdc1=FoxFS` | PASS |
| G001 第二轮互换 | `G_A=/dev/vdb1=FoxFS`，`G_B=/dev/vdc1=LfoxFS` | PASS |
| G001 最终重启 | 新内核默认启动、fstab 自动挂载、重启后数据与稀疏文件复核 | PASS |

每一轮 G001 实体盘测试均包括：

1. 指定设备与根盘隔离检查，禁止操作系统盘 `vda`；
2. 格式化、挂载、目录、硬链接、符号链接、重命名和权限操作；
3. 32MiB 随机数据写入及 SHA-256 复核；
4. 1TiB 稀疏文件末端 4KiB 写入与重挂后逐字节比较；
5. 16MiB fio 同步 direct-I/O、`crc32c` 数据验证，`err=0`；
6. 卸载后专用工具只读检查，再挂载并复核全部持久化数据。

证据保存在：

- B001：`/root/lifox-night/full-build.log`、`qemu-m0.log`、`FINAL-STATUS.txt`；
- B001：`/root/lifox-night/g001-m0-results.tar.gz`；
- G001：`/root/lifox-night/round1.log`、`round2.log`、`round*-fsck-*.log`、`fio-round*.log`、`FINAL-STATUS.txt`。

当前 G001 保留第二轮布局：`/dev/vdb1`（40G）以 FoxFS 挂载于 `/mnt/G_A`，`/dev/vdc1`（10G）以 LfoxFS 挂载于 `/mnt/G_B`。旧 Debian 内核仍保留为 GRUB 救援入口。

### M0 明确未覆盖

- 这不是两个从零设计的新存储引擎，也不是生产级稳定性声明；
- 尚未实现规划的 128 位 Lifox 对象命名空间及对应新磁盘结构；
- 尚未完成 rootfs／initramfs `switch_root`、GRUB 直接识别新格式；
- 尚未完成 xfstests 全量、掉电／掉盘、故障注入、KASAN／KCSAN／UBSAN、模糊测试与长稳矩阵；
- 标准 libblkid 尚不识别两个新魔数，因此实验机 fstab 暂用受控设备路径，待 libblkid 支持后再切换 UUID；
- FoxFS 的快照、多设备、修复等继承能力仍需逐项独立验收。

后续顺序应为：用户态工具版本化发布与 libblkid 适配 → xfstests／故障注入／掉电矩阵 → 对象命名空间及磁盘格式 v1 → rootfs 与启动链集成。

## 早期硬化验证结果

最终 QEMU 日志以 `TEST_RESULT=PASS` 结束，覆盖以下行为：

- ext4 正常注册，VirtIO ext4 可挂载、读取与卸载；
- ext2、ext3 均未注册，对应挂载请求被拒绝；
- IPv6 协议栈缺席，VirtIO IPv4 网络保持连通；
- `debugfs` 不可访问，`/proc/kcore` 未启用；
- 未签名模块被拒绝，已签名模块可加载；
- W+X 映射检查通过。

> 构建目录中的 `final-build.log` 保留了早期 IPv6 符号缺失记录；随后已完成修复、重新构建和模块安装。最终验证以当前提交对应的 `testfix.log` 与 `qemu.log` 为准。

## 快速构建

准备常见的 Linux 内核构建依赖，然后使用独立输出目录，避免污染源码树：

```bash
git clone https://github.com/PleaseLoveFoxGirl/lifox.git
cd lifox
git submodule update --init

export LIFOX_SRC="$PWD"
export LIFOX_BUILD="$PWD/../lifox-build"

mkdir -p "$LIFOX_BUILD"
cp "$LIFOX_SRC/linux-native-ai.config" "$LIFOX_BUILD/.config"

make O="$LIFOX_BUILD" olddefconfig
make O="$LIFOX_BUILD" -j"$(nproc)"
```

按需安装模块到指定 staging 目录：

```bash
export LIFOX_INSTALL="$PWD/../lifox-install"
mkdir -p "$LIFOX_INSTALL"
make O="$LIFOX_BUILD" modules_install INSTALL_MOD_PATH="$LIFOX_INSTALL"
```

常用检查：

```bash
git diff --check
./scripts/checkpatch.pl --no-tree --file net/core/no_ipv6.c
```

## 参考库子模块

| 主仓库路径 | 独立仓库 | 内容 |
| --- | --- | --- |
| `lib_math/` | [LoveFoxxo/lifox-lib-math](https://github.com/LoveFoxxo/lifox-lib-math) | Armadillo、Bandicoot、CARMA、cereal、ensmallen、MAGMA、mlpack |
| `lib_security/` | [LoveFoxxo/lifox-lib-security](https://github.com/LoveFoxxo/lifox-lib-security) | BoringSSL、GmSSL、liboqs、Mbed TLS、OpenSSL、wolfSSL |

两个仓库均保存为**固定提交的扁平化源码快照**，内部上游子仓库也已展开。因此，在主仓库根目录执行普通命令即可完整初始化：

```bash
git submodule update --init
```

各组件的上游 URL、提交号和许可证均予保留；版本来源分别见两个子模块中的 `UPSTREAMS.md`。固定提交保证主仓库可复现，不会因上游分支变化而自动漂移。

## 实验环境目录

下列目录属于服务器上的工作区布局，不会全部进入 Git 仓库：

| 路径 | 用途 | 是否作为源码推送 |
| --- | --- | --- |
| B001 `/usr/src/lifox-stack/lifox` | **实际修改的 Linux 源码与 Git 仓库** | 是，仅跟踪文件 |
| B001 `/usr/src/lifox-stack/lifox-build` | `O=` 独立编译输出与模块中间产物 | 否 |
| B001 `/usr/src/lifox-stack/lifox-test/qemu-m0` | M0 initramfs、双文件系统镜像与 QEMU 环境 | 否 |
| B001／G001 `/root/lifox-night` | 构建、启动、格盘、fio、fsck、重启证据与断点状态 | 否 |

`lib_math/` 和 `lib_security/` 现已作为独立 Git 子模块纳入主仓库，参考源码快照不会混入内核历史；`hd.docx` 与 `dh.docx` 仍是本地设计材料，并通过 `.git/info/exclude` 排除。参考库被纳入版本管理不表示已经完成内核集成。

## 尚未完成的设计目标

以下目标仍需独立设计、实现和审计，当前提交没有宣称完成：

- Intel、AMD、Arm、MIPS、RK3588 等架构的微码与统一接口扩展；
- 反向增长的内存分配模型及新的网络内存分配器；
- wolfSSL / BoringSSL 原生接入、TLS 接口改名与弱协议套件系统清理；
- ELF 动作线程化、多叉进程信息块及自定义红黑树调度结构；
- 自定义模块签名密钥体系；当前仍使用内核标准 RSA/SHA-512 签名流程；
- 寄存器、栈、缓存与内存访问原子性的底层重构；
- 全架构构建矩阵、KASAN/KCSAN/UBSAN、模糊测试、长稳与性能回归测试。

## 开发与审阅

1. 以上游基线为参照审阅差异：`git diff lifox-base-20261129..HEAD`。
2. 将“协议不存在”与“协议调用失败关闭”分别验证，避免残留模块假成功。
3. 修改配置后同时检查依赖、链接符号、内置功能和可加载模块。
4. 在真实硬件或生产环境部署前，完成安全审计、恢复方案和回滚演练。
5. 遵循 Linux 内核编码风格、GPL-2.0-only 许可及上游开发流程。

## 许可证

Lifox 基于 Linux，内核源码遵循 [`GPL-2.0-only`](./COPYING)。参考子模块及其他第三方材料分别遵循其原始许可证；子模块中的组件许可证由对应独立仓库保存。

<div align="center">
<br>
<strong>Lifox — 让保留下来的每一条路径都明确、可测、可审阅。</strong>
</div>
