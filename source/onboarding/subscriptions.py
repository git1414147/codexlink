#!/usr/bin/python3
"""Manage a local Mihomo provider, keeping subscription credentials outside the web API."""
import base64
from concurrent.futures import ThreadPoolExecutor
import fcntl
import grp
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.parse
import urllib.request

import yaml

ROOT = Path("/var/lib/codexlink")
CONFIG = Path("/etc/mihomo/config.yaml")
PROVIDER = Path("/var/lib/mihomo/subscription.yaml")
META = ROOT / "proxy-subscription.json"
LIMIT = 4194304
LATENCY_BATCH = 24

def atomic(path, data, mode, gid=-1):
    with tempfile.NamedTemporaryFile(dir=path.parent,delete=False) as f:
        tmp=Path(f.name)
        try:
            os.fchmod(f.fileno(),mode)
            if gid>=0: os.fchown(f.fileno(),-1,gid)
            f.write(data); f.flush(); os.fsync(f.fileno())
            tmp.replace(path)
        finally: tmp.unlink(missing_ok=True)

def control(method, path, body=None):
    c=http.client.HTTPConnection("localhost",timeout=8)
    try:
        c.sock=socket.socket(socket.AF_UNIX);c.sock.settimeout(8);c.sock.connect("/run/mihomo/controller.sock")
        c.request(method,path,json.dumps(body) if body is not None else None,{"Content-Type":"application/json"})
        r=c.getresponse(); raw=r.read()
        if r.status>=300:raise ValueError("Mihomo 未接受路线配置")
        return json.loads(raw) if raw else {}
    finally:c.close()

def address(url):
    parts=urllib.parse.urlsplit(url)
    if len(url)>4096 or parts.scheme not in ("https","http") or not parts.hostname or any(c.isspace() for c in url):
        raise ValueError("请输入完整的 HTTP 或 HTTPS 订阅网址")
    return url

def fetch(url):
    try:
        req=urllib.request.Request(address(url),headers={"User-Agent":"clash.meta/CodexLink","Accept-Encoding":"identity"})
        with urllib.request.urlopen(req,timeout=12) as r:
            address(r.geturl());raw=r.read(LIMIT+1)
        if len(raw)>LIMIT:raise ValueError()
        data=yaml.safe_load(raw)
        nodes=data.get("proxies") if isinstance(data,dict) else None
        if not isinstance(nodes,list) or not 0<len(nodes)<=4096:raise ValueError()
        result={}
        for node in nodes:
            if not isinstance(node,dict):continue
            name=node.get("name")
            if not isinstance(name,str) or not 0<len(name)<=200:continue
            if name in ("DIRECT","REJECT","Nodes") or name in result or not isinstance(node.get("type"),str):continue
            if any(ord(c)<32 for c in name):continue
            result[name]=node
        if not result:raise ValueError("订阅中没有可用路线")
        return result
    except (OSError,ValueError,TypeError,yaml.YAMLError,RecursionError) as e:
        if isinstance(e,ValueError) and str(e)=="订阅中没有可用路线":raise
        raise ValueError("下载失败或订阅格式无效，请检查网址和网络后重试") from None

def loaded():
    if META.exists():return json.loads(META.read_text())
    cfg=yaml.safe_load(CONFIG.read_text())
    old=(cfg.get("proxy-providers") or {}).get("subscription") or {}
    url=old.get("url","")
    nodes={}
    if url and PROVIDER.exists():
        for n in (yaml.safe_load(PROVIDER.read_text()) or {}).get("proxies",[]):
            if isinstance(n,dict) and isinstance(n.get("name"),str):nodes[n["name"]]=n
    return dict(url=url,nodes=nodes,selected=list(nodes),updated=0)

def view(state):
    names=list(state["nodes"])
    return dict(configured=bool(state["url"] and names),routes=names,selected=state["selected"],updated=state["updated"],
                revision=hashlib.sha256(json.dumps([state["url"],names,state["selected"],state["updated"]],ensure_ascii=False).encode()).hexdigest())


def measure_latency(node):
    if (str(node.get("type", "")).lower() in ("hysteria", "hysteria2", "tuic", "wireguard")
            or node.get("network") in ("quic", "kcp")):
        return {"status": "unsupported"}
    host, port = node.get("server"), node.get("port")
    if not isinstance(host, str) or not host or type(port) not in (int, str):
        return {"status": "unreachable"}
    try:
        port = int(port)
        if not 1 <= port <= 65535:
            return {"status": "unreachable"}
        addresses = socket.getaddrinfo(host.removeprefix("[").removesuffix("]"), port, type=socket.SOCK_STREAM)
    except (OSError, ValueError, UnicodeError):
        return {"status": "unreachable"}

    timed_out = False
    deadline = time.monotonic() + 2.5
    for family, kind, proto, _, address in addresses:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            break
        try:
            with socket.socket(family, kind, proto) as connection:
                connection.settimeout(min(1.25, remaining))
                started = time.perf_counter()
                connection.connect(address)
                return {"status": "ok", "ms": max(1, round((time.perf_counter() - started) * 1000))}
        except (socket.timeout, TimeoutError):
            timed_out = True
        except OSError:
            continue
    return {"status": "timeout" if timed_out else "unreachable"}


def probe_routes(form):
    check = form.get("check", "tcp")
    if check == "codex":
        import codex_probe
        batch_limit = codex_probe.BATCH
    elif check == "tcp":
        batch_limit = LATENCY_BATCH
    else:
        raise ValueError("测试类型无效")
    with (ROOT/"proxy-subscription.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_SH)
        state = loaded()
        if form.get("revision") != view(state)["revision"]:
            raise ValueError("路线已更新，请重新打开路线选择")
        nodes = state["nodes"]
        names = list(nodes)
        indices = form.get("indices")
        if not isinstance(indices, list) or not 0 < len(indices) <= batch_limit or not all(
                type(index) is int and 0 <= index < len(names) for index in indices):
            raise ValueError("测试路线无效")
        indices = list(dict.fromkeys(indices))

    with (ROOT/"proxy-latency.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise ValueError("设备正在测试节点，请稍后重试") from None
        if check == "codex":
            return {"results": codex_probe.check_routes([(index, names[index]) for index in indices], nodes)}
        with ThreadPoolExecutor(max_workers=min(8, len(indices))) as workers:
            measurements = workers.map(measure_latency, (nodes[names[index]] for index in indices))
            return {"results": [{"index": index, **result} for index, result in zip(indices, measurements)]}

def checkpoint(mode):
    previous={}
    for path in (CONFIG,PROVIDER,META):
        previous[path.name]=base64.b64encode(path.read_bytes()).decode() if path.exists() else None
    atomic(ROOT/"subscription-transaction.json",json.dumps({"previous":previous,"mode":mode}).encode(),0o600)

def recover():
    journal=ROOT/"subscription-transaction.json"
    if not journal.exists():return
    saved=json.loads(journal.read_text())
    gid=grp.getgrnam("mihomo").gr_gid
    for path in (CONFIG,PROVIDER,META):
        data=saved["previous"][path.name]
        if data is None:path.unlink(missing_ok=True)
        else:atomic(path,base64.b64decode(data),0o600 if path==META else 0o640,-1 if path==META else gid)
    control("PUT","/configs?force=true",{"payload":CONFIG.read_text()})
    control("PATCH","/configs",{"mode":saved["mode"]})
    journal.unlink()

def apply(state):
    gid=grp.getgrnam("mihomo").gr_gid
    chosen=state["selected"]
    original=CONFIG.read_bytes()
    base=yaml.safe_load(original)
    groups=[g for g in base["proxy-groups"] if g.get("name")=="Nodes"]
    if len(groups)!=1:raise ValueError("找不到设备的 Nodes 代理组")
    group=groups[0]
    providers=base.setdefault("proxy-providers",{})
    if chosen:
        providers["subscription"]={"type":"file","path":"./subscription.yaml","health-check":{"enable":False}}
        group.pop("proxies",None);group.pop("filter",None);group["use"]=["subscription"]
    else:
        providers.pop("subscription",None);group.pop("use",None);group.pop("filter",None);group["proxies"]=["REJECT"]
    new=yaml.safe_dump(base,allow_unicode=True,sort_keys=False).encode()
    data=json.dumps({"proxies":[state["nodes"][n] for n in chosen]},ensure_ascii=False).encode()
    mode=control("GET","/configs").get("mode","rule")
    reload_config=original!=new
    def activate(reload):
        if reload:
            control("PUT","/configs?force=true",{"payload":CONFIG.read_text()})
            control("PATCH","/configs",{"mode":mode})
        elif chosen:control("PUT","/providers/proxies/subscription")
    checkpoint(mode)
    try:
        if chosen:atomic(PROVIDER,data,0o640,gid)
        if reload_config:atomic(CONFIG,new,0o640,gid)
        activate(reload_config)
        live=control("GET","/proxies/Nodes").get("all",[])
        if live!=(chosen or ["REJECT"]):raise ValueError("部分路线未通过 Mihomo 验证")
        if not chosen:PROVIDER.unlink(missing_ok=True)
        atomic(META,json.dumps(state,ensure_ascii=False).encode(),0o600)
        (ROOT/"subscription-transaction.json").unlink()
    except BaseException:
        recover()
        raise

def perform(action,form):
    if action == "latency":
        return probe_routes(form)
    with (ROOT/"proxy-subscription.lock").open("a") as lock:
        fcntl.flock(lock,fcntl.LOCK_EX)
        recover()
        state=loaded()
        if action=="status":return view(state)
        if action=="reset":state=dict(url="",nodes={},selected=[],updated=0)
        elif action in ("save","refresh","daily"):
            if action=="daily" and (not state["url"] or time.time()-state["updated"]<86400):return {}
            url=address(form.get("url","")) if action=="save" else state["url"]
            if not url:raise ValueError("请先添加订阅")
            nodes=fetch(url)
            selected=[n for n in state["selected"] if n in nodes] if url==state["url"] else []
            state=dict(url=url,nodes=nodes,selected=selected,updated=int(time.time()))
        elif action=="select":
            if form.get("revision")!=view(state)["revision"]:raise ValueError("路线已更新，请重新打开路线选择")
            selected=form.get("selected")
            if "indices" in form:
                names=list(state["nodes"]);indices=form["indices"]
                if not isinstance(indices,list) or not all(type(i) is int and 0<=i<len(names) for i in indices):
                    raise ValueError("路线选择无效")
                selected=[names[i] for i in indices]
            if not isinstance(selected,list) or not selected or not all(isinstance(n,str) and n in state["nodes"] for n in selected):raise ValueError("请至少选择一条可用路线")
            state["selected"]=list(dict.fromkeys(selected))
        else:raise ValueError("未知操作")
        apply(state);return view(state)

if __name__=="__main__":
    try:
        action=sys.argv[1]
        form=json.load(sys.stdin) if action not in ("daily","reset","status") else {}
        print(json.dumps(perform(action,form),ensure_ascii=False))
    except Exception as e:
        print(json.dumps({"error":str(e) if type(e) is ValueError and not isinstance(e,json.JSONDecodeError) else "代理配置暂时不可用"},ensure_ascii=False))
        sys.exit(1)

