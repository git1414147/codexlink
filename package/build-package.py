#!/usr/bin/python3
"""Build the portable release from the CodexLink source and local runtime."""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

CHECKOUT_SOURCE = Path(__file__).resolve().parent.parent / "source"
SOURCE = CHECKOUT_SOURCE if CHECKOUT_SOURCE.is_dir() else Path("/var/lib/codexlink/files/CodexLink/source")
LIVE = Path("/usr/local/lib/codexlink-c")
TOOLS = Path(__file__).resolve().parent
UNITS = Path("/etc/systemd/system")
NAME = "CodexLink-OpenStick-arm64"
RUNTIME = ("codex", "codex-code-mode-host", "codex-exec-server")
BINARIES = ("codex", "codexlink-computer", "mihomo", "mihomo-node", "cloudflared", "bwrap")
UNIT_FILES = ("codexlink.service", "codexlink-codex.service", "codexlink-sshd.service",
              "codexlink-control.service", "codexlink-tunnel.service", "codexlink-bridge.service",
              "codexlink-subscription-refresh.service", "codexlink-subscription-refresh.timer",
              "mihomo.service", "mihomo-gateway.service", "mihomo-gateway.timer",
              "mihomo-node-watch.service", "mihomo-node-watch.timer")


def build(root):
    payload = root / "payload"
    prefix = payload / "usr/local/lib/codexlink-c"

    def copy(src, dst, mode=None):
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        dst.chmod(mode if mode is not None else (0o755 if os.access(src, os.X_OK) else 0o644))

    for directory in ("public", "onboarding", "bridge", "computer"):
        for src in (LIVE / directory).rglob("*"):
            if src.is_file() and "__pycache__" not in src.parts:
                copy(src, prefix / src.relative_to(LIVE))
    for src in (SOURCE / "computer/raw").glob("LICENSE-*"):
        copy(src, prefix / "computer/raw" / src.name)
    for src in (SOURCE / "licenses").iterdir():
        copy(src, prefix / "licenses" / src.name)
    for name in BINARIES:
        copy(Path("/usr/local/bin") / name, payload / "usr/local/bin" / name, 0o755)
    for name in RUNTIME:
        copy(Path("/usr/local/libexec/codex") / name, payload / "usr/local/libexec/codex" / name, 0o755)
    for name in ("mihomo-gateway-watch", "mihomo-node-watch"):
        copy(Path("/usr/local/sbin") / name, payload / "usr/local/sbin" / name, 0o755)
    for name in ("mihomo-gateway-watch", "mihomo-node-watch"):
        watcher = payload / "usr/local/sbin" / name
        watcher.write_text(watcher.read_text().replace('"openstick-setup"', '"codexlink-setup"').replace(
            '"openstick-client"', '"codexlink-client"'))

    for name in UNIT_FILES:
        copy(UNITS / name, payload / "etc/systemd/system" / name, 0o644)
    for name, unit in (("90-usb-gadget.conf", "codexlink.service"), ("95-usb-control.conf", "codexlink.service"),
                       ("90-web-key.conf", "codexlink-sshd.service")):
        entry = Path("etc/systemd/system") / f"{unit}.d" / name
        copy(Path("/") / entry, payload / entry, 0o644)
    unit = payload / "etc/systemd/system/codexlink.service"
    unit.write_text(unit.read_text().replace(
        "Wants=NetworkManager.service", "Wants=codexlink-usb-net.service NetworkManager.service").replace(
        "After=NetworkManager.service", "After=codexlink-usb-net.service NetworkManager.service"))
    net = payload / "etc/systemd/system/codexlink-usb-net.service"
    net.write_text("""[Unit]
Description=CodexLink USB LAN routing
After=netfilter-persistent.service
Before=codexlink.service

[Service]
Type=oneshot
RemainAfterExit=yes
RuntimeDirectory=codexlink-usb-net
ExecStart=/usr/local/sbin/codexlink-usb-firewall start
ExecStopPost=/usr/local/sbin/codexlink-usb-firewall stop

[Install]
WantedBy=multi-user.target
""")
    copy(SOURCE / "99-codexlink-usb.rules", payload / "etc/udev/rules.d/99-codexlink-usb.rules", 0o644)
    adb_rule = SOURCE / "computer/raw/99-codexlink-android-adb.rules"
    if adb_rule.is_file():
        copy(adb_rule, payload / "etc/udev/rules.d" / adb_rule.name, 0o644)
    copy(TOOLS / "usb-profile.sh", payload / "usr/local/sbin/codexlink-usb-profile", 0o755)
    copy(TOOLS / "firewall.sh", payload / "usr/local/sbin/codexlink-usb-firewall", 0o755)
    copy(TOOLS / "install.py", payload / "usr/local/sbin/codexlink-install", 0o755)
    copy(TOOLS / "install.py", root / "install.sh", 0o755)
    copy(TOOLS / "README.md", root / "README.md", 0o644)
    copy(TOOLS / "THIRD_PARTY.md", root / "THIRD_PARTY.md", 0o644)

    defaults = prefix / "defaults"
    defaults.mkdir()
    copy(TOOLS / "mihomo.yaml", defaults / "mihomo.yaml", 0o644)
    usb_dhcp = (SOURCE / "98-codexlink-usb-dhcp.conf").read_text()
    (defaults / "dnsmasq.conf").write_text(usb_dhcp + "listen-address=192.168.73.1\n"
        "dhcp-range=tag:wlan0,192.168.73.10,192.168.73.200,255.255.255.0,12h\n")
    (defaults / "usb-profile.conf").write_text(
        "[Service]\nExecStartPost=/usr/local/sbin/codexlink-usb-profile prepare\n")
    subprocess.run(["python3", SOURCE / "usb-media/build-media.py", defaults / "usb-drivers"], check=True)

    with tempfile.TemporaryDirectory(prefix="codexlink-c-package-build.", dir="/var/tmp") as tmp:
        src_dir = Path(tmp)
        for p in SOURCE.iterdir():
            if p.suffix in (".c", ".h", ".inc") or p.name == "build.sh":
                copy(p, src_dir / p.name)
        shutil.copytree(SOURCE / "include", src_dir / "include")
        device = src_dir / "device.c"
        changed = device.read_text().replace('"openstick-client"', '"codexlink-client"').replace(
            '"openstick-setup"', '"codexlink-setup"').replace(
            "5fd37c70-304a-4901-a02f-70ae678e6827", "452ea54e-dbbc-4372-af83-4d7292fe05b9").replace(
            "d3b74a1d-35c7-40a8-a708-ee9b5f597566", "a49348ea-cabb-429a-9aa9-bce9cfd35bc5")
        device.write_text(changed)
        subprocess.run(["sh", "build.sh"], cwd=tmp, check=True)
        copy(src_dir / "codexlink-c", prefix / "codexlink-c", 0o755)

    with (root / "SHA256SUMS").open("w") as manifest:
        for p in sorted(payload.rglob("*")):
            if p.is_file():
                with p.open("rb") as f:
                    sha = hashlib.sha256()
                    for data in iter(lambda: f.read(1024**2), b""):
                        sha.update(data)
                print(sha.hexdigest(), p.relative_to(payload), sep="  ", file=manifest)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="codexlink-release.", dir="/var/tmp") as tmp:
        root = Path(tmp) / NAME
        root.mkdir()
        build(root)
        temporary = output.with_name("." + output.name + ".tmp")
        try:
            with temporary.open("wb") as file:
                tar = subprocess.Popen(["tar", "--sort=name", "--owner=0", "--group=0", "-C", tmp, "-cf", "-", NAME],
                                       stdout=subprocess.PIPE)
                try:
                    subprocess.run(["gzip", "-1", "-n"], stdin=tar.stdout, stdout=file, check=True)
                finally:
                    tar.stdout.close()
                    if tar.wait():
                        raise RuntimeError("tar failed")
            temporary.chmod(0o644)
            temporary.replace(output)
        finally:
            temporary.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
