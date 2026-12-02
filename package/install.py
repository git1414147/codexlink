#!/usr/bin/python3
import argparse
import gzip
import hashlib
import http.client
import ipaddress
import json
import os
from pathlib import Path
import platform
import pwd
import grp
import re
import secrets
import shutil
import socket
import ssl
import subprocess
import sys
import time

STATE = Path("/var/lib/codexlink")
JOURNAL = STATE / "package-install.json"
GADGET = Path("/sys/kernel/config/usb_gadget/g1")
PREFIX = Path("/usr/local/lib/codexlink-c")
MANAGER = "/usr/local/sbin/codexlink-install"
PROFILE = "/usr/local/sbin/codexlink-usb-profile"
USB_HOOK = Path("/etc/systemd/system/mobian-usb-gadget.service.d/90-codexlink-package.conf")
DNS_HOOK = Path("/etc/dnsmasq.d/98-codexlink-package.conf")
NM = "/usr/bin/nmcli"
PROFILES = ("codexlink-setup", "codexlink-client")
UNITS = ("mihomo.service", "codexlink-sshd.service", "codexlink-usb-net.service",
         "codexlink-control.service", "codexlink-codex.service", "codexlink.service")
TIMERS = ("mihomo-gateway.timer", "mihomo-node-watch.timer", "codexlink-subscription-refresh.timer")
EXTRAS = ("codexlink-bridge.service", "codexlink-tunnel.service")
BASE = ("NetworkManager.service", "dnsmasq.service", "avahi-daemon.service", "mobian-usb-gadget.service")
DEPENDENCIES = ("sudo", "libssl1.1", "libcurl3-gnutls", "libjson-c5", "openssl", "openssh-server",
                "openssh-client", "iptables", "dnsmasq", "avahi-utils", "ca-certificates",
                "network-manager")
SUBNETS = tuple(ipaddress.ip_network(x) for x in ("192.168.73.0/24", "192.168.74.0/24"))


def run(*args, timeout=45):
    return subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=timeout)


def require(*args, timeout=45):
    result = run(*args, timeout=timeout)
    if result.returncode:
        raise RuntimeError(f"{args[0]} {args[1]} 失败。{result.stderr.strip() or result.stdout.strip()}")
    return result.stdout.strip()


def record(data):
    temporary = JOURNAL.with_suffix(".next")
    temporary.write_text(json.dumps(data, indent=2))
    temporary.replace(JOURNAL)


def digest(path):
    with path.open("rb") as stream:
        h = hashlib.sha256()
        for block in iter(lambda: stream.read(1024**2), b""):
            h.update(block)
        return h.hexdigest()


def occupied(port):
    for family, address in [(socket.AF_INET, "0.0.0.0"), (socket.AF_INET6, "::")]:
        try:
            with socket.socket(family, socket.SOCK_STREAM) as sock:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                sock.bind((address, port))
        except OSError:
            return True
    return False


def overlaps():
    for line in Path("/proc/net/route").read_text().splitlines()[1:]:
        fields = line.split()
        if len(fields) < 8 or fields[1] == "00000000":
            continue
        dest = ipaddress.IPv4Address(bytes.fromhex(fields[1])[::-1])
        mask = ipaddress.IPv4Address(bytes.fromhex(fields[7])[::-1])
        network = ipaddress.ip_network(f"{dest}/{mask}", strict=False)
        if any(network.overlaps(s) for s in SUBNETS):
            yield f"{fields[0]} 已使用 {network}"


def compatibility(payload):
    errors = []
    if time.gmtime().tm_year < 2024:
        errors.append("系统时间未校准。请先同步时间，以免 HTTPS 证书在启动后失效")
    release = dict(re.findall(r'^([A-Z_]+)="?([^"\n]+)"?$', Path("/etc/os-release").read_text(), re.M))
    if platform.machine() != "aarch64" or (release.get("ID"), release.get("VERSION_ID")) != ("debian", "11"):
        errors.append("需要运行 Debian 11 ARM64 的设备")
    compatible = Path("/proc/device-tree/compatible")
    device_ids = set(compatible.read_bytes().split(b"\0")) if compatible.exists() else set()
    if not {b"handsome,openstick", b"qcom,msm8916"} <= device_ids:
        errors.append("需要高通骁龙 410（MSM8916）的 Handsome OpenStick 设备")
    if platform.release() != "5.15.0-handsomekernel+":
        errors.append("需要带 OpenStick USB 网卡命名补丁的 5.15.0-handsomekernel+ 内核")
    if not Path("/proc/config.gz").is_file():
        errors.append("无法核对内核配置 /proc/config.gz")
    else:
        with gzip.open("/proc/config.gz", "rt") as config:
            lines = set(config.read().splitlines())
        for feature in ("NCM", "ECM", "RNDIS", "MASS_STORAGE", "F_FS"):
            if not any(f"CONFIG_USB_CONFIGFS_{feature}={v}" in lines for v in ("y", "m")):
                errors.append(f"内核缺少 USB Gadget {feature}")
    if not Path("/sys/class/udc/ci_hdrc.0").is_dir() or not (GADGET / "configs/c1.1").is_dir():
        errors.append("USB UDC 或 Gadget 布局不匹配")
    else:
        layout = GADGET / "configs/c1.1"
        links = {p.name: p.resolve().name for p in layout.iterdir() if p.is_symlink()}
        if links.get("adb") != "ffs.adb" or any(
                links.get(name) != target for name, target in [("rndis.1", "rndis.rndis.1")] if name in links
        ) or set(links) - {"adb", "rndis.1"}:
            errors.append("USB Gadget 包含未识别的接口或已有 CodexLink 接管")
    if not Path("/sys/class/net/wlan0/phy80211").exists():
        errors.append("找不到 wlan0 无线网卡")
    elif Path(NM).is_file():
        ap = run(NM, "-g", "WIFI-PROPERTIES.AP", "device", "show", "wlan0")
        if ap.returncode or ap.stdout.strip() != "yes":
            errors.append("NetworkManager 未确认 wlan0 支持热点模式")
    if not any(p.read_text().strip() == "GPIO Buttons" and (Path("/dev/input") / p.parts[-3]).exists()
               for p in Path("/sys/class/input").glob("event*/device/name")):
        errors.append("找不到实体按键设备")
    for unit in BASE:
        if run("systemctl", "is-active", "--quiet", unit).returncode:
            errors.append(f"基础服务未运行：{unit}")
    missing = [pkg for pkg in DEPENDENCIES
               if run("dpkg-query", "-W", "-f=${Status}", pkg).stdout.strip() != "install ok installed"]
    if missing:
        errors.append("缺少系统包：" + " ".join(missing))
    for port in (80, 443, 2222, 7890, 39149):
        if occupied(port):
            errors.append(f"端口 {port} 已被使用")
    errors.extend(overlaps())
    profiles = run(NM, "-t", "-f", "NAME,UUID", "connection", "show").stdout.splitlines()
    reserved_ids = {"452ea54e-dbbc-4372-af83-4d7292fe05b9", "a49348ea-cabb-429a-9aa9-bce9cfd35bc5"}
    for item in profiles:
        name, _, uuid = item.rpartition(":")
        if name in PROFILES or uuid in reserved_ids:
            errors.append(f"NetworkManager 配置已存在：{name}")
    for path in [STATE, USB_HOOK, DNS_HOOK, Path("/etc/ssh/codexlink-web-authorized"),
                 Path("/etc/codexlink-id"), Path("/var/lib/codexlink-attachments"),
                 Path("/var/lib/codexlink-images"), Path("/var/lib/mihomo"), Path("/etc/mihomo/config.yaml")]:
        if os.path.lexists(path):
            errors.append(f"发现已有业务数据：{path}")
    for name in ("codex", "mihomo"):
        try:
            account = pwd.getpwnam(name)
        except KeyError:
            continue
        if account.pw_uid == 0 or (name == "codex" and account.pw_dir != "/home/codex"):
            errors.append(f"现有系统账号 {name} 的 UID 或主目录不匹配")
        if name == "codex" and Path("/home/codex/.codex").exists():
            errors.append("现有 Codex 用户数据需独立迁移")
    mem = re.search(r"^MemTotal:\s+(\d+)", Path("/proc/meminfo").read_text(), re.M)
    if mem and int(mem[1]) < 340 * 1024:
        errors.append("设备内存低于 340 MiB")
    if payload:
        backend = payload / "usr/local/lib/codexlink-c/codexlink-c"
        if backend.is_file():
            libs = run("ldd", backend)
            if libs.returncode or "not found" in libs.stdout:
                errors.append("C 后端动态库不匹配")
        files = payload_files(payload)
        collisions = [str(dst) for _, dst in files if os.path.lexists(dst)]
        if collisions:
            errors.append(f"发现 {len(collisions)} 个已有安装文件，例如 {', '.join(collisions[:5])}")
        by_device = {}
        for src, dst in files:
            parent = dst.parent
            while not parent.exists():
                parent = parent.parent
            dev = parent.stat().st_dev
            base, used = by_device.get(dev, (parent, 0))
            by_device[dev] = (base, used + src.stat().st_size)
        for parent, needed in by_device.values():
            if shutil.disk_usage(parent).free < needed + 128 * 1024**2:
                errors.append(f"{parent} 剩余空间不足，需要安装大小加 128 MiB")
    return errors


def payload_files(payload):
    return [(p, Path("/") / p.relative_to(payload)) for p in sorted(payload.rglob("*"))
            if p.is_file() or p.is_symlink()]


def verify_payload(bundle):
    expected = {}
    for line in (bundle / "SHA256SUMS").read_text().splitlines():
        sha, name = line.split("  ", 1)
        expected[name] = sha
    payload = bundle / "payload"
    files = payload_files(payload)
    if {str(dst.relative_to("/")) for _, dst in files} != expected.keys():
        raise RuntimeError("安装载荷与清单不符")
    for src, dst in files:
        if src.is_symlink() or digest(src) != expected[str(dst.relative_to("/"))]:
            raise RuntimeError(f"安装文件校验失败：{dst}")
    return files, expected


def ensure_account(name, *args):
    try:
        return pwd.getpwnam(name)
    except KeyError:
        pass
    try:
        grp.getgrnam(name)
        group = ("--gid", name)
    except KeyError:
        group = ("--user-group",)
    require("useradd", *group, *args, name)
    return pwd.getpwnam(name)


def owned_directory(path, mode, owner=0, group=0):
    path.mkdir(mode=mode, exist_ok=True)
    os.chown(path, owner, group)
    path.chmod(mode)


def install_file(source, target, sha, journal):
    target.parent.mkdir(parents=True, exist_ok=True)
    if os.path.lexists(target):
        raise RuntimeError(f"目标文件已存在：{target}")
    temporary = target.with_name(f".{target.name}.{secrets.token_hex(6)}")
    try:
        with source.open("rb") as reader, temporary.open("xb") as writer:
            shutil.copyfileobj(reader, writer)
        temporary.chmod(source.stat().st_mode & 0o777)
        journal["files"][str(target)] = sha
        record(journal)
        os.link(temporary, target)
    finally:
        temporary.unlink(missing_ok=True)


def prepare(bundle):
    payload = bundle / "payload"
    errors = compatibility(payload)
    if errors:
        raise RuntimeError("兼容检查未通过。\n- " + "\n- ".join(errors))
    files, manifest = verify_payload(bundle)
    STATE.mkdir(mode=0o700)
    journal = {"phase": "preparing", "files": {}, "wifi": ""}
    record(journal)
    try:
        codex = ensure_account("codex", "--create-home", "--shell", "/bin/bash", "--home-dir", "/home/codex")
        mihomo = ensure_account("mihomo", "--system", "--no-create-home", "--shell", "/usr/sbin/nologin")
        documents = Path("/home/codex/Documents")
        if not documents.exists():
            owned_directory(documents, 0o755, codex.pw_uid, codex.pw_gid)
        owned_directory(Path("/var/lib/codexlink-attachments"), 0o750, 0, codex.pw_gid)
        owned_directory(Path("/var/lib/codexlink-images"), 0o750, codex.pw_uid, codex.pw_gid)
        owned_directory(STATE / "files", 0o700)
        owned_directory(STATE / "usb-drivers", 0o700)
        owned_directory(Path("/var/lib/mihomo"), 0o700, mihomo.pw_uid, mihomo.pw_gid)
        Path("/etc/mihomo").mkdir(exist_ok=True)
        config = Path("/etc/mihomo/config.yaml")
        for source, target in files:
            install_file(source, target, manifest[str(target.relative_to("/"))], journal)
        shutil.copyfile(PREFIX / "defaults/mihomo.yaml", config)
        domains = Path("/var/lib/mihomo/codexlink-domains.yaml")
        domains.write_text("payload: []\n")
        for path in (config, domains):
            os.chown(path, 0, mihomo.pw_gid)
            path.chmod(0o640)
        for path in (PREFIX / "defaults/usb-drivers").glob("*.img"):
            shutil.copyfile(path, STATE / "usb-drivers" / path.name)
        device_id = secrets.token_hex(4)
        Path("/etc/codexlink-id").write_text(device_id + "\n")
        Path("/etc/codexlink-id").chmod(0o644)
        (STATE / "settings.json").write_text(json.dumps({"HotspotPassword": secrets.token_hex(8), "SavedWiFi": []}))
        require("openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1",
                "-nodes", "-days", "3650", "-subj", "/CN=codexlink.local",
                "-addext", f"subjectAltName=DNS:codexlink.local,DNS:codexlink-{device_id[-4:]}.local,IP:192.168.73.1,IP:192.168.74.1",
                "-keyout", STATE / "tls.key", "-out", STATE / "tls.crt")
        require("ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", STATE / "web-ssh-key")
        authorized = Path("/etc/ssh/codexlink-web-authorized")
        with authorized.open("x") as out:
            out.write('restrict,pty,from="127.0.0.1" ' + (STATE / "web-ssh-key.pub").read_text())
        authorized.chmod(0o644)
        require("ssh-keygen", "-A")
        require("/usr/sbin/dnsmasq", "--test", "--conf-file=/etc/dnsmasq.conf",
                "--conf-dir=/etc/dnsmasq.d", f"--conf-file={PREFIX / 'defaults/dnsmasq.conf'}")
        require("/usr/local/bin/mihomo", "-t", "-d", "/var/lib/mihomo", "-f", config)
        require("systemctl", "daemon-reload")
        journal["phase"] = "prepared"
        record(journal)
    except (OSError, RuntimeError, subprocess.SubprocessError):
        journal["phase"] = "prepare-failed"
        record(journal)
        raise


def info():
    suffix = Path("/etc/codexlink-id").read_text().strip()[-4:]
    password = json.loads((STATE / "settings.json").read_text())["HotspotPassword"]
    print(f"热点 CodexLink-{suffix}\n热点密码 {password}\n设置地址 https://192.168.73.1/")


def health():
    for _ in range(20):
        try:
            with_client = http.client.HTTPSConnection("127.0.0.1", timeout=2, context=ssl._create_unverified_context())
            try:
                with_client.request("GET", "/")
                page = with_client.getresponse()
                body = page.read()
                if page.status == 200 and b'id="setup"' in body:
                    return
                if page.status == 401 and b'id="login"' in body:
                    return
            finally:
                with_client.close()
        except (OSError, http.client.HTTPException):
            pass
        time.sleep(1)
    raise RuntimeError("HTTPS 首次设置页未通过检查")


def restore(journal):
    failed = []
    for unit in (*TIMERS, *EXTRAS, *reversed(UNITS)):
        run("systemctl", "disable", unit)
        if run("systemctl", "stop", unit).returncode:
            failed.append(unit)
    for path in (USB_HOOK, DNS_HOOK):
        if path.is_file() and not path.is_symlink() and digest(path) == journal["files"].get(str(path)):
            path.unlink()
    run("systemctl", "daemon-reload")
    if run("systemctl", "restart", "dnsmasq.service").returncode:
        failed.append("dnsmasq")
    if run(PROFILE, "restore").returncode:
        failed.append("USB Gadget")
    for profile in PROFILES:
        run(NM, "connection", "down", "id", profile)
    if journal.get("wifi") and run(NM, "-w", "15", "connection", "up", "uuid", journal["wifi"]).returncode:
        failed.append("原 Wi-Fi")
    if failed:
        raise RuntimeError("恢复时存在失败项：" + "、".join(failed))


def activate():
    journal = json.loads(JOURNAL.read_text())
    if journal["phase"] != "prepared":
        raise RuntimeError("安装没有处于待启用状态")
    current = run(NM, "-g", "GENERAL.CON-UUID", "device", "show", "wlan0").stdout.strip()
    journal["wifi"] = current if re.fullmatch("[a-fA-F0-9-]{36}", current) else ""
    journal["phase"] = "activating"
    record(journal)
    try:
        for filename, target in (("usb-profile.conf", USB_HOOK), ("dnsmasq.conf", DNS_HOOK)):
            template = PREFIX / "defaults" / filename
            install_file(template, target, digest(template), journal)
        require("systemctl", "daemon-reload")
        require(PROFILE, "prepare")
        require("systemctl", "restart", "dnsmasq.service")
        for unit in UNITS:
            require("systemctl", "start", unit)
        health()
        require("/usr/local/bin/codexlink-computer", "status")
        require(NM, "-w", "25", "connection", "show", "--active")
        for _ in range(20):
            conn = run(NM, "-g", "GENERAL.CONNECTION", "device", "show", "wlan0")
            if conn.stdout.strip() == PROFILES[0]:
                break
            time.sleep(1)
        else:
            raise RuntimeError("首次设置 Wi-Fi 热点未启动")
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(3)
            sock.connect("/run/codexlink-codex/app-server.sock")
        require("systemctl", "enable", *[u for u in UNITS if u != "codexlink-control.service"], *TIMERS)
        require("systemctl", "start", *TIMERS)
    except (OSError, RuntimeError, subprocess.SubprocessError):
        journal["phase"] = "activation-failed"
        record(journal)
        restore(journal)
        raise
    journal["phase"] = "active"
    record(journal)
    print("CodexLink 已启用。使用 codexlink-install --info 查看连接信息。")


def remove():
    journal = json.loads(JOURNAL.read_text())
    if journal["phase"] not in ("prepared", "preparing", "prepare-failed"):
        restore(journal)
        for name in PROFILES:
            run(NM, "connection", "delete", "id", name)
    for name, sha in reversed(list(journal["files"].items())):
        path = Path(name)
        if path.is_file() and not path.is_symlink() and digest(path) == sha:
            path.unlink()
        elif path.exists():
            print(f"已保留修改过的文件 {path}", file=sys.stderr)
        for parent in path.parents:
            if parent in (Path("/"), Path("/etc"), Path("/usr"), Path("/var")):
                break
            try:
                parent.rmdir()
            except OSError:
                break
    run("systemctl", "daemon-reload")
    journal["phase"] = "removed"
    record(journal)
    print("已卸载程序并保留设备数据。")


def main():
    parser = argparse.ArgumentParser(description="CodexLink OpenStick 安装程序")
    parser.add_argument("action", choices=["check", "prepare", "activate", "activate-installed", "info", "remove"])
    args = parser.parse_args()
    bundle = Path(__file__).resolve().parent
    payload = bundle / "payload"
    if os.geteuid() != 0:
        parser.error("请用 sudo 运行")
    os.umask(0o077)
    if args.action == "check":
        errors = compatibility(payload if payload.is_dir() else None)
        if errors:
            raise RuntimeError("兼容检查发现以下项目。\n- " + "\n- ".join(errors))
        print("兼容检查通过，可以准备安装。")
    elif args.action == "prepare":
        prepare(bundle)
        info()
    elif args.action == "activate":
        if not JOURNAL.exists():
            prepare(bundle)
        if json.loads(JOURNAL.read_text())["phase"] != "prepared":
            raise RuntimeError("安装没有处于待启用状态")
        info()
        require("systemd-run", "--unit=codexlink-install-activate", "--collect", MANAGER, "activate-installed")
        print("启用任务已提交。可用 journalctl -u codexlink-install-activate 查看结果。")
    elif args.action == "activate-installed":
        activate()
    elif args.action == "info":
        info()
    elif args.action == "remove":
        remove()


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(str(exc))
