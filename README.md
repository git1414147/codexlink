# CodexLink C 版

`source/` 是与codexlink当前部署对应的 C 源码和网页资源。生产网站由 `codexlink.service` 启动，程序是 `/usr/local/lib/codexlink-c/codexlink-c`。

| 文件 | 用途 |
| --- | --- |
| `server.c`、`listener.inc` | HTTP、HTTPS、页面和访问控制 |
| `auth.c` | 首次设置、登录和 IP 封禁 |
| `device.c` | Wi-Fi、热点、按钮、代理和隧道 |
| `files.c` | 文件管理及 WebDAV 读写 |
| `sockets.c` | 网页 SSH 终端和 Codex 会话 |
| `public/` | HTML、CSS、JavaScript 和终端静态资源 |

## 修改网页

线上网页从 `/usr/local/lib/codexlink-c/public/` 读取。修改该目录内的网页资源后刷新浏览器即可。共享目录里的 `source/public/` 是供编辑和备份的源码副本。

## 在codexlink上编译

ARM64 TCC、Debian 头文件及当前使用的 CivetWeb 源码保存在 `/usr/local/lib/codexlink-c-build/`。也可以通过 `CODEXLINK_BUILD_SDK` 指定另一份兼容的构建工具链。

```sh
workdir=$(sudo mktemp -d /var/tmp/codexlink-build.XXXXXX)
sudo cp -a /var/lib/codexlink/files/CodexLink/source/. "$workdir/"
cd "$workdir"
sudo sh build.sh
```

编译产物是工作目录里的 `codexlink-c`。运行 `sudo sh update.sh ./codexlink-c` 会安装新程序并重启网站，HTTPS 启动检查失败时会恢复上一版。

## 网页登录与 SSH

管理首页使用站内登录。登录、首次设置、弹窗和表单控件共用 `source/public/theme.css`。WebDAV 客户端仍可使用管理账号进行 HTTP Basic 认证。

网页 SSH 使用专用的本地密钥，由 `source/setup-web-ssh.sh` 配置。该脚本仅配置监听在 `127.0.0.1:2222` 的 CodexLink SSH 服务。重新部署到另一台设备时，先安装 `source/public/` 的资源，并运行此脚本，再更新网站程序。

## 数据与配置

网站账号、Wi-Fi 配置、登录封禁、证书和共享文件保存在 `/var/lib/codexlink/`。Codex 会话由本机的 `codexlink-codex.service` 管理。源码目录只包含项目文件。


## USB 局域网

在「网络 → USB 局域网」选择电脑系统。Linux 可以选择方案一（默认）、方案二，兼容模式在「无法连接？」内。「无法连接？」会按当前方案提供配置或驱动检查。兼容模式仍无法联网时，可以查看「控制电脑」提示。设备使用 192.168.74.1/24，并由 dnsmasq 给 USB 设备分配地址。DHCP 向 USB 设备分配默认网关和 DNS，地址均为 `192.168.74.1`。codexlink连上 Wi-Fi 后，USB 设备可经它上网。连接 USB 后，可访问 [codexlink.local](https://codexlink.local/) 直接管理本机。Wi-Fi 离线时，这个 USB 管理地址仍可访问。

离线驱动盘从 `/var/lib/codexlink/usb-drivers/` 读取，只读挂载。镜像按系统命名为 `windows7.img`、`windows10.img`、`windows11.img`、`linux.img` 或 `macos.img`。镜像须由 root 所有，内含与所选系统和设备匹配的可分发驱动及安装说明。退出驱动安装窗口后自动恢复 USB 网卡。
