# Android 输入法路径与耗时

2026-11-30，比较本项目的独立 `app_process` DEX 路径与已登记 Activity 的辅助 APK 路径。
测量从原生输入处理器请求编辑开始，到桥接首次上报非零键盘高度；包含线程调度、系统调用、
Activity 启动及键盘响应，不包含键盘动画完全结束、文字提交或整个 Demo 的冷启动时间。
测试使用真实 AndroidIme 适配器和 Java 输入窗口，渲染帧以 10 ms 间隔驱动。
APK 测量通过测试桩直接选择回退，不把已知失败的 DEX 探测时间混入 APK 数值。
这些是少量样本的工程对比，不代表所有 ROM 或输入法的性能。

## 同机对比：小米真机

小米 23049RAD8C，Android 13 / MIUI，设备当前输入法；arm64 Release。
DEX 与原来每次安装的 APK 路径交替运行，每个模式 4 次。
“预启动”指 Init 后等待约 1 秒再请求编辑；期间不安装辅助 APK。
系统输入法与系统服务可能已经热启动，不等同于手机重启后的首次输入。

| 路径 | 4 次耗时（ms） | 中位数（ms） |
| --- | --- | --- |
| DEX 预启动后请求 | 224 / 163 / 194 / 173 | 183.5 |
| DEX 在本轮输入时启动 | 549 / 560 / 570 / 511 | 554.5 |
| APK 原有行为，预探测后按需安装 | 1029 / 1081 / 1213 / 1337 | 1147 |
| APK 原有行为，本轮立即请求并安装 | 1245 / 1083 / 889 / 989 | 1036 |

加入 10 秒闲置复用后，每轮先安装、完成输入并关闭 Activity；约 2 秒后再次输入。
每轮诊断日志断言恰好一次 install、一次 reused；轮次之间调用 Shutdown 并确认卸载，避免跨轮复用。

| 路径 | 4 次耗时（ms） | 中位数（ms） |
| --- | --- | --- |
| 新版 APK，每轮首次安装并打开 | 1264 / 1072 / 1130 / 947 | 1101 |
| 新版 APK，10 秒内重开 | 286 / 267 / 285 / 298 | 285.5 |

同一新版的首次打开与再次打开中位耗时相差约 74%。DEX 预启动仍更快，
但其可用性取决于设备对未登记独立进程创建窗口的限制，不能按此结果在所有设备上强制使用。
两条路径共享 NativeIme / InputConnection 逻辑；主要流程差异是包管理与注册 Activity 启动。
本次没有单独隔离测量 pm install 的耗时，不能把整段差异都算成安装耗时。

## Android 16 兼容性与复用

独立 Android 16 / API 36 x86_64 模拟器，root adbd；没有在一加上运行本轮测试。
实际 DEX 路径的窗口探测复现 `IllegalStateException: Unknown pid=... uid=1000`，
因此不能给出该环境中“DEX 成功唤起键盘”的速度。自动回退 APK 可正常打开。

| 路径 | 4 次耗时（ms） | 中位数（ms） |
| --- | --- | --- |
| APK，每轮首次安装并打开 | 812 / 918 / 922 / 758 | 865 |
| APK，10 秒内重开 | 264 / 294 / 405 / 283 | 288.5 |

模拟器数值仅在该环境内比较，不能外推为一加 Android 16 的实际耗时。

## 生命周期与复现

输入结束立即关闭 Activity、隐藏键盘并归还窗口焦点，辅助包在该次输入结束后闲置 10 秒开始卸载。
期间重开会复用安装并新建 Activity；编辑期间不运行闲置倒计时，结束后重新计时。
主程序退出、断连和监护进程收到终止信号时立即清理；实际卸载完成还需要系统包管理器执行时间。
预先安装的同名包仍拒绝覆盖或卸载。

构建 `skui-ime-tests` 后，使用专用 root 测试设备执行：

```bash
python3 scripts/test-ime-device.py --serial <serial> --build <build-dir> --mode direct-warm
python3 scripts/test-ime-device.py --serial <serial> --build <build-dir> --mode warm
python3 scripts/test-ime-device.py --serial <serial> --build <build-dir> --mode reuse
python3 scripts/test-ime-device.py --serial <serial> --build <build-dir> --mode expiry
python3 scripts/test-ime-device.py --serial <serial> --build <build-dir> --mode hold
python3 scripts/test-ime-device.py --serial <serial> --build <build-dir> --mode churn
```

`direct-warm` 要求该设备支持独立窗口路径。其余模式可在不支持直接路径的环境中运行。
每次打印 `latency_ms`；比较应在同一设备上交替、多次运行，并记录输入法、系统版本及预启动条件。
`churn` 会短暂暂停本轮辅助 Activity 的进程，使关闭确认延迟，验证排队重开被取消后仍可再次打开。

本轮小米与 Android 16 模拟器均通过 reuse、expiry、hold、快速重开与 churn；
Android 16 模拟器另通过输入/退格/返回、输入框切换、预启动、取消、断连、安装中退出、
监护进程终止及预装同名包保护。所有本轮测试进程、辅助包和上传的测试文件均已清理。
完整构建与测试说明见 [测试规范](testing.md)。
