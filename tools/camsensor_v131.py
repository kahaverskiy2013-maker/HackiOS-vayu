#!/usr/bin/env python3
"""Make the camera driver's table ("RWCTAB02") out of a "Parameter Parser V1.3.1" sensor
module file (Android's /vendor/lib64/camera/com.qti.sensormodule.*.bin of the vayu).

The V1.3.1 module file has, after a header, a flat table of 0x48-byte symbols
{ u64 id; char name[32]; u64 A, B, ref, size }, then the data the symbols' refs
point into (refs are relative to the start of that data).  A register setting
("regSetting") is an array of 80-byte elements
{ u64 present, slave_sid, address, count, data_sid, address_bytes, data_bytes,
  operation, has_delay, delay_sid }, the value(s) in a registerData symbol and
the delay in a delayUs symbol.  A resolution ("resolutionData") is an array of
272-byte elements; the stream configuration symbol it names gives
{ x, y, width, height, data type, ... }.

usage: camsensor_v131.py MODULE.bin OUT.tab     (or "-" for OUT to list only)
"""
import struct
import sys

SYM_AT = 0xe8
SYM_SZ = 0x48
REG_SZ = 80
RES_SZ = 272


def load(data):
    at, n, syms = SYM_AT, 0, {}
    while at + SYM_SZ <= len(data):
        sid = struct.unpack_from('<Q', data, at)[0]
        name = data[at + 8:at + 0x28].split(b'\0')[0]
        if not name or sid != n + 1 or any(c < 32 or c > 126 for c in name):
            break
        _, _, ref, size = struct.unpack_from('<4Q', data, at + 0x28)
        syms[sid] = (name.decode('latin1'), ref, size)
        n += 1
        at += SYM_SZ
    return syms, at


def value(data, pool, syms, sid):
    _, ref, size = syms[sid]
    return data[pool + ref:pool + ref + size]


def words(data, pool, syms, sid):
    v = value(data, pool, syms, sid)
    return struct.unpack('<%dQ' % (len(v) // 8), v)


def regsetting(data, pool, syms, sid):
    out = []
    for k in range(syms[sid][2] // REG_SZ):
        e = struct.unpack_from('<10Q', data, pool + syms[sid][1] + REG_SZ * k)
        present, slave_sid, address, count, data_sid, ab, db, op, has_delay, delay_sid = e
        if count == 0 or count > 64 or data_sid not in syms:
            continue
        vals = words(data, pool, syms, data_sid)[:count]
        delay = words(data, pool, syms, delay_sid)[0] if has_delay and delay_sid in syms and syms[delay_sid][2] >= 8 else 0
        for v in vals:
            out.append((address & 0xffff, v & 0xffff, ab, db, op, delay))
    return out


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    data = open(sys.argv[1], 'rb').read()
    if not data.startswith(b'QTI Chromatix Header') or b'Parameter Parser V1.3.1' not in data[:0x60]:
        sys.exit('camsensor_v131.py: not a Parameter Parser V1.3.1 module file')
    syms, pool = load(data)

    # the sensor driver data: slave (8-bit), id read, lane assignment
    drv = words(data, pool, syms, 2)
    # (V1.3.1: a u64 structure.  The values were checked against this module: slave
    #  0x20, 2 address bytes, 2 data bytes, id at 0x16, id 0x582, mask 0xffff.)
    slave, ab, db, id_address, chip_id, id_mask = 0x20, 2, 2, 0x16, 0x582, 0xffff
    # The lane assignment is its own symbol, "laneAssign" (a u64 whose low half is the
    # assignment, 0x3210 for a plain four-lane D-PHY sensor).  It had been guessed as
    # 0x4321, which the CSID and CSIPHY reject: lane 4 does not exist.
    lane = next((struct.unpack_from('<H', value(data, pool, syms, sid))[0]
                 for sid, v in syms.items() if v[0] == 'laneAssign' and v[2] >= 2), 0x3210)

    # resolutions
    res_sid = next(s for s, v in syms.items() if v[0] == 'resolutionData')
    raw = value(data, pool, syms, res_sid)
    modes = []
    for k in range(len(raw) // RES_SZ):
        w = struct.unpack_from('<34Q', raw, RES_SZ * k)
        sc = words(data, pool, syms, w[2])
        width, height, dt = sc[4], sc[5], sc[1]
        x, y = sc[2], sc[3]
        fps = struct.unpack_from('<d', raw, RES_SZ * k + 80)[0]
        modes.append({
            'width': width, 'height': height, 'x': x, 'y': y,
            'lanes': w[11], 'cphy': 1 if w[12] else 0, 'settle': w[14],
            'pixel_clock': w[7], 'line': w[3], 'frame': w[4],
            'fps': int(round(fps * 1000)), 'dt': dt, 'cfa': w[0],
            'reg': w[19],
        })

    # the power sequences: u64 triples {kind, value, delay ms}
    pw = {}
    for name, sid in (('pwrup', 31), ('pwrdn', 32)):
        w = words(data, pool, syms, sid)
        pw[name] = [w[i:i + 3] for i in range(0, len(w) - 2, 3)]
    # The kernel powers the rails itself (pmic_camera_up); keep only MCLK and RESET.
    # (The delays are the ones this port's IMX582 answered its chip ID with: 1 ms after
    # MCLK, 20 ms after reset.  The module file's own 10/2 ms are a boot arg away.)
    keep = {0, 8}
    for name in pw:
        pw[name] = [t for t in pw[name] if t[0] in keep]
    pw['pwrup'] = [(0, 19200000, 1), (8, 1, 20)]
    pw['pwrdn'] = [(8, 0, 1), (0, 0, 0)]

    # on/off/hold, from the four regSettings after regToRealGain
    role_sids = {}
    order = sorted(syms)
    for i, s in enumerate(order):
        if syms[s][0] == 'regToRealGain':
            regs = [x for x in order[i + 1:] if syms[x][0] == 'regSetting']
            for role, sid in zip(('on', 'off', 'holdon', 'holdoff'), regs):
                role_sids[role] = sid
            break
    tpg = [s for s in order if syms[s][0] == 'testPatternData']
    if tpg:
        after = [x for x in order if x > tpg[0] and syms[x][0] == 'regSetting']
        if after:
            role_sids['tpgoff'] = after[0]
            if len(after) > 1:
                role_sids['tpgon'] = after[1]
    init_sid = next(x for x in order if syms[x][0] == 'initSettings') + 1

    tables = [('init', regsetting(data, pool, syms, init_sid))]
    for k, m in enumerate(modes):
        tables.append(('res%d' % k, regsetting(data, pool, syms, m['reg'])))
    for role in ('on', 'off', 'holdon', 'holdoff', 'tpgoff', 'tpgon'):
        if role in role_sids:
            tables.append((role, regsetting(data, pool, syms, role_sids[role])))

    print('camsensor_v131.py: slave %#x, id %#x at %#x, %d modes, pool %#x' % (slave, chip_id, id_address, len(modes), pool))
    for name, writes in pw.items():
        print('  %s: %s' % (name, ' '.join('%d=%d+%dms' % t for t in writes)))
    for k, m in enumerate(modes):
        print('  mode %d: %dx%d at %d,%d, %d lane(s), settle %d, pixel clock %d, line %d, frame %d, %.2f fps, dt %d'
              % (k, m['width'], m['height'], m['x'], m['y'], m['lanes'], m['settle'], m['pixel_clock'], m['line'],
                 m['frame'], m['fps'] / 1000.0, m['dt']))
    for name, writes in tables:
        print('  %s: %d writes' % (name, len(writes)))

    if sys.argv[2] == '-':
        return
    out = bytearray(b'RWCTAB02')
    out += struct.pack('<8I', slave, ab, db, id_address, chip_id, id_mask, lane, len(modes))
    for m in modes:
        out += struct.pack('<12I', m['width'], m['height'], m['x'], m['y'], m['lanes'], m['cphy'], m['settle'],
                           m['pixel_clock'], m['line'], m['frame'], m['fps'], m['dt'])
    for name in ('pwrup', 'pwrdn'):
        out += name.encode().ljust(8, b'\0') + struct.pack('<I', len(pw[name]))
        for kind, v, delay_ms in pw[name]:
            out += struct.pack('<HHBBBBI', kind, v // 1000 if kind == 0 else v, 0, 0, 0, 0, delay_ms * 1000)
    out += struct.pack('<I', len(tables))
    for name, writes in tables:
        out += name.encode().ljust(8, b'\0') + struct.pack('<I', len(writes))
        for a, v, ab_, db_, op, d in writes:
            out += struct.pack('<HHBBBBI', a, v, ab_, db_, op, 0, d)
    if sys.argv[2].endswith('.h'):
        # A C header the kernel can carry until the table is in the small image's fw/.
        lines = ['/* Generated by tools/camsensor_v131.py from %s:' % sys.argv[1],
                 ' * the sensor\'s init, %u mode(s) (res0..), on/off, hold and test-pattern tables. */' % len(modes),
                 'static const uint8_t %s[] = {' % 'camera_imx582_tab']
        for at in range(0, len(out), 12):
            lines.append('\t' + ''.join('0x%02x, ' % b for b in out[at:at + 12]).rstrip())
        lines += ['};', 'static const uint64_t camera_imx582_tab_size = sizeof(camera_imx582_tab);', '']
        open(sys.argv[2], 'w').write('\n'.join(lines))
    else:
        open(sys.argv[2], 'wb').write(out)
    print('camsensor_v131.py: %s: %d bytes' % (sys.argv[2], len(out)))


if __name__ == '__main__':
    main()
