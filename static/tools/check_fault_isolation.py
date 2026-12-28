"""Reject native T6 fixture code in an unstripped firmware ELF."""
import argparse
from pathlib import Path
import subprocess


def check(path, nm):
    with path.open("rb") as stream:
        if stream.read(4) != b"\x7fELF":
            raise ValueError(f"{path} is not ELF")
        stream.seek(0)
        marker = b"RP2_T6_HOST_ONLY"
        tail = b""
        while block := stream.read(65536):
            if marker in tail + block:
                raise ValueError(f"{path} contains host fault evidence")
            tail = block[-len(marker):]
    data = subprocess.run([nm, "--defined-only", str(path)], text=True,
                          capture_output=True, timeout=60, check=True).stdout
    names = {line.split()[-1].lstrip("_") for line in data.splitlines() if line.strip()}
    if not names or "main" not in names:
        raise ValueError(f"{path} lacks firmware symbols")
    forbidden = sorted(name for name in names if name.startswith("t6_"))
    if forbidden:
        raise ValueError(f"{path} links host controls {forbidden}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--nm", default="arm-none-eabi-nm")
    parser.add_argument("elf", type=Path, nargs="+")
    args = parser.parse_args()
    for elf in args.elf:
        check(elf, args.nm)
        print(f"fault isolation PASS {elf}")
