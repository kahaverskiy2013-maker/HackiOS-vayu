#!/usr/bin/env python3
import sys

# Decodes raw Novatek NT36672 / NT36675 events
def decode_raw(b):
    print("Raw bytes:", " ".join(f"{x:02x}" for x in b))
    # Point stride 6
    for i in range(10):
        pos = i * 6
        if pos + 6 > len(b):
            break
        p = b[pos:pos+6]
        id = p[0] >> 3
        status = p[0] & 7
        x = (p[1] << 4) | (p[3] >> 4)
        y = (p[2] << 4) | (p[3] & 0x0f)
        w = p[4]
        pressure = p[5]
        if id != 0 and id <= 10:
            print(f"  Finger {id}: status={status} ({'DOWN' if status==1 else 'MOVE' if status==2 else 'UP' if status==3 else 'OTHER'}), X={x}, Y={y}, W={w}, P={pressure}")

if __name__ == "__main__":
    test = bytes.fromhex("d0 d9 35 70 cb aa")
    decode_raw(test)
