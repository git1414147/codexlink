from pathlib import Path
import gzip

for binary in Path(__file__).parent.glob("*.bin"):
    name = binary.stem.replace("darwin","macos") + ".gz"
    binary.with_name(name).write_bytes(gzip.compress(binary.read_bytes(),compresslevel=6,mtime=0))

