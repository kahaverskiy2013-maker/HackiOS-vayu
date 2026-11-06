#!/usr/bin/env python3
# tools/mdt-info.py -- what a Qualcomm .mdt header says, and whether its segments are beside it.
#
# The .mdt is the ELF header of a firmware image whose segments are the .bNN files next to it
# (Linux's qcom_mdt_load reads modem.b%02d for program header %d). PAS_INIT_IMAGE is given the
# whole .mdt; the segments are copied into the reserved region by p_paddr. This prints one line:
# the ELF class, the program headers' count and size, the smallest p_paddr and the end of the
# last segment (to see that the reserved region holds them), and whether each PT_LOAD segment's
# .bNN exists with the p_filesz it declares.
import struct, sys, os

path = sys.argv[1]
d = open(path, 'rb').read()
if d[:4] != b'\x7fELF':
    print('not ELF')
    sys.exit(1)
cls = d[4]
try:
    if cls == 1:
        (e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
         e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from('<HHIIIIIHHHHHH', d, 16)
        phfmt, base = '<IIIIIIII', 'ELF32'
    elif cls == 2:
        (e_type, e_machine, e_version, e_entry, e_phoff, e_shoff, e_flags,
         e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from('<HHIQQQIHHHHHH', d, 16)
        phfmt, base = '<IIQQQQQQ', 'ELF64'
    else:
        print('bad ELF class'); sys.exit(1)
    if e_phnum == 0 or e_phoff + e_phnum * e_phentsize > len(d):
        print('no program headers'); sys.exit(1)
    nload = 0; minpa = None; maxend = 0; missing = []; bad = []
    for i in range(e_phnum):
        f = struct.unpack_from(phfmt, d, e_phoff + i * e_phentsize)
        if cls == 1:
            p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align = f
        else:
            p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = f
        if p_type != 1 or p_filesz == 0:
            continue
        nload += 1
        minpa = p_paddr if minpa is None else min(minpa, p_paddr)
        maxend = max(maxend, p_paddr + p_memsz)
        seg = os.path.join(os.path.dirname(os.path.abspath(path)), 'modem.b%02d' % i)
        if not os.path.exists(seg):
            missing.append(i)
        elif os.path.getsize(seg) != p_filesz:
            bad.append(i)
    d0 = os.path.dirname(os.path.abspath(path))
    print('%s nph=%d phsz=%d hdr=%d segs=%d minpa=%#x maxend=%#x fits150M=%s segs_ok=%d/%d missing=%s bad=%s' % (
        base, e_phnum, e_phentsize, len(d), nload, minpa if minpa is not None else 0, maxend,
        'yes' if maxend <= 0x9600000 else 'NO', nload - len(missing) - len(bad), nload,
        missing if missing else '-', bad if bad else '-'))
except Exception as e:
    print('error: %s' % e)
