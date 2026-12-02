"""Isolated ADB server for one Android control session."""
import grp
import ipaddress
import struct
import os
import pwd
import shutil
import subprocess
import time
from pathlib import Path

ROOT = Path("/run/codexlink-control")
HOME = ROOT / "adb-session"
SOCK = HOME / "server"
TARGET = ROOT / "adb-target"
PACKAGE = Path(__file__).resolve().parent
GADGET = Path("/sys/kernel/config/usb_gadget/g1")
ROLE = Path("/sys/devices/platform/soc/78d9000.usb/ci_hdrc.0/role")
HOST = ROOT / "android-host"
PORT = ROOT / "android-udc"
PROCESS = None


def binary():
    bundled = PACKAGE / "adb-runtime" / "adb"
    return str(bundled) if bundled.is_file() else "/usr/bin/adb"


def switch_host():
    if ROLE.read_text().strip() != "gadget":
        raise ValueError("USB 接口当前无法切换为主机")
    udc = GADGET / "UDC"
    PORT.write_text(udc.read_text().strip() or "ci_hdrc.0")
    HOST.touch()
    try:
        if udc.read_text().strip():
            udc.write_text("\n")
        ROLE.write_text("host\n")
        if ROLE.read_text().strip() != "host":
            raise ValueError("USB 主机模式切换失败")
    except (OSError, ValueError):
        restore_gadget()
        raise


def restore_gadget():
    if not HOST.exists():
        return
    if ROLE.read_text().strip() != "gadget":
        ROLE.write_text("gadget\n")
    udc = GADGET / "UDC"
    if not udc.read_text().strip():
        udc.write_text(PORT.read_text() + "\n")
    HOST.unlink()
    PORT.unlink(missing_ok=True)


def command(*args):
    return [binary(), "-L", "localfilesystem:" + str(SOCK), *args]


def identity():
    user = pwd.getpwnam("codex")
    return {"user": user.pw_uid, "group": user.pw_gid,
            "env": {"HOME": str(HOME), "PATH": "/usr/bin:/bin", "ADB_MDNS_AUTO_CONNECT": "none",
                    "ADB_LIBUSB": "0"}}


def call(*args, code=None, timeout=5):
    return subprocess.run(command(*args), input=code if code is not None else "", text=True,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout, **identity())


def stop():
    global PROCESS
    TARGET.unlink(missing_ok=True)
    if PROCESS is not None:
        if PROCESS.poll() is None:
            PROCESS.terminate()
            try:
                PROCESS.wait(timeout=2)
            except subprocess.TimeoutExpired:
                PROCESS.kill()
                PROCESS.wait()
        PROCESS = None
    shutil.rmtree(HOME, ignore_errors=True)


def begin():
    global PROCESS
    stop()
    HOME.mkdir(mode=0o700)
    options = identity()
    os.chown(HOME, options["user"], options["group"])
    PROCESS = subprocess.Popen(command("nodaemon", "server"), stdin=subprocess.DEVNULL, **options)
    for _ in range(80):
        if SOCK.is_socket():
            return
        if PROCESS.poll() is not None:
            break
        time.sleep(0.05)
    raise ValueError("无法启动 Codex Link 的 ADB 服务")


def field_port(value, device="手机"):
    if not isinstance(value, str) or not value.isascii() or not value.isdecimal() or len(value) > 5:
        raise ValueError(f"请输入{device}的 ADB 端口")
    port = int(value)
    if not 1 <= port <= 65535:
        raise ValueError("端口必须在 1 到 65535 之间")
    return port


def lan_address(value, device):
    if not isinstance(value, str):
        raise ValueError(f"请输入正确的{device} IPv4 地址")
    try:
        address = ipaddress.IPv4Address(value)
    except ValueError:
        raise ValueError(f"请输入正确的{device} IPv4 地址") from None
    if address.is_loopback or address.is_unspecified or address.is_multicast:
        raise ValueError(f"请使用与 Codex Link 同网段的{device}地址")
    routes = [line.split() for line in Path("/proc/net/route").read_text().splitlines()[1:]]
    def on_link(route):
        destination, gateway, flags, mask = (int(route[i], 16) for i in (1, 2, 3, 7))
        local = struct.unpack("<I", address.packed)[0]
        host = local & ~mask
        unicast = bin(mask).count("1") >= 31 or 0 < host < (0xffffffff ^ mask)
        return route[0] != "lo" and not gateway and mask and flags & 1 and unicast and local & mask == destination
    if not any(on_link(route) for route in routes):
        raise ValueError(f"请将{device}与 Codex Link 连到同一个局域网")
    return address


def wifi_target(form):
    address = lan_address(form.get("Address"), "手机")
    connect = field_port(form.get("ConnectPort"))
    pairing = field_port(form.get("PairPort"))
    code = form.get("PairCode", "")
    if not isinstance(code, str) or len(code) != 6 or not code.isascii() or not code.isdecimal():
        raise ValueError("请输入设备显示的六位无线调试配对码")
    result = call("pair", f"{address}:{pairing}", code=code + "\n")
    if result.returncode or "Successfully paired" not in result.stdout:
        raise ValueError("无线配对失败。请在设备上重新打开配对码，并核对地址和配对端口")
    target = f"{address}:{connect}"
    call("connect", target)
    return target


def tv_connect(form):
    address = lan_address(form.get("Address"), "电视")
    port = field_port(form.get("ConnectPort") or "5555", "电视")
    target = f"{address}:{port}"
    process = subprocess.Popen(command("connect", target), stdin=subprocess.DEVNULL, text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **identity())
    return target, process


def wired_target():
    result = call("-d", "get-state")
    if result.returncode or result.stdout.strip() != "device":
        if "unauthorized" in result.stdout:
            raise ValueError("请解锁手机，在手机上点「允许 USB 调试」，再点确认")
        raise ValueError("尚未识别到已授权的手机。请检查数据线、供电和 USB 调试")
    target = call("-d", "get-serialno").stdout.strip()
    if not target or target == "unknown":
        raise ValueError("无法读取手机的 USB 序列号")
    return target


def online(target):
    result = call("-s", target, "get-state", timeout=3)
    return result.returncode == 0 and result.stdout.strip() == "device"


def save(target):
    temporary = TARGET.with_suffix(".tmp")
    temporary.write_text(target + "\n")
    os.chown(temporary, 0, grp.getgrnam("codex").gr_gid)
    temporary.chmod(0o640)
    temporary.replace(TARGET)
