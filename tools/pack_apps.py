import argparse
import re
import struct
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description="Package freestanding ELF programs for /bin at boot")
    parser.add_argument("output", type=Path)
    parser.add_argument("program", nargs="+", type=Path)
    args = parser.parse_args()

    entries = bytearray()
    for program in args.program:
        name = program.stem
        if not re.fullmatch(r"[A-Za-z0-9_-]{1,27}", name):
            parser.error(f"unsupported program name {name!r}")
        data = program.read_bytes()
        if not data.startswith(b"\x7fELF") or len(data) > 125 * 512:
            parser.error(f"invalid ELF or file too large: {program}")
        entries.extend(struct.pack("<28sI", name.encode("ascii"), len(data)))
        entries.extend(data)

    if args.output.exists() and args.output.read_bytes() == entries:
        return
    temporary = args.output.with_suffix(".tmp")
    temporary.write_bytes(entries)
    temporary.replace(args.output)


if __name__ == "__main__":
    main()
