"""Build the read-only USB recovery media without host disk utilities."""

import argparse
import struct
from pathlib import Path


SECTOR = 512
SECTORS = 8192
FAT_SECTORS = 32
ROOT_ENTRIES = 128


def image(files, partitioned=False):
    # Keep the independent driver-setup images untouched. This copy is for computer control.
    if "SETUP.EXE" in files:
        files = dict(files)
        files["HID.CAB"] = (Path(__file__).resolve().parent / "HID.CAB").read_bytes()
    sectors = max(SECTORS, 16384 if sum(map(len,files.values())) > 4000000 else SECTORS)
    fat_sectors = (sectors * 2 + SECTOR - 1) // SECTOR
    disk = bytearray(sectors * SECTOR)
    struct.pack_into(
        "<3s8sHBHBHHBHHHII", disk, 0, b"\xeb\x3c\x90", b"MSDOS5.0", SECTOR,
        1, 1, 2, ROOT_ENTRIES, sectors, 0xF8, fat_sectors, 32, 64, 0, 0,
    )
    struct.pack_into("<BBBI11s8s", disk, 36, 0x80, 0, 0x29, int.from_bytes(__import__("os").urandom(4),"little"), b"CODEXLINK  ", b"FAT16   ")
    disk[510:512] = b"\x55\xaa"
    fat = memoryview(disk)[SECTOR : (1 + fat_sectors) * SECTOR]
    struct.pack_into("<HH", fat, 0, 0xFFF8, 0xFFFF)
    root = (1 + 2 * fat_sectors) * SECTOR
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
    disk[(1 + fat_sectors) * SECTOR : root] = fat
    if not partitioned:
        return disk
    start_sector = 2048
    struct.pack_into("<I", disk, 28, start_sector)
    mbr = bytearray(start_sector * SECTOR)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\xfe\xff\xff", 0x0E,
                     b"\xfe\xff\xff", start_sector, sectors)
    mbr[510:512] = b"\x55\xaa"
    return mbr + disk


