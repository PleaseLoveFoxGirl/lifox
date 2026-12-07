# 桌面工程最终验证证据

本目录只包含最终接口、最终源码构建出的产物所通过的测试；早期 D-Bus 假设错误、LightDM VT 参数错误和测试夹具错误没有混入 PASS 证据。

## 环境

- Debian 13，x86_64，构建机 `155.138.236.206`。
- dbus-daemon 1.16.2、xfwm4 4.20.0、xfce4-panel 4.20.4、xfdesktop4 4.20.1、xfce4-settings 4.20.1、LightDM 1.32.0、lightdm-gtk-greeter 2.0.9、Xvfb 21.1.16。
- 发布构建：`-std=c11 -O2 -Wall -Wextra -Wpedantic -Werror`。
- 发布二进制 SHA-256：`f574c75190e96d10942d69b3d01529e9066c4f91fb43a044992e20328db8f554`。
- 监督器源码 SHA-256：`fa731bfaf7d26249854da1e4b31f38240e3e51251fc9f760ef88354c3dfc1e37`。

## 结果

| 测试 | 结果 | 关键实测 |
|---|---|---|
| `final-negative.json` | PASS | 8 类非法/缺失输入均拒绝；`/bin/false` 持续失败时 360ms 内只启动 4 次，退避生效 |
| `final-results/desktop/run-taobax2f/` | PASS | 9 项；四个组件 `kill -9` 后恢复分别约 61、64、86、82ms；bus 协调重建约 246ms，socket inode 不变 |
| `final-results/lightdm/run-9178zhhi/` | PASS | 4 项；真实 GTK greeter；LightDM 恢复约 242ms，bus 场景约 447ms；旧后代无残留，正常退出无泄漏 |
| `sanitizer-results/run-9qddjdhp/` | PASS | ASan+UBSan+LeakSanitizer 下重跑同一 XFCE 功能矩阵，无 sanitizer 报告 |

直接 XFCE 证据包括初始/最终 PID 和代次、单实例锁结果、真实 `xwininfo` 树、进程父子关系、监督器日志和版本。LightDM 证据包括三个阶段的真实 greeter X11 树、旧后代 PID 列表及恢复耗时。

## 日志解释

故意 `kill -9` bus 时，旧 xfconfd、Thunar、tumbler 或 xfdesktop 可能打印连接关闭、丢失 bus name 或 GLib CRITICAL。这些记录属于被破坏的旧连接，不能删除或伪装成“无日志”；验收还要求随后 bus 先启动、所有组件重建、真实 X11 窗口恢复并继续稳定运行。Xvfb 不支持 DPMS 的提示也不等同于组件崩溃。

固定 socket 只能保证新连接始终使用同一地址。已被杀死的 bus 上的既有 D-Bus 连接不可能原样保留，客户端必须重连；测试证明的是预先落盘的 xfconf 配置能在新 bus 上重新打开，不宣称强制 kill 可保存 xfconfd 尚未 flush 的内存写入。

## 复现

在仓库根目录、安装好 `desktop/README.md` 列出的依赖后执行：

```sh
make -C desktop clean all check
sudo make -C desktop install
python3 desktop/supervisor-negative-test.py \
  --daemon /opt/lifox-desktop/bin/lifox-desktopd
python3 desktop/desktop-test.py \
  --daemon /opt/lifox-desktop/bin/lifox-desktopd --display :114
python3 desktop/lightdm-test.py \
  --daemon /opt/lifox-desktop/bin/lifox-desktopd \
  --adapter /opt/lifox-desktop/libexec/lifox-xvfb.sh --display-number 115
```

测试会启动并清理自己的 Xvfb、bus、桌面和 greeter。不要对正在使用的桌面运行这些破坏性测试。
