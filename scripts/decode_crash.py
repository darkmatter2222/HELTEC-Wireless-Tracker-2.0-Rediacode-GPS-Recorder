"""Decode ESP32-S3 program counters only with the matching private ELF."""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess


def decode(elf, expected, trace, tool=None):
    digest = hashlib.sha256(elf.read_bytes()).hexdigest()
    if not re.fullmatch(r"[0-9a-f]{16,64}", expected) or not digest.startswith(expected):
        raise ValueError("Wrong firmware symbols. Compare DIAG elf= with built_elf_sha256.")
    # Backtrace pairs are PC:SP. Passing stack pointers to addr2line is misleading.
    pcs = re.findall(r"\b0x[0-9a-fA-F]{8}\b(?=:0x[0-9a-fA-F]{8}\b)", trace)
    if not pcs:
        raise ValueError("Expected an ESP32 Backtrace line with 0xPC:0xSP pairs")
    exe = "xtensa-esp32s3-elf-addr2line" + (".exe" if os.name == "nt" else "")
    core = Path(os.getenv("PLATFORMIO_CORE_DIR", str(Path.home()/".platformio")))
    tool = tool or shutil.which(exe) or core/"packages"/"toolchain-xtensa-esp32s3"/"bin"/exe
    return subprocess.check_output([str(tool), "-aipfC", "-e", str(elf), *pcs], text=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("expected", help="elf= value captured from this board before the crash")
    parser.add_argument("backtrace", help="quoted Backtrace line from serial")
    parser.add_argument("--tool", help="path to xtensa-esp32s3-elf-addr2line")
    args = parser.parse_args()
    try:
        print(decode(args.elf, args.expected, args.backtrace, args.tool))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
