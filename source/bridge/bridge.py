#!/usr/bin/python3
import fcntl
import ipaddress
import os
from pathlib import Path
import signal
import socket
import struct
import subprocess
import sys
import time

BASE=Path('/usr/local/lib/codexlink-c/bridge')
STATE=Path('/run/codexlink-bridge/status')
USB='cxusb0'
WIFI='wlan0'
BLOCK=['INPUT','-i',USB,'-p','udp','--sport','68','--dport','67','-j','DROP']
CHAIN='CODEXLINK_BRIDGE'

def ipt(*args, check=True):
    return subprocess.run(['/usr/sbin/iptables','-w','3',*args],check=check,
                          stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode

def remove(rule):
    while ipt('-C',*rule,check=False)==0:
        ipt('-D',*rule)

def setup():
    if ipt('-C',*BLOCK,check=False):
        ipt('-I',*BLOCK)

def forward(network=None):
    jumps=[['FORWARD','-i',src,'-o',dst,'-j',CHAIN] for src,dst in [(USB,WIFI),(WIFI,USB)]]
    if not network:
        for rule in jumps:remove(rule)
        ipt('-F',CHAIN,check=False);ipt('-X',CHAIN,check=False)
        return
    ipt('-N',CHAIN,check=False);ipt('-F',CHAIN)
    ipt('-A',CHAIN,'-i',USB,'-s',network,'-j','ACCEPT')
    ipt('-A',CHAIN,'-o',USB,'-d',network,'-j','ACCEPT')
    for rule in jumps:
        if ipt('-C',*rule,check=False):ipt('-I',*rule)

def addr_info(interface):
    with socket.socket(socket.AF_INET,socket.SOCK_DGRAM) as s:
        def get(request):return socket.inet_ntoa(fcntl.ioctl(s,request,struct.pack('256s',interface.encode()))[20:24])
        return get(0x8915),get(0x891b)

def snapshot():
    try:
        if Path('/sys/class/net/'+USB+'/carrier').read_text().strip()!='1':return None
        ip,mask=addr_info(WIFI)
        if not any(line.split()[:2]==[WIFI,'00000000'] for line in Path('/proc/net/route').read_text().splitlines()):return None
        return (socket.if_nametoindex(USB),ip,str(ipaddress.IPv4Network((ip,mask),strict=False)))
    except (ValueError,OSError):return None

def status(text):
    tmp=STATE.with_suffix('.tmp');tmp.write_text(text);tmp.replace(STATE)

def run():
    running=True
    def stop(*_):
        nonlocal running
        running=False
    signal.signal(signal.SIGTERM,stop)
    proc=None;previous=None
    try:
        status('waiting')
        while running:
            current=snapshot()
            if current!=previous or (proc and proc.poll() is not None):
                if proc:
                    if proc.poll() is None:proc.terminate()
                    proc.wait(timeout=5);proc=None
                forward()
                status('waiting')
                if current:
                    _,ip,network=current
                    forward(network)
                    proc=subprocess.Popen([str(BASE/'libc.so'),'--library-path',str(BASE),str(BASE/'relayd'),
                                           '-I',WIFI,'-I',USB,'-D','-P','-L',ip,'-T','17820'])
                    time.sleep(.15)
                    status('active' if proc.poll() is None else 'error')
                previous=current
            time.sleep(1)
    finally:
        if proc and proc.poll() is None:proc.terminate();proc.wait(timeout=5)
        forward()

if sys.argv[1]=='prepare':setup()
elif sys.argv[1]=='stop':
    forward();remove(BLOCK)
else:run()
