"""One explicitly approved USB session. The Unix socket is local to CodexLink."""
import grp
import android_adb
import hashlib
import hmac
import json
import os
import secrets
import select
import socket
import socketserver
import subprocess
import threading
import time
from pathlib import Path
from runpy import run_path

ROOT = Path("/run/codexlink-control")
SOCK = ROOT / "control.sock"
LUN = Path("/sys/kernel/config/usb_gadget/g1/functions/mass_storage.clmedia/lun.0/file")
PACKAGE = Path(__file__).resolve().parent
LOCK = threading.RLock()
SYSTEMS = {"windows7", "windows10", "windows11", "linux", "macos", "android"}
ADB_SYSTEMS = {"android-usb", "android-wifi", "android-tv-usb", "android-tv-wifi"}


def line(stream, limit=4096):
    data = bytearray()
    while len(data) < limit:
        c = stream.recv(1)
        if c == b"\n":
            return bytes(data)
        if not c:
            raise EOFError()
        data += c
    raise ValueError("请求过长")


def reply(stream, ok, msg=""):
    stream.sendall(json.dumps({"ok": ok, "message": msg}).encode() + b"\n")


class Session:
    def __init__(self):
        self.state = "idle"
        self.ticket = self.code = self.digest = self.platform = ""
        self.deadline = self.last = 0
        self.tries = 0
        self.ssh = self.job = None
        self.opening = False
        self.media = False
        self.adb_target = ""
        self.adb_connect = None

    def mark(self, state):
        self.state = state
        tmp = ROOT / "state.tmp"
        tmp.write_text(state)
        tmp.replace(ROOT / "state")

    def eject(self):
        if self.media:
            try:
                LUN.write_text("\n")
            except OSError:
                force = LUN.parent / "forced_eject"
                try:
                    force.write_text("1")
                except OSError:
                    return
            self.media = False
            (ROOT / "media.img").unlink(missing_ok=True)

    def end(self, state, adb_feedback=""):
        if self.ssh:
            try:
                self.ssh.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            self.ssh = None
        if self.job:
            self.job["error"] = "USB 会话已结束"
            self.job["done"].set()
            self.job = None
        self.eject()
        if self.platform in ADB_SYSTEMS:
            self.stop_adb_connect()
            android_adb.stop()
            release_host()
            self.adb_target = ""
        feedback = ROOT / "adb-feedback"
        if adb_feedback:
            feedback.write_text(adb_feedback + "\n")
        else:
            feedback.unlink(missing_ok=True)
        (ROOT / "platform").unlink(missing_ok=True)
        self.ticket = self.code = self.digest = ""
        for name in ("identity","identity.pub","known_hosts","host","host.pub"):
            (ROOT/name).unlink(missing_ok=True)
        self.mark(state)

    def start(self, platform):
        if platform not in SYSTEMS | ADB_SYSTEMS:
            raise ValueError("系统无效")
        if self.state in ("connected", "setup", "checking", "authorizing") or android_adb.HOST.exists():
            raise ValueError("已有控制会话")
        self.end("idle")
        self.platform = platform
        self.ticket = secrets.token_hex(16)
        self.tries = 0
        self.deadline = time.monotonic() + (600 if platform.startswith("android") else 300)
        key = ROOT / "identity"
        for path in (key, ROOT / "identity.pub", ROOT / "known_hosts"):
            path.unlink(missing_ok=True)
        subprocess.run(["ssh-keygen","-q","-t","ed25519","-N","","-f",str(key)], check=True)
        import pwd
        os.chown(key, pwd.getpwnam("codex").pw_uid, grp.getgrnam("codex").gr_gid)
        key.chmod(0o600)
        (ROOT / "platform").write_text(platform)
        if platform in ADB_SYSTEMS:
            android_adb.begin()
            if platform.endswith("-usb"):
                android_adb.switch_host()
            self.mark("setup")
            return
        if platform == "android":
            self.load_media({
                "SETUP.APK": (PACKAGE / "SETUP.APK").read_bytes(),
                "README.TXT": b"Install SETUP.APK and open Codex Link. Follow the on-screen instructions.\r\n",
            }, partitioned=True)
            return
        public = (ROOT / "identity.pub").read_text().strip()
        import base64
        host = ROOT / "host"
        for path in (host, ROOT / "host.pub"):
            path.unlink(missing_ok=True)
        subprocess.run(["ssh-keygen","-q","-t","ed25519","-N","","-f",str(host)],check=True)
        known = ROOT / "known_hosts"
        known.write_text("codexlink-pc "+(ROOT / "host.pub").read_text())
        known.chmod(0o644)
        config = "\n".join((self.ticket,platform,public,base64.b64encode(host.read_bytes()).decode(),""))
        host.unlink()
        files = {"PAIR.CFG": config.encode()}
        if platform.startswith("windows"):
            files["SETUP.EXE"] = (PACKAGE / ("WIN7.EXE" if platform == "windows7" else "SETUP.EXE")).read_bytes()
        else:
            files["SETUP.SH"] = (PACKAGE / "unix-start.sh").read_bytes()
            for arch, name in [("amd64","X64.GZ"),("arm64","ARM64.GZ")]:
                files[name] = (PACKAGE / (platform+"-"+arch+".gz")).read_bytes()
        files["README.TXT"] = ("Windows: open SETUP.EXE. Linux/macOS: run sh ./SETUP.SH.\r\n"
                               "Approve on this computer, then enter the six digits on CodexLink.\r\n").encode()
        self.load_media(files)

    def load_media(self, files, partitioned=False):
        from_image = run_path(str(PACKAGE / "build-media.py"))["image"]
        path = ROOT / "media.img"
        path.write_bytes(from_image(files, partitioned=partitioned))
        LUN.write_text(str(path))
        self.media = True
        self.mark("setup")

    def connect_adb(self, form):
        if self.platform not in ADB_SYSTEMS or self.state != "setup":
            raise ValueError("请先开始 Android ADB 连接")
        if self.platform == "android-tv-wifi":
            self.adb_target, self.adb_connect = android_adb.tv_connect(form)
            self.deadline = time.monotonic() + 45
            self.mark("authorizing")
            return
        if self.platform.endswith("-usb"):
            target = android_adb.wired_target()
        else:
            target = android_adb.wifi_target(form)
        if not android_adb.online(target):
            raise ValueError("ADB 连接未就绪。请核对连接端口，并在设备上确认调试授权")
        self.finish_adb(target)

    def finish_adb(self, target):
        android_adb.save(target)
        self.adb_target = target
        self.mark("connected")

    def stop_adb_connect(self):
        process = self.adb_connect
        if process is None:
            return
        if process.poll() is None:
            process.kill()
        process.communicate()
        self.adb_connect = None

    def poll_tv(self, now):
        try:
            online = android_adb.online(self.adb_target)
        except (OSError, subprocess.SubprocessError):
            online = False
        if online:
            self.stop_adb_connect()
            self.finish_adb(self.adb_target)
            return
        message = ""
        process = self.adb_connect
        if process is not None and process.poll() is not None:
            output = process.communicate()[0].strip()
            self.adb_connect = None
            # ADB may report that authentication failed while the TV prompt is still open.
            pending = (f"connected to {self.adb_target}", f"already connected to {self.adb_target}",
                       f"failed to authenticate to {self.adb_target}")
            if not any(line in pending for line in output.splitlines()):
                message = "无法连接电视。请检查电视的 ADB 开关、IP 地址和端口。"
        if now >= self.deadline:
            message = "等待电视授权超时。请重新连接，并用遥控器确认电视上的调试提示。"
        if message:
            self.end("failed", adb_feedback=message)

    def confirm(self, code):
        if self.state != "setup" or not self.digest:
            raise ValueError("请先在受控端打开程序并允许连接")
        if len(code) != 6 or not code.isascii() or not code.isdigit():
            raise ValueError("请输入六位数字")
        want = hashlib.sha256((self.ticket+code).encode()).hexdigest()
        if not hmac.compare_digest(want,self.digest):
            self.tries += 1
            if self.tries >= 3:
                self.end("failed")
            raise ValueError("配对码错误")
        self.code = code
        self.deadline = time.monotonic()+20
        self.mark("checking")

    def report(self, op, data):
        with LOCK:
            if op == 9 and self.platform == "android" and self.state == "setup":
                return 8, self.ticket.encode()
            if op == 10:
                try:
                    ticket, digest = data.decode("ascii").split(" ")
                except ValueError:
                    return 0, b""
                if self.state not in ("setup","checking") or not hmac.compare_digest(ticket, self.ticket) or len(digest)!=64:
                    return 0, b""
                if self.platform == "android" and self.state == "checking" and not hmac.compare_digest(digest, self.digest):
                    return 0, b""
                self.digest = digest
                return (20, b"" if self.platform == "android" else self.code.encode()) if self.state == "checking" else (1,b"")
            # Tag each subsequent packet with the session capability from the read-only medium.
            if len(data)<32 or not self.ticket or not hmac.compare_digest(data[:32], self.ticket.encode()):
                return 0,b""
            data = data[32:]
            if op == 16 and self.state == "checking":
                self.eject()
                self.mark("connected")
            if self.state != "connected":
                return 0,b""
            self.last = time.monotonic()
            if op == 19:
                self.end("idle")
                return 0,b""
            if op in (12,13,14) and self.job and self.job["sent"]:
                j = self.job
                if op == 12:
                    if len(j["buf"])+len(data)>4*1024*1024:
                        self.end("failed")
                        return 0,b""
                    j["buf"].extend(data)
                else:
                    if op == 14:
                        j["error"] = data.decode(errors="replace")
                    j["done"].set()
                    self.job = None
                return 1,b""
            if op == 17:
                if self.ssh:
                    try: self.ssh.shutdown(socket.SHUT_RDWR)
                    except OSError: pass
                    self.ssh = None
                return 1,b""
            if op == 15 and not self.ssh:
                return 26,b""
            if self.ssh:
                if self.opening:
                    self.opening = False
                    return 27,b""
                try:
                    if op == 15 and data:
                        self.ssh.sendall(data)
                    if select.select([self.ssh],[],[],0)[0]:
                        chunk = self.ssh.recv(470)
                        if chunk:
                            return 25,chunk
                        self.ssh = None
                        return 26,b""
                except OSError:
                    self.ssh = None
                    return 26,b""
            if self.job and not self.job["sent"] and op in (11,16):
                self.job["sent"] = True
                return 21,self.job["request"]
            return 1,b""


def release_host():
    try:
        android_adb.restore_gadget()
    except (OSError, ValueError) as error:
        print(f"无法恢复 USB 外设模式，将重试：{error}", flush=True)


session = Session()


class Handler(socketserver.BaseRequestHandler):
    def handle(self):
        stream = self.request
        stream.settimeout(4)
        try:
            message = json.loads(line(stream))
            action = message["action"]
            with LOCK:
                peer = stream.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12)
                import struct
                uid = struct.unpack("3i",peer)[1]
                if action in ("start","confirm","cancel","adb-confirm") and uid != 0:
                    raise ValueError("需要管理员权限")
                if action == "start":
                    previous = session.state
                    try:
                        session.start(message["value"])
                    except (OSError, ValueError, subprocess.SubprocessError):
                        if previous not in ("setup", "checking", "authorizing", "connected"):
                            session.end("failed")
                        raise
                elif action == "confirm":
                    session.confirm(message["value"])
                elif action == "adb-confirm":
                    session.connect_adb(json.loads(message["value"]) if message["value"] else {})
                elif action == "cancel":
                    session.end("idle")
                elif action == "status":
                    reply(stream,True,session.state)
                    return
                elif session.state != "connected":
                    raise ValueError("受控设备尚未连接")
                elif action == "pipe":
                    if session.platform == "windows7" or session.platform.startswith("android") or session.ssh:
                        raise ValueError("终端不可用或正在使用")
                    reply(stream, True)
                    session.ssh = stream
                    session.opening = True
                elif action == "desktop":
                    if not (session.platform.startswith("windows") or session.platform == "android") or session.job:
                        raise ValueError("屏幕不可用或正在使用")
                    request = message["value"].encode()
                    commands = (b"screen",b"click",b"key",b"text")
                    if session.platform == "android":
                        commands += (b"swipe",)
                    if len(request)>470 or request.split(b" ",1)[0] not in commands:
                        raise ValueError("无效的桌面操作")
                    job = {"request":request,"sent":False,"buf":bytearray(),"done":threading.Event(),"error":""}
                    session.job = job
                else:
                    raise ValueError("未知操作")
            if action == "pipe":
                while True:
                    time.sleep(0.1)
                    with LOCK:
                        if session.ssh is not stream:
                            return
            elif action == "desktop":
                if not job["done"].wait(30):
                    with LOCK:
                        if session.job is job: session.end("failed")
                    raise ValueError("屏幕操作超时")
                if job["error"]:
                    raise ValueError(job["error"])
                reply(stream,True)
                stream.sendall(job["buf"])
            else:
                reply(stream,True)
        except (OSError,ValueError,KeyError,EOFError,subprocess.SubprocessError) as e:
            try: reply(stream,False,str(e))
            except OSError: pass


def begin():
    with LOCK:
        android_adb.stop()
        release_host()
        if LUN.exists():
            session.media = bool(LUN.read_text().strip())
            session.eject()
        (ROOT / "platform").unlink(missing_ok=True)
        (ROOT / "adb-feedback").unlink(missing_ok=True)
        session.mark("idle")
        SOCK.unlink(missing_ok=True)
        server = socketserver.ThreadingUnixStreamServer(str(SOCK),Handler)
        server.daemon_threads = True
        os.chown(SOCK,0,grp.getgrnam("codex").gr_gid)
        SOCK.chmod(0o660)
    threading.Thread(target=server.serve_forever,daemon=True).start()
    def monitor():
        misses = 0
        while True:
            time.sleep(1)
            with LOCK:
                now = time.monotonic()
                if session.state == "authorizing":
                    try:
                        session.poll_tv(now)
                    except OSError as error:
                        print(f"电视 ADB 连接状态更新失败：{error}", flush=True)
                        session.end("failed")
                    continue
                if session.state == "connected" and session.adb_target:
                    try:
                        online = android_adb.online(session.adb_target)
                    except (OSError, subprocess.SubprocessError):
                        online = False
                    misses = 0 if online else misses + 1
                    if misses >= 3:
                        session.end("failed")
                        misses = 0
                    continue
                misses = 0
                if session.state in ("idle", "failed"):
                    release_host()
                if (session.state in ("setup","checking") and now>session.deadline) or (
                        session.state=="connected" and now-session.last>12):
                    session.end("failed")
    threading.Thread(target=monitor,daemon=True).start()

