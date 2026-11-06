#!/usr/bin/env python3
"""Set the install name of a thin 64-bit Mach-O dylib.

The Mesa build only needs `install_name_tool -id NAME FILE`. Keep the update
inside the existing LC_ID_DYLIB command; fail if its reserved string area is
too small instead of shifting load commands or silently corrupting the file.
"""

import os
import struct
import sys


def main() -> int:
    if len(sys.argv) != 4 or sys.argv[1] != "-id":
        print(f"usage: {sys.argv[0]} -id INSTALL_NAME MACH_O", file=sys.stderr)
        return 2

    install_name = os.fsencode(sys.argv[2]) + b"\0"
    path = sys.argv[3]
    with open(path, "r+b") as image:
        header = image.read(32)
        if len(header) != 32 or header[:4] != b"\xcf\xfa\xed\xfe":
            print(f"{path}: expected a thin little-endian Mach-O 64-bit image", file=sys.stderr)
            return 1

        _, _, _, _, command_count, command_bytes, _, _ = struct.unpack("<IiiIIIII", header)
        command_start = 32
        command_end = command_start + command_bytes
        for _ in range(command_count):
            image.seek(command_start)
            raw = image.read(8)
            if len(raw) != 8:
                break
            command, size = struct.unpack("<II", raw)
            if size < 8 or command_start + size > command_end:
                break
            if command == 0x0D:  # LC_ID_DYLIB
                image.seek(command_start + 8)
                name_offset = struct.unpack("<I", image.read(4))[0]
                capacity = size - name_offset
                if name_offset < 24 or len(install_name) > capacity:
                    print(f"{path}: LC_ID_DYLIB has {capacity} bytes; need {len(install_name)}", file=sys.stderr)
                    return 1
                image.seek(command_start + name_offset)
                image.write(install_name + bytes(capacity - len(install_name)))
                return 0
            command_start += size

    print(f"{path}: LC_ID_DYLIB not found or load commands are malformed", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
