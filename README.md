# gamepad-trigger-saver (`rt_fixer`)

一个轻量的 Windows 系统托盘小工具，用来拯救/补偿 **Xbox 手柄（尤其是 Xbox One S / 1708 蓝牙手柄）扳机键按不满** 的问题。

它通过读取物理手柄的 XInput 输入，将 LT/RT 扳机值按设定阈值线性拉伸补满到 `100%`（`255`），再借助 **ViGEmBus** 虚拟出一个 Xbox 360 手柄输出给游戏。

## 功能特性

- **扳机行程线性补偿**：支持分别设置 `RT` / `LT` 满行程阈值（`0.30 ~ 1.00`，默认 RT `0.85`、LT `1.00`）。例如设为 `0.85` 时，物理按到 85% 即线性补满到 100%，其余按键和摇杆原样透传。
- **按需挂载 & 低占用轮询**：未连接手柄时不创建虚拟设备；检测到物理手柄后自动挂载虚拟 Xbox 360 手柄，默认以 `4ms`（250Hz）轮询，仅在输入变化或配置更新时提交。
- **异步震动透传**：独立线程异步转发 `XInputSetState`，支持**去重、合并、节流**（默认最小间隔 `30ms`）以及停震优先（最多延迟 `10ms`），避免高频震动导致经典蓝牙断连或卡顿。
- **断连恢复与槽位漂移自动修复**：物理手柄断连后自动卸载虚拟手柄并在确认移除后再重新扫描；遇到蓝牙闪断导致的 XInput 槽位互换时，自动探测并无缝切换到活跃槽位。
- **无窗口托盘运行**：单实例运行，支持右键快捷切换 RT 预设/微调 `±0.01`、开关震动、手动重置连接、编辑/热重载配置与查看日志。
- **诊断日志**：自动输出到同目录 `rt_fixer.log`（满 `1MB` 自动轮转为 `rt_fixer.log.old`），记录会话启停、每分钟震动统计、慢调用告警及设备变更槽位快照。

## 使用前准备

1. 安装 [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases) 驱动。
2. （可选）如果某些游戏同时识别到物理手柄和虚拟 Xbox 360 手柄，可配合 [HidHide](https://github.com/nefarius/HidHide/releases) 仅对 `rt_fixer.exe` 暴露物理手柄。

## 快速开始

1. 从 [Releases](https://github.com/LYB926/gamepad-trigger-saver/releases) 下载 `rt_fixer.exe`。
2. 双击运行，程序会静默驻留在系统托盘。
3. 右键托盘图标即可选择 `RT 满行程阈值`（默认 `0.85`）或微调 `±0.01`。

也支持通过命令行参数覆盖阈值（会自动写回 `rt_fixer.ini`）：

```powershell
.\rt_fixer.exe --rt 0.85 --lt 1.00
```

## 配置文件

首次运行会在同目录自动生成 `rt_fixer.ini`：

```ini
[Trigger]
; 取值范围 0.30 ~ 1.00，例如 0.85 表示物理按到 0.85 即线性补满到 1.00
rt_threshold=0.85
lt_threshold=1.00

[Advanced]
; 轮询间隔 (ms)，范围 1 ~ 16。经典蓝牙 Xbox 1708 原生约 125Hz (8ms)，默认 4ms (250Hz)；有线可设 1
poll_interval_ms=4
; 是否开启震动透传 (1=开启, 0=关闭)
rumble_enabled=1
; 震动发送最小间隔 (ms)，范围 0 ~ 200。默认 30ms
rumble_min_interval_ms=30
; 是否记录诊断日志到同目录 rt_fixer.log (1=开启, 0=关闭，上限 1MB 自动轮转)
log_enabled=1
```

> **提示**：修改 `rt_fixer.ini` 时请使用**独立注释行**（行首 `;`），不要在配置值末尾追加行尾 `;` 注释。修改后在托盘菜单点击「重新加载配置文件」即可生效。

## 从源码构建

项目为单文件 C++17 / Win32 实现（`src/rt_fixer.cpp`），内置 `third_party/ViGEmClient` 源码，无额外第三方库依赖。

将 MinGW-w64 工具链放到仓库根目录的 `mingw64/` 下，然后运行：

```powershell
.\build.ps1
```

构建脚本会静态链接生成独立的 `rt_fixer.exe`。

## 第三方依赖

- [ViGEmClient](third_party/ViGEmClient)（MIT License）
