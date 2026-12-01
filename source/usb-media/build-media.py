"""Build the read-only USB recovery media without host disk utilities."""

import argparse
import struct
from pathlib import Path


SECTOR = 512
SECTORS = 8192
FAT_SECTORS = 32
ROOT_ENTRIES = 128


def image(files):
    disk = bytearray(SECTORS * SECTOR)
    struct.pack_into(
        "<3s8sHBHBHHBHHHII", disk, 0, b"\xeb\x3c\x90", b"MSDOS5.0", SECTOR,
        1, 1, 2, ROOT_ENTRIES, SECTORS, 0xF8, FAT_SECTORS, 32, 64, 0, 0,
    )
    struct.pack_into("<BBBI11s8s", disk, 36, 0x80, 0, 0x29, 0xC0DE1001, b"CODEXLINK  ", b"FAT16   ")
    disk[510:512] = b"\x55\xaa"
    fat = memoryview(disk)[SECTOR : (1 + FAT_SECTORS) * SECTOR]
    struct.pack_into("<HH", fat, 0, 0xFFF8, 0xFFFF)
    root = (1 + 2 * FAT_SECTORS) * SECTOR
    data_start = root + ROOT_ENTRIES * 32
    struct.pack_into("<11sB", disk, root, b"CODEXLINK  ", 8)
    cluster = 2
    for entry, (name, content) in enumerate(files.items(), 1):
        if entry == ROOT_ENTRIES:
            raise ValueError("Too many USB media files")
        stem, extension = name.split(".")
        dos_name = f"{stem:8}{extension:3}".encode("ascii")
        if len(dos_name) != 11:
            raise ValueError(name)
        count = (len(content) + SECTOR - 1) // SECTOR
        location = data_start + (cluster - 2) * SECTOR
        if location + count * SECTOR > len(disk):
            raise ValueError("USB media contents exceed the disk size")
        struct.pack_into("<11sB12xHHI", disk, root + entry * 32,
                         dos_name, 0x21, 0x5D7E, cluster if count else 0, len(content))
        for next_cluster in range(cluster, cluster + count):
            last = next_cluster == cluster + count - 1
            struct.pack_into("<H", fat, next_cluster * 2, 0xFFFF if last else next_cluster + 1)
        disk[location : location + len(content)] = content
        cluster += count
    disk[(1 + FAT_SECTORS) * SECTOR : root] = fat
    return disk


def windows_setup(standard):
    first_step = ""
    if standard:
        first_step = r'''
powershell.exe -NoProfile -Command "$build = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').CurrentBuildNumber; if ([int]$build -lt 18362) { exit 2 }; if (-not (Test-Path (Join-Path $env:windir 'INF\usbncm.inf'))) { exit 3 }"
if errorlevel 1 goto fallback
'''
    repair = ""
    if standard:
        repair = r'''
if not errorlevel 1 goto connected
echo Checking whether the Windows driver can be repaired. Approve Windows if prompted.
powershell.exe -NoProfile -Command "try { $inf = Join-Path $env:windir 'INF\usbncm.inf'; $p = Start-Process -FilePath (Join-Path $env:windir 'System32\pnputil.exe') -ArgumentList ('/add-driver ' + [char]34 + $inf + [char]34 + ' /install') -Verb RunAs -Wait -PassThru -ErrorAction Stop; exit $p.ExitCode } catch { exit 1 }"
if errorlevel 1 goto fallback
timeout /t 8 /nobreak >nul
ping -4 -n 2 -w 1500 192.168.74.1 | find "TTL=" >nul
'''
    failure = ("Driver setup did not complete. Select Compatibility mode on the codexlink web page."
               if standard else "USB connection could not be verified. See the codexlink web page for help.")
    script = r'''@echo off
setlocal
title codexlink USB network setup
if /i "%~1"=="local" goto local
set "job=%TEMP%\codexlink-setup-%RANDOM%-%RANDOM%.cmd"
copy /y "%~f0" "%job%" >nul || goto fallback
start "codexlink" "%ComSpec%" /d /c ""%job%" local"
exit /b
:local
cd /d "%TEMP%"
''' + first_step + r'''
echo Return to the codexlink web page and click the button to finish and restore the network adapter.
echo Wait for Windows to recognize the adapter, then press any key here.
pause >nul
timeout /t 5 /nobreak >nul
ping -4 -n 2 -w 1500 192.168.74.1 | find "TTL=" >nul
''' + repair + r'''
if errorlevel 1 goto fallback
:connected
echo USB connection verified. Open a website to check Internet access.
goto close
:fallback
echo ''' + failure + r'''
:close
pause
if /i "%~1"=="local" del "%~f0" >nul 2>&1
'''
    return script.replace("\n", "\r\n").encode("ascii")


def linux_setup(module):
    return f"""#!/bin/sh
set -eu
module={module}
if [ ! -d "/sys/module/$module" ]; then
    if [ "$(id -u)" -eq 0 ]; then
        modprobe "$module" 2>/dev/null || true
    elif command -v sudo >/dev/null 2>&1; then
        sudo modprobe "$module" 2>/dev/null || true
    fi
fi
if [ -d "/sys/module/$module" ] ||
   grep -qsE "/$module[.]ko$" "/lib/modules/$(uname -r)/modules.builtin"; then
    echo 'Driver available. Return to the web page and finish to restore the network adapter.'
else
    echo 'The current system could not load this driver. Try a different connection option.'
    exit 1
fi
""".encode("ascii")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for name, standard in (("windows", True), ("rndis", False)):
        files = {
            "SETUP.CMD": windows_setup(standard),
            "README.TXT": ("在电脑上双击 SETUP.CMD，按窗口提示操作。兼容模式仍无法连接时，"
                           "请查看 codexlink 管理页上的「控制电脑」提示。\r\n").encode("utf-8-sig"),
        }
        (args.output / f"{name}.img").write_bytes(image(files))
    for name, module in (("linux", "cdc_ncm"), ("linux-ecm", "cdc_ether"), ("linux-rndis", "rndis_host")):
        files = {
            "SETUP.SH": linux_setup(module),
            "README.TXT": ("在当前目录打开终端，运行 sh ./SETUP.SH。\r\n"
                           "检查成功后，回到 codexlink 管理页，点击「完成，切回网卡」。\r\n"
                           "检查失败时，可关闭窗口并尝试其他方案。\r\n").encode("utf-8-sig"),
        }
        (args.output / f"{name}.img").write_bytes(image(files))


if __name__ == "__main__":
    main()
