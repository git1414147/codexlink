from pathlib import Path
import gzip
import struct
p=Path(__file__).parent
if (p/"windows-386.bin").exists():
    (p/"native"/"terminal.gz").write_bytes(gzip.compress((p/"windows-386.bin").read_bytes(),mtime=0))
for f in [p/"SETUP.EXE",p/"WIN7.EXE"]:
    if f.exists():
        b=bytearray(f.read_bytes());o=struct.unpack_from("<I",b,60)[0]+22
        struct.pack_into("<H",b,o,struct.unpack_from("<H",b,o)[0]|0x400);f.write_bytes(b)

