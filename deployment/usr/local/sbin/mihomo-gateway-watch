#!/usr/bin/python3
import concurrent.futures
import datetime
import http.client
import ipaddress
import json
import os
import pathlib
import socket
import subprocess
import sys

STATE = pathlib.Path("/var/lib/mihomo-gateway/state.json")
SOCKET = "/run/mihomo/controller.sock"
PROBES = (
    ("Google", "www.google.com", "/generate_204", (204,)),
    ("GitHub", "api.github.com", "/", (200,)),
    ("OpenAI", "api.openai.com", "/v1/models", (200, 401)),
    ("Codex", "chatgpt.com", "/backend-api/codex/models", (200, 401)),
)

class Control(http.client.HTTPConnection):
    def connect(self):
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.settimeout(self.timeout)
        self.sock.connect(SOCKET)

def controller(method, body=None):
    conn = Control("localhost", timeout=4)
    try:
        data=json.dumps(body).encode() if body else None
        conn.request(method,"/configs",data,{"Content-Type":"application/json"})
        r=conn.getresponse()
        b=r.read()
        if r.status not in (200,204):
            raise OSError("Mihomo control HTTP " + str(r.status))
        return json.loads(b) if b else None
    finally:
        conn.close()

def default_gateway():
    ipv4=[]
    for line in pathlib.Path("/proc/net/route").read_text().splitlines()[1:]:
        fields=line.split()
        if len(fields)<8: continue
        iface, dest, gateway, flags, _, _, metric, mask = fields[:8]
        if dest=="00000000" and mask=="00000000" and int(flags,16)&3==3:
            ipv4.append((int(metric), iface, str(ipaddress.IPv4Address(bytes.fromhex(gateway)[::-1]))))
    if ipv4:
        _, iface, gateway=min(ipv4)
        return iface,gateway
    ipv6=[]
    path=pathlib.Path("/proc/net/ipv6_route")
    if path.exists():
        for line in path.read_text().splitlines():
            fields=line.split()
            if len(fields)!=10: continue
            dst, length, src, src_len, gateway, metric, _, _, flags, iface=fields
            if int(dst,16)==0 and int(length,16)==0 and int(src_len,16)==0 and int(gateway,16)!=0 and int(flags,16)&3==3 and not int(flags,16)&0x200:
                ipv6.append((int(metric,16),iface,str(ipaddress.IPv6Address(int(gateway,16)))))
    if ipv6:
        _,iface,gateway=min(ipv6)
        return iface,gateway
    return "",""

def wifi_mode():
    result=subprocess.run(["/usr/bin/nmcli","--colors","no","-g","GENERAL.CONNECTION","device","show","wlan0"],
                          capture_output=True,text=True,timeout=4)
    return result.stdout.strip() if result.returncode==0 else ""

def check(probe):
    name,host,path,want=probe
    conn=http.client.HTTPSConnection(host,timeout=4)
    try:
        conn.request("GET",path,headers={"User-Agent":"CodexLink-Gateway-Check/1.0","Connection":"close"})
        status=conn.getresponse().status
        return {"name":name,"ok":status in want,"status":status}
    except (OSError,http.client.HTTPException):
        return {"name":name,"ok":False}
    finally:
        conn.close()

def bounded_probe(probe):
    try:
        result=subprocess.run([sys.executable,__file__,"--probe",probe[0]],
                              capture_output=True,text=True,timeout=7,check=True)
        return json.loads(result.stdout)
    except (ValueError,OSError,subprocess.SubprocessError):
        return {"name":probe[0],"ok":False}

def collect(previous):
    connection=wifi_mode()
    state={"checkedAt":datetime.datetime.now(datetime.timezone.utc).isoformat(),
           "connection":connection,"gateway":"","interface":"","mode":None,"mainHealthy":None,
           "probes":[],"consecutiveFailures":0,"reason":"noGateway"}
    if connection=="openstick-setup":
        state["reason"]="hotspot"
        return state,"rule"
    interface,gateway=default_gateway()
    state.update(interface=interface,gateway=gateway)
    if not gateway:
        return state,"rule"
    with concurrent.futures.ThreadPoolExecutor(max_workers=len(PROBES)) as pool:
        state["probes"]=list(pool.map(bounded_probe,PROBES))
    results={probe["name"]:probe["ok"] for probe in state["probes"]}
    healthy=results["Codex"] and results["OpenAI"] and (results["Google"] or results["GitHub"])
    same_path=(previous.get("gateway"),previous.get("interface"))==(gateway,interface)
    failures=(previous.get("consecutiveFailures",0) if same_path else 0)+1
    state.update(mainHealthy=healthy,reason="ok" if healthy else "probeFailed",
                 consecutiveFailures=0 if healthy else failures)
    if healthy:
        return state,"direct"
    if same_path and previous.get("mode")=="direct" and failures<2:
        return state,"direct"
    return state,"rule"

def read_status():
    try:
        return json.loads(STATE.read_text())
    except (OSError,ValueError):
        return {}

def main():
    previous=read_status()
    try:
        state,requested=collect(previous)
        try:
            current=controller("GET").get("mode")
            if current!=requested:
                controller("PATCH",{"mode":requested})
                current=controller("GET").get("mode")
                print("Mihomo mode: "+str(current),flush=True)
            state["mode"]=current
        except (OSError,ValueError,http.client.HTTPException):
            state["mode"]=None
            state["controllerError"]=True
        tmp=STATE.with_suffix(".next")
        tmp.write_text(json.dumps(state),encoding="utf-8")
        os.chmod(tmp,0o644)
        tmp.replace(STATE)
    except (ValueError,OSError,subprocess.SubprocessError) as error:
        print("Gateway check failed: "+type(error).__name__,file=sys.stderr)
        sys.exit(1)

if __name__=="__main__":
    if len(sys.argv)==3 and sys.argv[1]=="--probe":
        probe=next((p for p in PROBES if p[0]==sys.argv[2]),None)
        if probe is None:
            sys.exit(2)
        print(json.dumps(check(probe)))
    else:
        main()
