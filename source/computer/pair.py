"""Prepare a USB pairing disk and verify the authorized computer over USB SSH."""

import base64
import hashlib
import hmac
import importlib.util
import ipaddress
import json
import os
import pwd
import re
import shutil
import socket
import ssl
import struct
import subprocess
import sys
from pathlib import Path


FILES = Path(__file__).resolve().parent
STATE = Path("/var/lib/codexlink/computer")
CLIENT = STATE / "client"
PENDING = STATE / "pending"
USB = "192.168.74.1"
PLATFORMS = {"windows7", "windows10", "windows11", "linux", "macos"}


def run(args, timeout=5, user=None):
    if user:
        args = ["/usr/sbin/runuser", "-u", user, "--", *args]
    return subprocess.run(args, timeout=timeout, capture_output=True, text=True, check=True).stdout


def put(path, content, owner=None):
    temp = path.with_suffix(path.suffix + ".new")
    temp.write_text(content)
    temp.chmod(0o600)
    if owner:
        os.chown(temp, owner.pw_uid, owner.pw_gid)
    temp.replace(path)


def start(platform):
    if platform not in PLATFORMS:
        raise ValueError("invalid platform")
    PENDING.mkdir(mode=0o700, exist_ok=True)
    spec = importlib.util.spec_from_file_location("media", FILES / "build-media.py")
    media = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(media)
    files = {}
    if platform != "windows7":
        key = PENDING / "key"
        if not key.exists():
            run(["/usr/bin/ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C",
                 "codexlink-computer", "-f", str(key)])
        files["PAIR.PUB"] = (PENDING / "key.pub").read_bytes()
    if platform.startswith("windows"):
        files["SETUP.EXE"] = (FILES / "SETUP.EXE").read_bytes()
        files["MODE.TXT"] = platform.encode("ascii")
        if platform == "windows7":
            instructions = ("双击 SETUP.EXE，授权远程桌面并复制配对信息。"
                            "此模式需要 Windows 7 SP1 专业版、企业版或旗舰版，"
                            "并启用可用的 .NET Framework 4.8 与 TLS 1.2。\r\n")
        else:
            instructions = "双击 SETUP.EXE，在电脑上确认授权。\r\n"
        files["README.TXT"] = instructions.encode("utf-8-sig")
    else:
        files["SETUP.SH"] = (FILES / "unix-setup.sh").read_bytes()
        files["README.TXT"] = "在终端进入此 U 盘目录，运行 sh ./SETUP.SH。\r\n".encode("utf-8-sig")
    disk = PENDING / "computer.img"
    disk.write_bytes(media.image(files))
    put(PENDING / "target.json", json.dumps({"platform": platform}))


def address():
    device_id = Path("/etc/codexlink-id").read_text().strip().lower()
    mac = "02:56:" + ":".join(re.findall("..", device_id))
    lines = Path("/var/lib/misc/dnsmasq.leases").read_text().splitlines()
    matches = [line.split()[2] for line in lines if len(line.split()) >= 3 and line.split()[1] == mac]
    if not matches:
        raise ValueError("waiting for the computer USB address")
    ip = ipaddress.IPv4Address(matches[-1])
    if ip not in ipaddress.IPv4Network("192.168.74.0/24") or ip.packed[-1] not in range(2, 255):
        raise ValueError("invalid USB address")
    return str(ip)


def pinned_key(ip, fingerprint):
    if not re.fullmatch(r"SHA256:[a-zA-Z0-9+/]{43}", fingerprint):
        raise ValueError("invalid host fingerprint")
    keys = run(["/usr/bin/ssh-keyscan", "-T", "2", "-t", "ed25519", ip], timeout=3)
    for line in keys.splitlines():
        fields = line.split()
        if len(fields) != 3 or fields[0] != ip or fields[1] != "ssh-ed25519":
            continue
        sha256 = hashlib.sha256(base64.b64decode(fields[2], validate=True)).digest()
        if "SHA256:" + base64.b64encode(sha256).decode().rstrip("=") == fingerprint:
            return line
    raise ValueError("computer host fingerprint did not match")


def options(ip, user, key, known):
    return [
        "/usr/bin/ssh", "-F", "/dev/null", "-b", USB, "-i", str(key),
        "-o", "IdentitiesOnly=yes", "-o", "ConnectTimeout=3",
        "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes",
        "-o", "GlobalKnownHostsFile=/dev/null", "-o", f"UserKnownHostsFile={known}",
        "-l", user, ip,
    ]


def probe(destination, ip):
    if run([*options(ip, destination["user"], destination["key"], destination["known"]),
            "echo codexlink-ready"], timeout=5).strip() != "codexlink-ready":
        raise ValueError("SSH confirmation failed")


def screen_ready(platform, ip):
    if not platform.startswith("windows"):
        return False
    try:
        with socket.create_connection((ip, 3389), timeout=1, source_address=(USB, 0)):
            return True
    except OSError:
        return False


def screen_fingerprint(ip):
    request = bytes.fromhex("030000130ee000000000000100080003000000")
    with socket.create_connection((ip, 3389), timeout=2, source_address=(USB, 0)) as connection:
        with connection.makefile("rb") as response:
            connection.sendall(request)
            header = response.read(4)
            if len(header) != 4 or header[:2] != b"\x03\x00" or struct.unpack_from("!H", header, 2)[0] != 19:
                raise ValueError("invalid remote desktop response")
            body = response.read(15)
            if (len(body) != 15 or body[1] != 0xD0 or body[7] != 2 or
                    struct.unpack_from("<HI", body, 9) not in ((8, 1), (8, 2))):
                raise ValueError("remote desktop TLS not available")
        # Validate this self-signed certificate against the locally displayed fingerprint.
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        tls.minimum_version = ssl.TLSVersion.TLSv1_2
        tls.check_hostname = False
        tls.verify_mode = ssl.CERT_NONE
        with tls.wrap_socket(connection, server_hostname=ip) as encrypted:
            certificate = encrypted.getpeercert(binary_form=True)
            return "SHA256:" + base64.b64encode(hashlib.sha256(certificate).digest()).decode().rstrip("=")


def verify_screen(ip, approved):
    if not hmac.compare_digest(screen_fingerprint(ip), approved):
        raise ValueError("remote desktop certificate did not match")


def save_profile(target):
    CLIENT.mkdir(mode=0o700, exist_ok=True)
    CLIENT.chmod(0o711)
    put(CLIENT / "target.json", json.dumps(target))
    (CLIENT / "target.json").chmod(0o644)
    for pattern in ("key-*", "known-*"):
        for old in CLIENT.glob(pattern):
            if str(old) not in (target.get("key"), target.get("known")):
                old.unlink()
    shutil.rmtree(PENDING)


def remember_screen(platform, ip):
    path = STATE / "screen-ready"
    if screen_ready(platform, ip):
        put(path, ip + "\n")
    else:
        path.unlink(missing_ok=True)


def connect(account, fingerprint):
    if not re.fullmatch(r"[\w][\w.@-]{0,63}", account, re.ASCII):
        raise ValueError("invalid account")
    target = json.loads((PENDING / "target.json").read_text())
    target["user"] = account
    ip = address()
    if target["platform"] == "windows7":
        verify_screen(ip, fingerprint)
        save_profile(dict(target, ip=ip, screenFingerprint=fingerprint))
        put(STATE / "screen-ready", ip + "\n")
        put(STATE / "screen-only", "1\n")
        return
    host_key = pinned_key(ip, fingerprint)
    known = PENDING / "known"
    put(known, host_key + "\n")
    probe(dict(target, key=PENDING / "key", known=known), ip)
    owner = pwd.getpwnam("codex")
    CLIENT.mkdir(mode=0o700, exist_ok=True)
    CLIENT.chmod(0o711)
    key_id = hashlib.sha256((PENDING / "key.pub").read_bytes()).hexdigest()[:16]
    key = CLIENT / ("key-" + key_id)
    known = CLIENT / ("known-" + key_id)
    put(key, (PENDING / "key").read_text(), owner)
    put(known, host_key + "\n", owner)
    save_profile(dict(target, key=str(key), known=str(known), ip=ip))
    (STATE / "screen-only").unlink(missing_ok=True)
    remember_screen(target["platform"], ip)


def main(argv):
    command = argv[0]
    if command == "shell":
        target = json.loads((CLIENT / "target.json").read_text())
        if target["platform"] == "windows7":
            print(f"此电脑仅配对了 Windows 远程桌面：{target['ip']}:3389")
            return
        ssh = options(target["ip"], target["user"], target["key"], target["known"])
        os.execv(ssh[0], [*ssh, *argv[1:]])
    os.umask(0o077)
    STATE.mkdir(mode=0o711, exist_ok=True)
    STATE.chmod(0o711)
    if command == "start":
        start(*argv[1:])
    elif command == "connect":
        connect(argv[1])
    elif command == "reconnect":
        target = json.loads((CLIENT / "target.json").read_text())
        if target["platform"] == "windows7":
            verify_screen(target["ip"], target["screenFingerprint"])
            put(STATE / "screen-ready", target["ip"] + "\n")
            put(STATE / "screen-only", "1\n")
        else:
            probe(target, target["ip"])
            remember_screen(target["platform"], target["ip"])
    elif command == "cancel":
        shutil.rmtree(PENDING, ignore_errors=True)
    else:
        raise ValueError("unknown operation")


if __name__ == "__main__":
    try:
        main(sys.argv[1:])
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"Computer pairing: {error}", file=sys.stderr)
        sys.exit(1)
