#!/usr/bin/env python3
"""SH-2 disassembler for the decoded A4000 image (flash 0x40000 upward), literal pools resolved.

  dis_sh2.py <image.bin> <hexaddr> <hexlen>          disassemble
  as a module: from dis_sh2 import Img;  img=Img(path); img.dis(addr, length) -> list of (addr, text)
"""
import re
import struct
import sys

from capstone import Cs, CS_ARCH_SH, CS_MODE_SH2, CS_MODE_BIG_ENDIAN

BASE = 0x40000


class Img:
    def __init__(self, path, base=BASE):
        self.d = open(path, 'rb').read()
        self.base = base
        self.md = Cs(CS_ARCH_SH, CS_MODE_SH2 | CS_MODE_BIG_ENDIAN)
        self.md.detail = False

    def has(self, a, n=1):
        return self.base <= a and a + n <= self.base + len(self.d)

    def u8(self, a):
        return self.d[a - self.base]

    def u16(self, a):
        return struct.unpack_from('>H', self.d, a - self.base)[0]

    def u32(self, a):
        return struct.unpack_from('>I', self.d, a - self.base)[0]

    def lit(self, insn_addr, disp, size):
        """value loaded by mov.w/mov.l @(disp,pc)"""
        if size == 4:
            a = ((insn_addr + 4) & ~3) + disp
            return a, self.u32(a)
        a = insn_addr + 4 + disp
        v = self.u16(a)
        return a, v - 0x10000 if v & 0x8000 else v

    def dis(self, addr, length):
        out = []
        code = self.d[addr - self.base: addr - self.base + length]
        for i in self.md.disasm(code, addr):
            t = f"{i.mnemonic} {i.op_str}".strip()
            m = re.match(r'mov\.([lw]) 0x([0-9a-fA-F]+),\s*(r\d+)$', t)
            if m:
                la = int(m.group(2), 16)
                try:
                    if m.group(1) == 'l':
                        t += f"    ; [{la:X}] = {self.u32(la):08X}"
                    else:
                        v = self.u16(la)
                        t += f"    ; [{la:X}] = {v:04X}"
                except Exception:
                    pass
            out.append((i.address, t))
        return out


if __name__ == '__main__':
    img = Img(sys.argv[1])
    a, n = int(sys.argv[2], 16), int(sys.argv[3], 16)
    for ad, t in img.dis(a, n):
        print(f"{ad:08X}  {t}")
