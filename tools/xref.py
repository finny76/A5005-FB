#!/usr/bin/env python3
"""Literal-pool cross references in the A4000 image.

  xref.py <image.bin> <hexvalue> [<hexvalue_hi>]     code that loads that literal (or a literal in the range)
  xref.py <image.bin> --regs <lo> <hi>               every literal in the range with the loading sites, grouped by value

A load is a mov.l @(disp,PC),Rn (0xDnDD) or mov.w @(disp,PC),Rn (0x9nDD) whose literal address lies in the image.
Data inside the image also decodes as such opcodes now and then, so a site is a candidate until it is read.
"""
import struct
import sys
from collections import defaultdict

BASE = 0x40000


def loads(d):
    n = len(d) // 2
    ops = struct.unpack('>%dH' % n, d[:n * 2])
    for i, op in enumerate(ops):
        pc = BASE + 2 * i
        hi = op >> 12
        if hi == 0xD:                       # mov.l @(disp,pc),Rn
            la = ((pc + 4) & ~3) + (op & 0xFF) * 4
            sz = 4
        elif hi == 0x9:                     # mov.w @(disp,pc),Rn
            la = pc + 4 + (op & 0xFF) * 2
            sz = 2
        else:
            continue
        o = la - BASE
        if 0 <= o and o + sz <= len(d):
            v = int.from_bytes(d[o:o + sz], 'big')
            if sz == 2 and v & 0x8000:
                v |= 0xFFFF0000             # mov.w sign-extends
            yield pc, (op >> 8) & 0xF, la, v


if __name__ == '__main__':
    d = open(sys.argv[1], 'rb').read()
    if sys.argv[2] == '--regs':
        lo, hi = int(sys.argv[3], 16), int(sys.argv[4], 16)
        by = defaultdict(list)
        for pc, rn, la, v in loads(d):
            if lo <= v <= hi:
                by[v].append(pc)
        for v in sorted(by):
            print(f"{v:08X}  {len(by[v]):3d}  " + ' '.join(f"{p:X}" for p in by[v][:14]) + (' ...' if len(by[v]) > 14 else ''))
    else:
        lo = int(sys.argv[2], 16)
        hi = int(sys.argv[3], 16) if len(sys.argv) > 3 else lo
        for pc, rn, la, v in loads(d):
            if lo <= v <= hi:
                print(f"{pc:08X}  r{rn}  [{la:X}] = {v:08X}")
