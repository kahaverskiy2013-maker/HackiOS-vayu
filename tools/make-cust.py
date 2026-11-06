#!/usr/bin/env python3
"""
Build the image of the `cust` partition that carries what the loader keeps on the phone itself:

    header (1 MiB)  "HACIST01", a table of name/offset/size/crc32
    boot            the stock Android boot image from this phone (backup_boot.img)
    payload         run-payload.bin: the XNU kernel + root.apfs + the kernel's arguments

Flashing it replaces what Xiaomi put in `cust` (preinstalled wallpapers and apps); the Android
system, its data (userdata) and every other partition are left alone, and Android boots without it.

  python3 tools/make-cust.py --boot ~/vayu-build/backup/backup_boot.img \
      --payload run-payload.bin -o out/cust.img [--size 0x40000000]

Then:  fastboot flash cust out/cust.img
"""
import argparse, os, struct, sys, zlib

MAGIC = b'HACIST01'
VERSION = 1
DATA_OFFSET = 1 << 20
ENTRIES = 8
NAME = 24


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--boot', help='the stock Android boot image of this phone')
    ap.add_argument('--payload', default='run-payload.bin', help='the XNUP payload the loader runs')
    ap.add_argument('--size', default='0x40000000', help="the partition's size (vayu: 0x40000000)")
    ap.add_argument('-o', '--output', default='out/cust.img')
    args = ap.parse_args()

    size = int(args.size, 0)
    blobs = []
    if args.boot:
        blobs.append(('boot', open(args.boot, 'rb').read()))
    if args.payload and os.path.isfile(args.payload):
        data = open(args.payload, 'rb').read()
        if data[:4] != b'XNUP':
            print(f'{args.payload}: not an XNUP payload', file=sys.stderr)
            return 1
        blobs.append(('payload', data))
    if not blobs:
        print('nothing to store', file=sys.stderr)
        return 1

    entries = []
    offset = DATA_OFFSET
    for name, data in blobs:
        if offset + len(data) > size:
            print(f'{name}: does not fit in {size:#x}', file=sys.stderr)
            return 1
        entries.append((name, offset, len(data), zlib.crc32(data) & 0xffffffff))
        offset = (offset + len(data) + 0xFFFFF) & ~0xFFFFF       # 1 MiB apart

    header = MAGIC + struct.pack('<IIII', VERSION, len(entries), DATA_OFFSET, 0)
    for i in range(ENTRIES):
        if i < len(entries):
            name, off, length, crc = entries[i]
            raw = name.encode()[:NAME].ljust(NAME, b'\0')
            header += raw + struct.pack('<QQII', off, length, crc, 0)
        else:
            header += b'\0' * NAME + struct.pack('<QQII', 0, 0, 0, 0)
    assert len(header) <= DATA_OFFSET, len(header)

    out = bytearray(size)
    out[:len(header)] = header
    for (name, off, length, _crc), (_n, data) in zip(entries, blobs):
        out[off:off + length] = data

    os.makedirs(os.path.dirname(args.output) or '.', exist_ok=True)
    with open(args.output, 'wb') as f:
        f.write(out)
    print(f'{args.output}: {size} bytes')
    for name, off, length, crc in entries:
        print(f'  {name:<8} at {off:#010x}  {length} bytes  crc32 {crc:08x}')
    free = size - (entries[-1][1] + entries[-1][2])
    print(f'  free    {free} bytes')
    return 0


if __name__ == '__main__':
    sys.exit(main())
