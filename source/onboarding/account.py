#!/usr/bin/python3
import base64
import fcntl
import json
import os
from pathlib import Path
import secrets
import socket
import struct
import subprocess
import sys
import time
from urllib.parse import urlsplit

ROOT=Path("/run/codexlink-login")
PENDING=ROOT/"pending.json"

class RPC:
    def __init__(self):
        self.s=socket.socket(socket.AF_UNIX);self.s.settimeout(9);self.s.connect("/run/codexlink-codex/app-server.sock")
        self.f=self.s.makefile("rb")
        key=base64.b64encode(os.urandom(16)).decode()
        self.s.sendall(("GET / HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: "+key+"\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        if b" 101 " not in self.f.readline(1024):raise OSError()
        while self.f.readline(4096).strip():pass
        self.seq=0
        self.call("initialize",{"clientInfo":{"name":"codexlink-login","version":"1.0"}})
        self.send(1,json.dumps({"method":"initialized"}).encode())
    def send(self,op,data):
        n=len(data);hdr=bytes([128|op,128|n]) if n<126 else bytes([128|op,254])+struct.pack("!H",n)
        mask=os.urandom(4);self.s.sendall(hdr+mask+bytes(b^mask[i%4] for i,b in enumerate(data)))
    def receive(self):
        while True:
            h,n=self.f.read(2);n &=127
            if n==126:n=struct.unpack("!H",self.f.read(2))[0]
            elif n==127:n=struct.unpack("!Q",self.f.read(8))[0]
            if n>8*1024*1024:raise OSError()
            b=self.f.read(n);op=h&15
            if op==8:raise OSError()
            if op==9:self.send(10,b)
            if op==1:return json.loads(b)
    def call(self,method,params):
        self.seq+=1;self.send(1,json.dumps(dict(id=self.seq,method=method,params=params)).encode())
        while True:
            r=self.receive()
            if r.get("id")==self.seq:
                if "error" in r:raise ValueError("Codex 暂时无法完成请求，请检查代理或稍后重试")
                return r.get("result") or {}
    def signed(self):return bool(self.call("account/read",{"refreshToken":False}).get("account"))

def read():
    try:return json.loads(PENDING.read_text())
    except (FileNotFoundError,ValueError):return {}

def write(v):
    t=PENDING.with_name("pending.tmp");t.write_text(json.dumps(v));os.replace(t,PENDING)

def lock():
    f=(ROOT/"lock").open("a");fcntl.flock(f,fcntl.LOCK_EX);return f

def worker(key):
    try:
        c=RPC();r=c.call("account/login/start",{"type":"chatgptDeviceCode"})
        url=r["verificationUrl"];u=urlsplit(url)
        if u.scheme!="https" or not u.hostname or u.hostname not in ("auth.openai.com","openai.com","chatgpt.com"):raise ValueError()
        with lock():
            state=read()
            if state.get("key")!=key:
                c.call("account/login/cancel",{"loginId":r["loginId"]});return
            state.update(step="waiting",url=url,code=r["userCode"],loginId=r["loginId"]);write(state)
        c.s.settimeout(850)
        while True:
            msg=c.receive();p=msg.get("params") or {}
            if msg.get("method")=="account/login/completed" and p.get("loginId")==r["loginId"]:
                if not p.get("success"):raise ValueError()
                with lock():
                    if read().get("key")==key:PENDING.unlink(missing_ok=True)
                return
    except Exception:
        with lock():
            if read().get("key")==key:write({"step":"failed","key":key,"until":time.time()+60})

def main(action):
    os.umask(0o077);ROOT.mkdir(mode=0o700,exist_ok=True)
    if action=="worker":
        worker(sys.argv[2]);return {}
    c=RPC()
    if action=="audit":
        ids=[];cursor=None
        while True:
            result=c.call("thread/loaded/list",{"limit":100,"cursor":cursor})
            ids+=result.get("data",[]);cursor=result.get("nextCursor")
            if not cursor:break
        active=0
        for i in ids:
            t=c.call("thread/read",{"threadId":i,"includeTurns":False})["thread"]
            if t.get("status",{}).get("type")=="active":active+=1
        return {"active":active,"signed":c.signed()}
    if action=="logout":
        if main("audit")["active"]:raise ValueError("仍有进行中的 Codex 对话")
        c.call("account/logout",{});return {"signed":c.signed()}
    signed=c.signed()
    with lock():
        state=read()
        if signed or state.get("until",0)<time.time():
            PENDING.unlink(missing_ok=True);state={}
        if action=="cancel":
            if state.get("loginId"):c.call("account/login/cancel",{"loginId":state["loginId"]})
            PENDING.unlink(missing_ok=True);state={}
        if action=="start" and not signed and state.get("step") not in ("starting","waiting"):
            key=secrets.token_hex(16)
            state=dict(key=key,step="starting",until=time.time()+900);write(state)
            subprocess.Popen([sys.executable,__file__,"worker",key],stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,start_new_session=True)
        return {"signed":signed,**{k:state[k] for k in ("step","code","url") if k in state}}

if __name__=="__main__":
    try:print(json.dumps(main(sys.argv[1])))
    except Exception:print(json.dumps({"error":"Codex 暂时无法完成请求，请检查设备连接后重试"}));sys.exit(1)

