"""Vendor-defined HID over a private FunctionFS function, independent of ADB."""

import errno
import os
import selectors
import struct
import sys
import socket
import session
import threading
import time
from pathlib import Path

from_echo = struct.Struct("<2sBBIH502s")
report = bytes.fromhex("06caff0901a101150026ff00750896000209018102960002090191029600020901b102c0")


def descriptors(interval, max_packet):
    interface = bytes.fromhex("090400000203000001")
    hid = bytes.fromhex("09211101000122") + struct.pack("<H", len(report))
    in_endpoint = struct.pack("<BBBBHB", 7, 5, 0x81, 3, max_packet, interval)
    out_endpoint = struct.pack("<BBBBHB", 7, 5, 0x02, 3, max_packet, interval)
    return interface + hid + in_endpoint + out_endpoint


feature_reply = bytes(512)

def answer(request):
    if len(request) != from_echo.size: return bytes(512)
    magic, version, op, seq, size, buf = from_echo.unpack(request)
    if magic != b"CL" or version != 1 or size > 502: return bytes(512)
    op, buf = session.session.report(op,buf[:size])
    return from_echo.pack(magic,version,op,seq,len(buf),buf)

def setup(ep, packet):
    global feature_reply
    request_type, request, value, _, length = struct.unpack("<BBHHH", packet)
    if request_type & 0x80:
        kind = value >> 8
        if request == 6 and kind == 0x22:
            os.write(ep, report[:length])
        elif request == 6 and kind == 0x21:
            os.write(ep, (bytes.fromhex("09211101000122") + struct.pack("<H", len(report)))[:length])
        elif request == 1 and kind == 3:
            os.write(ep,feature_reply[:length])
        elif request_type & 0x60 == 0x20 and request in (1, 2, 3):
            os.write(ep, (b"\x01" if request == 3 else bytes(length))[:length])
        else:
            os.read(ep, 0)  # Stall unsupported device-to-host class requests.
    elif request_type & 0x60 == 0x20 and request in (9, 10, 11):
        payload = os.read(ep,length)
        if request == 9 and value >> 8 == 3: feature_reply = answer(payload)
    else:
        os.write(ep, b"")


def serve_reports(receiver, sender, enabled):
    first = True
    while True:
        enabled.wait()
        try:
            request = os.read(receiver, from_echo.size)
            if len(request)==512:
                os.write(sender,answer(request))
        except OSError as error:
            if error.errno not in (errno.EAGAIN, errno.ESHUTDOWN, errno.ENODEV):
                print(f"USB report failed: {error}", file=sys.stderr, flush=True)
            time.sleep(0.01)


def serve(root):
    directory = Path(root)
    control = os.open(directory / "ep0", os.O_RDWR | os.O_NONBLOCK)
    data = descriptors(1, 64) + descriptors(4, 512)
    os.write(control, struct.pack("<IIIII", 3, 20 + len(data), 3, 4, 4) + data)
    strings = struct.pack("<H", 0x409) + b"CodexLink USB Data\0"
    os.write(control, struct.pack("<IIII", 2, 16 + len(strings), 1, 1) + strings)
    sender = os.open(directory / "ep1", os.O_WRONLY)
    receiver = os.open(directory / "ep2", os.O_RDONLY)
    listening = selectors.DefaultSelector()
    listening.register(control, selectors.EVENT_READ)
    enabled = threading.Event()
    threading.Thread(target=serve_reports, args=(receiver, sender, enabled), daemon=True).start()
    session.begin()
    notify = os.environ.get("NOTIFY_SOCKET")
    if notify:
        with socket.socket(socket.AF_UNIX,socket.SOCK_DGRAM) as sock:
            sock.sendto(b"READY=1",notify.replace("@","\x00",1) if notify.startswith("@") else notify)
    try:
        while True:
            for event, _ in listening.select():
                if event.fd != control:
                    continue
                events = os.read(control, 12 * 8)
                for offset in range(0, len(events), 12):
                    packet = events[offset:offset + 12]
                    if packet[8] == 2:
                        enabled.set()
                    elif packet[8] in (1, 3):
                        enabled.clear()
                    elif packet[8] == 4:
                        try:
                            setup(control, packet[:8])
                        except OSError as error:
                            if error.errno not in (errno.EL2HLT, errno.EIDRM, errno.EAGAIN):
                                print(f"USB control request failed: {error}", file=sys.stderr, flush=True)
    finally:
        for endpoint in (control, sender, receiver):
            os.close(endpoint)


if __name__ == "__main__":
    serve(sys.argv[1])
