# Lifox Kernel Overlay v2 + Desktop Prototype

> 内核基线：Linux 7.4-rc4。最终候选内核完成了 9 次独立 QEMU 引导和文件系统正负向测试。
> 桌面原型已由同一原生监督器完成真实 XFCE 与 LightDM greeter 的崩溃恢复验证，详见 [`desktop/README.md`](desktop/README.md)。
> 两者仍是实验实现，不是生产就绪系统，也不保证磁盘格式长期兼容。

## 1. 基线与交付范围

| 项 | 值 |
|---|---|
| 上游 | `https://github.com/LoveFoxxo/lifox` |
| 上游基线 | `e08fdcdd17107d9cb8068fa8db6d3dbd1d183ee8` |
| 下游 overlay 基线 | `2975674731279a323dfab68f278a74cfa4da1aa4` |
| 原分支 | `temp/kernel-7.4-rc4-lifox-20261206` |
| 架构 | x86_64 |
| 必选配置 | `CONFIG_LIFOX_MATH=y`、`CONFIG_LIFOXFS=y`、`CONFIG_SECURITY_LIFOX=y` |

本部分处理数学/安全原语、Lifox LSM 既有代码的构建修复、lifoxfs、mkfs 和可复现测试。`lifox-init` 只有严格编译证据，没有替换系统 init 的运行证据；桌面部分不再使用它或旧 shell 循环冒充一体化，实际实现与验收边界见 [`desktop/README.md`](desktop/README.md)。

## 2. 最终实测结论

### 2.1 构建与链接

- 完整基线构建和最终增量构建均成功；原始日志分别为 `tests/verification/kernel-build-full.log` 与 `kernel-build-final.log`。
- 最终 `vmlinux`、`arch/x86/boot/bzImage` 均真实生成。
- `nm` 可见 495 个 Lifox/lfx/lfs 相关符号；12 个必需符号全部存在，见 `tests/verification/symbols.log`。
- 最终产物 SHA-256：

| 产物 | SHA-256 |
|---|---|
| `bzImage` | `8b5c498c05362ad9b336329eaf3737722a6f21bcdaf0bfb0a9966bc7d90c4148` |
| `vmlinux` | `88dfbbd25dae3b3c36a80f68b94f2702f9604df13557cc0d6f368f8d9cb1ffac` |

这里的“完整构建 + 最终增量构建”如实反映构建过程，不声称最终源码另做过一次独立的 clean rebuild。最终 QEMU 使用的正是上表哈希对应的镜像。

### 2.2 用户态与独立格式检查

`mkfs.lifoxfs`、`lifox-init` 用以下严格选项编译通过：

```sh
-std=c11 -O2 -Wall -Wextra -Wpedantic -Werror
```

`lifox-fs-test` 还以相同选项静态编译通过。重新编译结果与执行测试的二进制逐字节一致，见 `tests/verification/userspace-build.log`。

`tools/lifox/host-test.py` 独立通过 6 组检查：

1. 无 `-f` 时拒绝覆盖已有文件，原内容不变。
2. 非数字尺寸拒绝。
3. 小于 8 MiB 的尺寸拒绝。
4. 空口令拒绝。
5. mkfs 派生结果与 Python `hashlib.pbkdf2_hmac("sha256", ..., 4096, 32)` 完全一致。
6. root inode 的字节级字段为 mode=`040755`、size=0、nlink=2。

原始结果：`tests/verification/host-test.log`。

### 2.3 最终 QEMU 九轮矩阵

最终驱动汇总：`tests/verification/qemu-driver.log`；机器可读结果及哈希：`qemu-summary.json`；每次启动的完整串口日志：`qemu/*.log`。

| # | 镜像/模式 | 实测内容 | 结果 |
|---|---|---|---|
| 1 | 普通 v2 / basic | 约 1 MiB 连续文件、180 次分离稀疏写、extent 溢出链、30 项目录扇出、truncate 后扩尾清零、同/跨目录 rename、跨父目录移动目录、非空 rmdir 拒绝、umount/remount、inode 回收 | PASS |
| 2 | 普通 v1 / basic | 将合法普通镜像版本字段改为 v1，执行同一完整矩阵 | PASS |
| 3 | 密封 v2 / basic | 使用正确口令执行同一完整矩阵 | PASS |
| 4 | 密封 v2 / rewrite | 同 inode、同物理块重写 anchor | PASS |
| 5 | 宿主机密封检查 | 全镜像无明文 marker；同块重写前后 nonce、ciphertext、tag 都改变 | PASS |
| 6 | 密封 v2 / tamper | 翻转 anchor 密文一位，读取以 `EBADMSG`/`EIO` 拒绝 | PASS |
| 7 | 密封 v2 / wrong | 错误口令以 `EACCES` 拒绝挂载 | PASS |
| 8 | v1 sealed / oldv1 | 旧密封格式以 `EOPNOTSUPP` 拒绝，不用新算法误解旧数据 | PASS |
| 9a | 截断设备 / truncated | 设备几何不一致以 `EINVAL` 拒绝 | PASS |
| 9b | 损坏超级块 / corrupt | 非法设备长度字段以 `EINVAL` 拒绝 | PASS |

脚本总共执行 9 次 QEMU；表中第 5 项是额外的宿主机检查，9a/9b 分别对应最后两次启动。

每次 QEMU 启动还必须同时出现：

- `lifox-math: standard primitive and legacy API selftest passed`
- `lifox-math: wide address selftest passed`
- `lifox-security: standard AEAD selftest passed`
- `lifox: security module ready`

最终九份串口日志均未出现 `WARNING:`、`BUG:`、`Oops:`、kernel panic、general protection fault 或 KASAN 报告，见 `tests/verification/kernel-log-scan.log`。

这些结果不等于 Bare metal、其他内核配置、所有块设备或长期压力测试已经覆盖。

## 3. 本轮修复的真实缺陷

旧 overlay 并非只是“缺少测试”，源码中已确认并修复：

- Kconfig 使用无效的 `ndef_bool`。
- mkfs 把 root 的 nlink 写进 size 字段；正确偏移由真实磁盘结构重新核算并做字节级测试。
- 旧 ChaCha/HMAC 与标准实现不一致，自检只是自洽 roundtrip。
- 旧 PBKDF2 首轮缺少块索引 `00000001`，不是标准 PBKDF2。
- 旧密封 nonce 由 owner/block 确定性派生，同块重写必然复用。
- truncate 持锁重入、extent 链修改不写回、部分错误仍返回成功。
- inode 分配没有持久占位，删除不回收，空闲计数可能失真。
- 块分配器可能触及元数据区，且隐藏部分 I/O 错误。
- 目录读取跳过错误；mkdir nlink、跨父目录 rename 的一致性处理不完整。
- extent 遍历缺少循环/范围检查，可能接受损坏链。

首次真正挂载后，QEMU 又暴露并修复了两个编译无法发现的问题：

1. `new_inode()` 不设置 `I_NEW`，旧创建路径却调用 `unlock_new_inode()`，每次 create/mkdir 都触发内核 WARN。现改为“先持久预留磁盘 inode，再 `iget_locked()`”，使 inode 正确进入哈希并保持 `I_NEW` 生命周期；失败路径释放预留。
2. extent 链块读取成功但未命中时错误返回 0，导致未初始化 extent 被当成命中。现未命中恒返 `-ENOENT`，并为链块读写及 truncate 链遍历增加数据区范围校验。

测试设施本身也被审计和修正：`pipefail + grep -q` 的符号误判、basic 模式漏掉首次 mount、非空目录测试夹具为空、宿主机把 anchor inode 4 错读成 2、Python `Path.truncate()` 误用。早期这些失败结果没有被当作 lifoxfs 功能证据；本目录只把最终独立运行作为验收记录。

## 4. v2 磁盘布局与密封范围

| 项 | 普通盘 | 密封盘 |
|---|---|---|
| 块大小 | 4096 B | 4096 B |
| 数据/链块载荷 | 4080 B，尾部 16 B 保留 | 4040 B 密文 + 24 B nonce + 16 B tag |
| root inode | 1 | 1 |
| inode | 256 B，8 个内联 extent | 同左 |
| 目录项 | 408 B，10 槽/块 | 408 B，9 槽/块 |
| extent 链项 | 169 项/块 | 168 项/块 |

- 数据块和 extent 链块使用 XChaCha20-Poly1305；AAD 包含 owner inode 与物理块号。
- 每次写入使用新的 24 字节内核随机 nonce；同块重写不依赖旧 nonce。
- v2 KDF 为标准 PBKDF2-HMAC-SHA256、4096 轮、16 B salt；verifier 为 `SHA-256(key)[:16]`。
- 口令错误、认证失败和旧密封格式不会被静默降级成普通挂载。
- 普通 v1/v2 只承诺当前布局下的兼容；v1 sealed 明确拒绝。

**密封不是整块设备加密。** 超级块、位图和 inode 表仍是未加密、未做 AEAD 认证的元数据；文件名、目录元数据、容量、inode 编号等不应被视为隐藏。元数据损坏只有结构性检查，不能等同于密码学完整性保护。

当前口令来自全局 `lifox.password=` 启动参数/debugfs 设置，不是每个挂载点独立口令。`lifox.volume=` 不是 lifoxfs 的挂载选择器。不要把这个接口描述成成熟的多卷密钥管理。

## 5. 启动参数

```text
lifox.cipher=none|lifox
lifox.password=<最多 127 字节>
lifox.volume=<LSM 参数记录>
lifox.enforce=0|1
```

密封 lifoxfs 挂载要求 `lifox.cipher=lifox` 和正确口令；普通盘要求 `cipher=none`。未知 cipher 和超长启动口令会被拒绝或标记无效。

`lifox.enforce` 控制既有 LSM 完整性闸门，不会把错误口令变成可接受的密封挂载。

## 6. 复现

```bash
# 应用 overlay 到已检出的上游基线树
scripts/apply-lifox.sh /path/to/lifox-linux
cd /path/to/lifox-linux
make olddefconfig

# QEMU 测试需要内建 virtio-block、串口和 initramfs 支持
/path/to/overlay/scripts/enable-qemu-test.sh "$PWD"
make -j"$(nproc)" bzImage
/path/to/overlay/scripts/verify-symbols.sh "$PWD"

# 严格编译测试工具
cc -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror \
  tools/lifox/mkfs.lifoxfs.c -o /tmp/mkfs.lifoxfs
cc -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -static \
  tools/lifox/lifox-fs-test.c -o /tmp/lifox-fs-test

python3 tools/lifox/host-test.py --mkfs /tmp/mkfs.lifoxfs
python3 -u tools/lifox/qemu-test.py \
  --kernel arch/x86/boot/bzImage \
  --init /tmp/lifox-fs-test \
  --mkfs /tmp/mkfs.lifoxfs \
  --work /tmp/lifox-qemu-results \
  --timeout 300
```

QEMU 驱动每次创建独立工作目录，保留镜像、串口日志和 `summary.json`，避免并发覆盖。测试只操作自己创建的稀疏镜像，不格式化宿主机设备。

## 7. 仍未完成或不在本次验收范围

- 没有日志/Journal 原子事务和 fsck；崩溃或掉电下可能泄漏块，部分 I/O 错误会留下需要脱机修复的状态。
- 没有硬链接、symlink、xattr、ACL、mmap、目录项 B 树或完整 POSIX rename 替换语义；已有目标一律拒绝。
- 4096 轮 PBKDF2 不是现代口令存储强度，没有抗离线暴力破解的承诺。
- 没有密钥撤销、多用户密钥槽、可信启动、TPM 集成或整块设备认证。
- `lifox_waddr` 的 128 位算术自检通过，但未接页表、块层或“远地址直接执行”。
- LSM fork/integrity/debugfs 本轮只验证构建、初始化和启动自检，未做完整安全策略对抗测试。
- AppArmor 保持上游；GRUB、glibc 多版本沙箱、gVisor 未重写。
- `lifox-init` 仅严格编译，未替换 systemd/D-Bus；桌面的统一进程、崩溃自愈与 lightdm/XFCE 端到端验证属于后续工程。
- 没有宣称生产稳定性、性能优势、长期格式兼容或上游可合入性。

## 8. 目录

```text
math/                         标准数学/密码便携实现、旧 API 适配、wide 地址原语
security/lifox/              XChaCha20-Poly1305、LSM、完整性树
fs/lifoxfs/                  v1/v2 普通与 v2 密封文件系统
tools/lifox/mkfs.lifoxfs.c   安全默认不覆盖的格式化工具
tools/lifox/host-test.py     独立 KDF/格式/参数/防覆盖检查
tools/lifox/lifox-fs-test.c  initramfs 内的静态功能测试
tools/lifox/qemu-test.py     九轮 QEMU 与宿主机密封检查
scripts/                     overlay、配置、符号验证脚本
tests/verification/          最终构建、串口、汇总和哈希证据
```

## 9. 许可证

内核部分随上游 GPLv2；本 overlay 的 `math/`、`security/lifox/`、`fs/lifoxfs/`、`tools/lifox/` 与测试脚本同为 GPLv2。
