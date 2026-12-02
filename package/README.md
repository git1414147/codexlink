# CodexLink 随身 Wi-Fi 安装包

适用于 Handsome OpenStick（MSM8916），Debian 11 ARM64，带 OpenStick USB 补丁的 5.15.0-handsomekernel+。设备需要有 NetworkManager 管理的 wlan0、热点能力、OpenStick ADB Gadget、实体键和运行中的 dnsmasq、Avahi。安装前脚本逐项检查。Android、OpenWrt、32 位系统、其他板型或内核需要另外适配。

## 安装

解压到设备后进入 CodexLink-OpenStick-arm64 目录。启用前请保留本地 ADB 或串口。首次启动会将 wlan0 切为设置热点，USB Gadget 也会重新枚举。启用工作由 systemd 运行，原终端断开后仍会继续。 若设备开机时还停留在 1970 年，先同步系统时间再准备安装。

    sudo ./install.sh check
    sudo ./install.sh prepare
    sudo ./install.sh activate
    journalctl -u codexlink-install-activate

安装包自带编译好的 CodexLink、Codex CLI、Mihomo、cloudflared 及电脑端与 USB 驱动介质。检查提示缺少系统包时，从基础系统的软件源安装提示的依赖即可。检查会阻止覆盖已有 CodexLink 或代理安装，也会检查端口和网段冲突。准备阶段校验载荷，生成独立的设备 ID、热点密码、HTTPS 证书和网页 SSH 密钥。

连接命令输出中的 CodexLink 热点，打开 https://192.168.73.1/ 创建管理账号。新生成的 HTTPS 证书可通过本地设备核对。以后可运行 sudo codexlink-install info 查看热点信息。同一网内也可从 codexlink.local 发现设备。

登录后可以管理 Wi-Fi、USB 网卡、USB 驱动盘、USB 电脑控制、网页 SSH、文件分享、WebDAV、Codex、QQ 机器人、代理和 Cloudflare 隧道。需要联网的服务请在网页输入新设备自己的 Codex 账号、QQ 机器人凭据、代理订阅和隧道 Token。USB 功能的启用方式沿用当前网页。包内不含源机的账号、Wi-Fi、历史记录、Token 或 SSH 私钥。

## 恢复

启用报错时可在本地查看 systemd 日志。启用过程尝试还原原 Wi-Fi 和 USB 布局。卸载命令如下。

    sudo systemd-run --unit=codexlink-remove --collect /usr/local/sbin/codexlink-install remove

卸载保留用户账号、本机状态和共享文件。
