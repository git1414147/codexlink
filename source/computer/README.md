# CodexLink USB 电脑控制

在 Codex 页点击「控制电脑」，选择系统并开始，在只读 USB 盘里运行程序。在电脑端允许控制后，将六位配对码填回管理页。关闭受控端或拔线即可结束会话。控制数据经独立 USB HID 接口传输，管理页沿用现有访问地址。正常启动只会创建临时工作副本。

| 受控系统 | 程序与运行环境 | 功能 |
| --- | --- | --- |
| Windows 7 x86/x64 | 原生 Win32 EXE，Go 1.20.14 编译 | 当前桌面主屏截图、点击、按键、文字输入 |
| Windows 10/11 | 原生 x86 Win32 EXE，支持有 x86 兼容层的系统，内含 SSH 引擎 | 同上，另含当前用户的 SSH 命令和行式终端 |
| Linux x86-64、ARM64 | sh、gzip、对应 hidraw 节点的读写权限 | 当前用户 SSH 终端 |
| macOS Intel、Apple Silicon | sh、gzip、IOKit 以及 USB 配件授权 | 当前用户 SSH 终端 |

Windows 两版都不依赖 .NET。双击 SETUP.EXE 时先尝试打开 CodexLink 专用 HID 接口；只有 Windows 报告这个特定 USB 接口存在驱动故障，才尝试离线装驱动。电脑控制始终在普通用户权限下运行。有需要时 Windows 会为系统驱动工具显示 UAC。

虚拟盘的 HID.CAB 包含微软的 input.inf、hidclass.sys、hidparse.sys 和 hidusb.sys。内附包对应 Windows 10 22H2 x64 19045.7663，构建时检查系统目录签名，运行时校验整包 SHA-256、系统版本、架构及补丁号。其他版本优先使用目标系统自己的微软驱动存储。若精简版把驱动和对应系统修复源同时移除，需要匹配的 Windows 安装介质。HID.CAB 并非跨版本通用包。

设备上运行 `codexlink-computer status` 查看状态，`codexlink-computer ssh whoami` 执行 SSH 命令，`codexlink-computer ssh` 进入行式终端。桌面指令包括 `screen /tmp/screen.jpg`、`click X Y`、`key ENTER` 和 `text 内容`，均以前缀 `codexlink-computer` 调用。坐标对应主屏原始像素。UAC 安全桌面和其他用户的登录会话属于系统隔离范围。

## 源码与构建

本目录的 raw 子目录保存当前设备端、Windows、Linux 和 macOS 受控端的源码、介质生成器和可运行包。进入 raw，使用 build.ps1 构建。参数 Go 指向 Go 1.25，Go7 指向 Go 1.20.14，Python 指向 Python 3。可复用随附的 HID.CAB 及 native/pack_windows.go，也可在有相应签名驱动包的 Windows 构建机运行 native/driver-pack.ps1 并将生成的 HID.CAB 复制到 raw。构建机工具无需安装到受控电脑。

手动调整 USB 网卡类型和驱动安装模式会重新枚举 USB。日常配对只装载、弹出控制介质。Windows 机型与精简版的实际兼容性取决于系统保留的 USB 和桌面组件。

