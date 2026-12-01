"""Check Codex reachability through individual subscription nodes."""
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import html
import http.client
import json
import os
from pathlib import Path
import re
import secrets
import signal
import socket
import ssl
import subprocess
import tempfile
import time


HOST = "chatgpt.com"
PATH = "/backend-api/codex/models"
BATCH = 8
DENIED_CODES = {
    "unsupported_country_region_territory", "unsupported_country", "country_not_supported",
    "unsupported_region", "region_not_supported", "ip_not_allowed", "ip_not_authorized",
    "ip_address_not_allowed", "ip_address_blocked", "ip_blocked", "ip_banned",
}
DENIED_MESSAGES = (
    "services are not available in your country",
    "is not available in your country",
    "not available in your region",
    "access from your country is not supported",
    "access from your location is not supported",
    "not supported in your country or region",
    "you are not in a supported country",
    "you are not in an eligible country",
    "outside of a supported country or territory",
    "has banned your ip address",
    "has blocked your ip address",
    "your ip address is blocked",
    "your ip address is not allowed",
    "不在符合条件的国家",
    "不在支援的國家",
    "不在支持的国家",
    "不支持您所在的国家或地区",
    "您的国家或地区不在支持范围",
)


def denied_message(text):
    normalized = " ".join(html.unescape(re.sub(r"<[^>]{1,256}>", " ", text)).lower().split())
    return any(message in normalized for message in DENIED_MESSAGES)


def denied_content(entry, depth=0):
    if isinstance(entry, str):
        return denied_message(entry)
    if not isinstance(entry, dict) or depth >= 5:
        return False
    if any(str(entry.get(key, "")).lower() in DENIED_CODES for key in ("code", "type")):
        return True
    return any(denied_content(entry.get(key), depth + 1) for key in ("error", "detail", "message", "response"))


def classify(status, challenge, raw):
    if (challenge or "").lower() == "challenge":
        return "unknown"
    if raw:
        body = raw.decode("utf-8", errors="replace")
        try:
            response = json.loads(body)
        except (ValueError, RecursionError):
            if denied_message(body):
                return "denied"
            for line in body.splitlines():
                if not line.startswith("data:"):
                    continue
                try:
                    event = json.loads(line[5:])
                except (ValueError, RecursionError):
                    continue
                if denied_content(event):
                    return "denied"
        else:
            if denied_content(response):
                return "denied"
    return "reachable" if status == 401 or 200 <= status < 300 else "unknown"


def check_port(port, auth, context):
    conn = http.client.HTTPSConnection("127.0.0.1", port, timeout=5, context=context)
    try:
        conn.set_tunnel(HOST, 443, {"Host": HOST + ":443", "Proxy-Authorization": auth})
        conn.request("GET", PATH, headers={"Host": HOST, "Accept": "application/json",
                                           "User-Agent": "CodexLink", "Connection": "close"})
        response = conn.getresponse()
        raw = response.read(32768)
        return classify(response.status, response.getheader("cf-mitigated"), raw)
    except (OSError, http.client.HTTPException):
        return "unknown"
    finally:
        conn.close()


def reserve_ports(count, stack):
    ports = []
    for _ in range(count):
        local = stack.enter_context(socket.socket())
        local.bind(("127.0.0.1", 0))
        ports.append(local.getsockname()[1])
    return ports


def wait_for_ports(process, ports):
    ready = set()
    deadline = time.monotonic() + 3
    while len(ready) < len(ports) and time.monotonic() < deadline:
        if process.poll() is not None:
            return None
        for port in set(ports) - ready:
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=0.1):
                    ready.add(port)
            except OSError:
                pass
        if len(ready) < len(ports):
            time.sleep(0.06)
    return ready


def close_process(process):
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        os.killpg(process.pid, signal.SIGKILL)
        process.wait()


def proxy_chain(name, nodes):
    order = []
    while name in nodes and name not in order and len(order) < 16:
        node = nodes[name]
        if node.get("type") in ("direct", "reject"):
            return []
        order.append(name)
        name = node.get("dialer-proxy")
        if not name or name == "DIRECT":
            return order
        if not isinstance(name, str):
            break
    return []


def check_batch(items, nodes):
    username, password = "codexlink", secrets.token_urlsafe(18)
    auth = "Basic " + base64.b64encode(f"{username}:{password}".encode()).decode()
    chains = [proxy_chain(name, nodes) for _, name in items]
    candidates = [item for item, chain in zip(items, chains) if chain]
    known = {name for chain in chains for name in chain}
    if not candidates:
        return {}

    with tempfile.TemporaryDirectory(prefix="codexlink-probe-", dir="/run") as work:
        config_path = Path(work) / "config.json"
        with ExitStack() as reservations:
            ports = reserve_ports(len(candidates), reservations)
            config = {
                "allow-lan": False, "mode": "rule", "log-level": "silent", "find-process-mode": "off",
                "ipv6": True,
                "proxies": [nodes[name] for name in sorted(known)],
                "listeners": [{"name": f"codex-probe-{index}", "type": "http",
                               "listen": "127.0.0.1", "port": port, "proxy": name,
                               "users": [{"username": username, "password": password}]}
                              for (index, name), port in zip(candidates, ports)],
                "rules": ["MATCH,REJECT"],
            }
            config_path.write_text(json.dumps(config, ensure_ascii=False), encoding="utf-8")
        process = subprocess.Popen(
            ["/usr/bin/timeout", "--kill-after=2s", "20s", "/usr/local/bin/mihomo",
             "-d", work, "-f", str(config_path)],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            env={**os.environ, "GOMAXPROCS": "2", "GOMEMLIMIT": "48MiB"}, start_new_session=True,
        )
        try:
            ready = wait_for_ports(process, ports)
            if ready is None:
                return None
            context = ssl.create_default_context()
            with ThreadPoolExecutor(max_workers=len(candidates)) as workers:
                replies = workers.map(lambda port: check_port(port, auth, context) if port in ready else "unknown",
                                      ports)
                return {index: status for (index, _), status in zip(candidates, replies)}
        finally:
            close_process(process)


def check_routes(items, nodes):
    results = check_batch(items, nodes)
    if results is None and len(items) > 1:
        middle = len(items) // 2
        return check_routes(items[:middle], nodes) + check_routes(items[middle:], nodes)
    return [{"index": index, "status": (results or {}).get(index, "unknown")} for index, _ in items]
