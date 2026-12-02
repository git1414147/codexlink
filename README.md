# CodexLink 自写源码归档

此包从本机最近一次成功构建的 C 源码快照、正在运行的网页和脚本、旧项目归档以及 Android 原始构建记录整理而成。C 快照中的构建产物与当时运行的服务二进制具有相同的 SHA-256。

| 路径 | 内容 |
| --- | --- |
| `source/` | C 服务、QQ 机器人、WebSocket、文件分享、USB 和网络管理、测试及构建脚本 |
| `source/public/` | 当前网页前端及所需的 xterm 静态依赖 |
| `source/computer/` | Windows 7、Windows 10/11、Linux 和 macOS 控制端的 Go/C# 源码，设备端脚本、驱动安装和 USB 介质生成工具 |
| `source/computer/raw/android/` | Android 无障碍控制端的 Java 源码、资源、应用清单和构建脚本 |
| `source/computer/raw/android_adb.py` | 安卓手机与电视的 ADB 控制逻辑 |
| `source/usb-media/` | USB 网络驱动介质的生成脚本 |
| `package/` | 随身 Wi-Fi 安装包的安装、打包、USB 和防火墙脚本 |
| `deployment/` | 本机服务单元、代理监控和运行包装脚本 |

## 安装包支持范围

安装包适用于高通骁龙 410（MSM8916）的 Handsome OpenStick 随身 Wi-Fi，要求 Debian 11 ARM64 和带 OpenStick USB 补丁的内核。安装步骤见 `package/README.md`。

本次归档同步了正在运行版本的 Android TV 有线及无线 ADB 更新，保留安装包的硬件检查。

## 构建

C 服务在 `source/` 内运行 `sh build.sh`。脚本默认使用设备上的 `/usr/local/lib/codexlink-c-build`，可用 `CODEXLINK_BUILD_SDK` 指定相同布局的 SDK。网页和 JS 测试位于 `source/public/` 和 `source/tests/`。

Windows、Linux、macOS 的构建入口和版本要求见 `source/computer/raw/README.md`。保留了当前设备分发的自制客户端程序。Microsoft 的签名驱动需从相应系统获得。

Android 的 `build.sh` 使用 Android SDK、Java、D8 和由使用者提供的签名密钥。保留了当前签名 APK，并核对了其中的应用类与恢复的源码。设备签名私钥、账号和运行资料保存在原设备。

Codex CLI、Mihomo、cloudflared、系统驱动和其他上游运行时的来源参见 `package/THIRD_PARTY.md`。安装包生成器还依赖目标设备的 SDK 与运行时布局，相关路径见 `package/build-package.py`。

用 `sha256sum -c SHA256SUMS` 可校验已解压的内容。文件来源见 `SOURCE-ORIGINS.tsv`。
