# Lifox 最小一体桌面原型

## 结论

旧实现不是“一个进程管住的桌面”：`lifox-dbus` 是 Bash 重启循环，`lifox-desktop` 再启动独立的 `xfce4-session`，LightDM 也只是另一个入口。socket 存在、脚本仍在循环或 XFCE 进程出现，都不能证明统一监督或自愈。

本版将核心替换为原生 C 监督器 `lifox-desktopd`：同一父进程创建并持续持有固定 D-Bus listening socket，直接派生并监督 bus；默认模式还直接派生 `xfsettingsd`、`xfwm4`、`xfce4-panel`、`xfdesktop`。LightDM 是独立 greeter 模式，由同一监督器派生 LightDM，不同时叠加另一套直接 XFCE 组件。

最终发布产物在 Debian 13 上通过：

- 四个 XFCE 组件分别 `kill -9` 后约 61–86ms 内出现新 PID；1 秒验收上限。
- bus `kill -9` 后约 246ms 完成协调重建；父进程持有的 socket inode 不变，随后真实 X11 窗口恢复并稳定运行。
- LightDM+Xvfb+GTK greeter 真实出现；LightDM `kill -9` 恢复约 242ms，bus 场景约 447ms，旧后代无残留。
- 非法参数、缺失程序、无 DISPLAY、单实例锁和持续失败退避测试通过。
- ASan、UBSan、LeakSanitizer 下重跑直接 XFCE 功能矩阵通过，无 sanitizer 报告。

机器可读摘要、原始日志、PID 代次、进程树和 X11 窗口树均在 [`tests/verification/`](tests/verification/)。这些数字是本次 VM 实测，不是所有硬件的性能保证。

## 文件

| 文件 | 作用 |
|---|---|
| `lifox-desktopd.c` | 原生监督器，无第三方库依赖 |
| `lifox-desktop` | 默认桌面入口，直接 `exec` 监督器；`--dm` 选择 LightDM |
| `lifox-dbus` | 仅启动固定 bus 的兼容入口，同样 `exec` 监督器 |
| `lifox-xvfb.sh` | LightDM 的 Xvfb 参数适配器，只过滤 Xorg 专属 VT 参数 |
| `lightdm-xvfb.conf` | 无物理 VT 测试/部署用的 LightDM 示例 |
| `desktop-test.py` | 真实 XFCE、D-Bus、X11 和崩溃恢复验收 |
| `lightdm-test.py` | 真实 greeter、LightDM/bus 崩溃恢复和退出清理验收 |
| `supervisor-negative-test.py` | 参数边界和重启退避验收 |
| `Makefile` | 严格编译、静态检查和安装 |
| `build.sh` | 原有源码依赖构建入口，末尾加入原生监督器构建安装 |

## 构建与安装

Debian 13 实测依赖：

```sh
apt-get update
apt-get install -y --no-install-recommends \
  gcc make python3 dbus-daemon dbus-x11 xfconf xvfb xauth \
  xfwm4 xfce4-panel xfdesktop4 xfce4-settings \
  lightdm lightdm-gtk-greeter thunar tumbler x11-utils
make -C desktop clean all check
sudo make -C desktop install
```

默认安装前缀为 `/opt/lifox-desktop`，可用 `PREFIX`、`DESTDIR`、`CC`、`CFLAGS` 覆盖。发布编译参数为：

```sh
-std=c11 -O2 -Wall -Wextra -Wpedantic -Werror
```

`make check` 只检查程序依赖、Python 语法和适配器语法，不等于功能验收；功能验收见下文。本版实际验证的是 Makefile + Debian 二进制包路径。`manifest.txt`/`build.sh` 的完整源码依赖构建没有在本轮重跑，不能据此声称所有源码包已重建。

## 运行模式

### 1. 直接 XFCE

要求已有 X11 server 和可用 `DISPLAY`：

```sh
LIFOX_RUN_DIR=/run/user/$(id -u)/lifox \
DISPLAY=:0 /opt/lifox-desktop/bin/lifox-desktop
```

也可以使用核心二进制：

```sh
LIFOX_RUN_DIR=/run/user/$(id -u)/lifox DISPLAY=:0 \
  /opt/lifox-desktop/bin/lifox-desktopd
```

运行目录必须归当前用户所有并可写。不要用 root 在日常桌面运行 XFCE；本轮 root 测试只在专用 disposable VM 中进行。

仅运行 bus：

```sh
LIFOX_RUN_DIR=/run/user/$(id -u)/lifox \
  /opt/lifox-desktop/bin/lifox-desktopd --bus-only
```

### 2. LightDM greeter

`--with-lightdm` 明确选择 bus+LightDM 模式：

```sh
sudo env LIFOX_RUN_DIR=/run/lifox-lightdm \
  LIFOX_LIGHTDM_CONFIG=/opt/lifox-desktop/share/lifox/lightdm-xvfb.conf \
  /opt/lifox-desktop/bin/lifox-desktopd --with-lightdm
```

若未设置 `DBUS_SYSTEM_BUS_ADDRESS`，此独立原型把 LightDM 指向同一固定 bus；已有显式地址会被保留。真实主机的 Xorg/VT 配置应由部署者提供，不应套用 Xvfb 示例。

本模式验证到真实 greeter，不绕过 PAM、不启用 autologin。**尚未实测通过 PAM 登录并进入完整 XFCE 用户会话**；直接 XFCE 模式和 LightDM greeter 模式是分别验收的，不能把两者拼成“完整登录链已通过”。

### 3. 配置项

- `LIFOX_RUN_DIR`：运行目录，默认 `/run/lifox`。
- `LIFOX_BUS_SOCKET`：可覆盖 socket 文件名，但必须位于运行目录内。
- `LIFOX_RESPAWN_MS`：基础重启延迟，默认 50，允许 0–1000。
- `LIFOX_DBUS_DAEMON`、`LIFOX_XFSETTINGSD`、`LIFOX_XFWM4`、`LIFOX_PANEL`、`LIFOX_XFDESKTOP`、`LIFOX_LIGHTDM`：程序路径覆盖。
- `LIFOX_LIGHTDM_CONFIG`：LightDM 配置文件。
- `LIFOX_XVFB`：适配器使用的 Xvfb 路径，默认 `/usr/bin/Xvfb`。
- `--check`：只检查配置和可执行文件，不启动进程。

## 实现边界与故障语义

1. 父进程创建 AF_UNIX socket 并 listen，再以 `LISTEN_PID`/`LISTEN_FDS` 和 `--address=systemd:` 启动 `dbus-daemon`。这里使用 D-Bus 标准的 systemd transport 读取继承 FD，不要求系统运行 systemd。`--systemd-activation` 是另一项“服务激活”功能，本版不再混淆两者。
2. bus 死亡时，监督器仍持有 listening socket；它先重启 bus，再延迟 100ms 重建依赖组件。旧 bus 上已建立的连接必须重连，不存在“ killed bus 后原 TCP/Unix 连接仍无缝存活”的承诺。
3. SIGCHLD 通过 nonblocking self-pipe 唤醒；终止另有 `sig_atomic_t` 标志，信号风暴下 pipe 已满也不会丢失退出请求。
4. 子进程使用独立进程组、`PR_SET_PDEATHSIG`，并检查父进程竞态；bus 恢复时终止旧组件组，正常退出先 TERM、超时再 KILL。
5. 连续快速失败按默认 50、100、200、400、800ms 有界退避，稳定运行 5 秒后重置。LightDM 配置错误不会再形成 50ms 无限刷进程。
6. 状态文件通过临时文件、`fdatasync`、`rename` 原子更新；`flock` 防止同一运行目录启动第二个监督器。
7. xfconfd 自身可能延迟 flush。测试只承诺预先落盘的配置在 bus 重建后能重新读取；强制 kill 可能丢失尚未 flush 的 XFCE 配置写入，这是必须保留的真实边界。

## 功能验收

```sh
python3 desktop/supervisor-negative-test.py \
  --daemon /opt/lifox-desktop/bin/lifox-desktopd
python3 desktop/desktop-test.py \
  --daemon /opt/lifox-desktop/bin/lifox-desktopd \
  --display :114 --output /tmp/lifox-desktop-test
python3 desktop/lightdm-test.py \
  --daemon /opt/lifox-desktop/bin/lifox-desktopd \
  --adapter /opt/lifox-desktop/libexec/lifox-xvfb.sh \
  --display-number 115 --output /tmp/lifox-lightdm-test
```

测试会真实杀死 bus 和桌面进程，只能在隔离测试 DISPLAY/VM 中运行。直接 XFCE 测试预置一份磁盘 xfconf XML，验证它在新 bus 上重新加载，不把测试程序自己打印的 PASS 当作功能依据；每项同时要求外部 `dbus-send`、`xfconf-query`、`xwininfo` 或 `/proc` 证据。

故意杀 bus 时，旧 Thunar/tumbler/xfconfd 可能报告连接关闭或 bus name 丢失。验收没有删除这些日志，而是继续要求最终进程、D-Bus 响应和 X11 窗口全部恢复且不再 churn。

## 尚未覆盖

- Bare metal、真实 Xorg/显卡/输入设备、多 seat、多显示器和物理 VT 切换。
- LightDM PAM 登录到 XFCE 用户会话的完整链路。
- 既有 D-Bus 客户端的自动重连策略；libdbus 不等于业务客户端一定自动重连。
- `xfce4-session` 的完整会话管理服务。本原型故意由监督器直接管理四个核心组件，不再把独立 session manager 当作统一监督证据。
- 完整源码依赖 manifest 的重建、长期压力/ soak、非 root 直接桌面和跨发行版验证。
