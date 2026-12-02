#!/usr/bin/python3
from contextlib import closing
import datetime
import http.client
import json
from pathlib import Path
import re
import socket
import sqlite3
import tempfile
import time
from urllib.parse import quote, urlencode


DIRECTORY = Path("/var/lib/mihomo-gateway")
CONTROLLER = "/run/mihomo/controller.sock"
UPSTREAM = "https://chatgpt.com/backend-api/codex/models"
CODEX_LOG = Path("/home/codex/.codex/logs_2.sqlite")
RETRY_TARGET = "codex_core::responses_retry"
SAMPLE_TARGET = "codex_core::session::turn"
TURN_ID = re.compile(r"\bturn_id=([0-9a-f-]{36})\b", re.I)
STREAM_FAILURE = re.compile(
    r"sampling_error=(?:stream disconnected before completion:|request timed out\b)"
    r"|stream connection failed; waiting to retry\b.*\berror=Connection failed:", re.I)


def read(name):
    try:
        return json.loads((DIRECTORY / name).read_text())
    except (OSError, ValueError):
        return {}


def status(state, **details):
    payload = dict(state=state, checkedAt=datetime.datetime.now(datetime.timezone.utc).isoformat(), **details)
    with tempfile.NamedTemporaryFile(mode="w", dir=DIRECTORY, prefix=".nodes-", delete=False) as stream:
        temporary = Path(stream.name)
        json.dump(payload, stream, ensure_ascii=False)
    try:
        temporary.chmod(0o644)
        temporary.replace(DIRECTORY / "nodes.json")
    finally:
        temporary.unlink(missing_ok=True)


def control(method, location, payload=None, timeout=4):
    connection = http.client.HTTPConnection("localhost", timeout=timeout)
    transport = socket.socket(socket.AF_UNIX)
    transport.settimeout(timeout)
    try:
        transport.connect(CONTROLLER)
        connection.sock = transport
        body = json.dumps(payload) if payload is not None else None
        connection.request(method, location, body, {"Content-Type": "application/json"} if body else {})
        response = connection.getresponse()
        raw = response.read()
        return response.status, json.loads(raw) if raw else {}
    finally:
        connection.close()
        transport.close()


def probe(node):
    path = "/providers/proxies/subscription/" + quote(node, safe="") + "/healthcheck?"
    target = path + urlencode(dict(url=UPSTREAM, timeout=4500, expected=401))
    try:
        code, result = control("GET", target, timeout=5.5)
        delay = result.get("delay")
        # A failed target often returns 503/504. A transport/control error is
        # different: callers should not declare every upstream node dead.
        return delay if code == 200 and type(delay) is int and delay > 0 else False
    except (OSError, ValueError, http.client.HTTPException):
        return None


def context():
    system = read("state.json")
    if system.get("connection") == "openstick-setup":
        return "hotspot"
    if system.get("connection") != "openstick-client" or not system.get("gateway"):
        return "noGateway"
    code, settings = control("GET", "/configs")
    if code != 200:
        return "unavailable"
    return settings.get("mode", "unavailable")


def group():
    code, entry = control("GET", "/proxies/Nodes")
    if code != 200:
        raise OSError("node selection unavailable")
    return entry.get("now", ""), [item for item in entry.get("all", []) if isinstance(item, str)]


def recent_stream_failure(now, selected_at, handled_at):
    start = max(now - 90, selected_at + 1, handled_at + 1)
    try:
        with closing(sqlite3.connect(CODEX_LOG.as_uri() + "?mode=ro", uri=True, timeout=.25)) as db:
            rows = db.execute(
                "SELECT ts, target, feedback_log_body FROM logs WHERE ts BETWEEN ? AND ? "
                "AND target IN (?, ?) ORDER BY ts DESC, ts_nanos DESC, id DESC LIMIT 80",
                (start, now, RETRY_TARGET, SAMPLE_TARGET)).fetchall()
    except sqlite3.Error:
        return None
    most_recent = {}
    sampled = set()
    for stamp, target, text in rows:
        match = TURN_ID.search(text or "")
        if not match:
            continue
        turn = match[1]
        if target == SAMPLE_TARGET and "post sampling token usage" in text:
            sampled.add(turn)
        elif target == RETRY_TARGET and turn not in sampled and STREAM_FAILURE.search(text):
            if turn in most_recent:
                return most_recent[turn]
            most_recent[turn] = stamp
    return None


def due(previous, now):
    try:
        return now - datetime.datetime.fromisoformat(previous.get("checkedAt", "")).timestamp() >= 55
    except ValueError:
        return True


def main():
    try:
        check()
    except (OSError, ValueError, http.client.HTTPException):
        status("unavailable")


def check():
    previous = read("nodes.json")
    now = int(time.time())
    mode = context()
    if mode != "rule":
        mode = "bypass" if mode == "direct" else mode
        if previous.get("state") != mode or due(previous, now):
            status(mode)
        return
    current, choices = group()
    same = previous.get("node") == current
    selected_at = previous.get("selectedAt", now) if same else now
    handled_at = previous.get("streamHandledAt", 0)
    resuming = same and previous.get("state") == "checking" and "scanFaultAt" in previous
    fault = None
    if resuming:
        fault = previous["scanFaultAt"]
    elif same:
        fault = recent_stream_failure(now, selected_at, handled_at)
    if same and not fault and previous.get("state") == "ok" and not due(previous, now):
        return
    candidates = [name for name in choices if name not in ("REJECT", "DIRECT")]
    if not candidates:
        status("abnormal", node=current, total=0)
        return
    if current in candidates:
        start = candidates.index(current) + bool(fault)
        candidates = candidates[start:] + candidates[:start]
    order = hash_order(candidates)
    control_failed = False
    visited = 0
    if resuming and previous.get("order") == order:
        visited = min(max(int(previous.get("visited", 0)), 0), len(candidates))
        control_failed = previous.get("controlFailed") is True
    deadline = time.monotonic() + 320
    for i in range(visited, len(candidates)):
        mode = context()
        if mode != "rule":
            status("bypass" if mode == "direct" else mode)
            return
        live, live_list = group()
        if live != current or live_list != choices:
            status("pending", node=live)
            return
        candidate = candidates[i]
        if i or candidate != current or previous.get("state") != "ok":
            status("checking", node=current, visited=i, total=len(candidates), order=order,
                   controlFailed=control_failed, selectedAt=selected_at, streamHandledAt=handled_at,
                   scanFaultAt=fault)
        if time.monotonic() + 6 > deadline:
            return
        tested = probe(candidate)
        control_failed |= tested is None
        if not tested:
            continue
        if context() != "rule" or group() != (current, choices):
            status("pending")
            return
        if candidate != current:
            code, _ = control("PUT", "/proxies/Nodes", {"name": candidate})
            if code != 204 or group()[0] != candidate:
                status("unavailable", node=current)
                return
            selected_at = int(time.time())
            print("Mihomo switched to a working Codex node", flush=True)
        status("ok", node=candidate, latencyMs=tested,
               selectedAt=selected_at, streamHandledAt=fault or handled_at)
        return
    status("unavailable" if control_failed else "abnormal", node=current, total=len(candidates),
           selectedAt=selected_at, streamHandledAt=fault or handled_at)


def hash_order(choices):
    from hashlib import sha256
    return sha256(json.dumps(choices, ensure_ascii=False).encode("utf-8")).hexdigest()


if __name__ == "__main__":
    main()
