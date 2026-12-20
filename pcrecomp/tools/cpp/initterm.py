#!/usr/bin/env python3
"""Seeds from the MSVC CRT's initializer tables (_initterm / _initterm_e).

The CRT's start-up runs each static constructor and C initializer through a
table of function pointers, `push end; push start; call _initterm` (or
_initterm_e, or the static CRT's own copy). Nothing else refers to most of
those functions, so a disassembler that follows calls never finds them, and
the recompiled start-up calls an address that was never lifted: Commandos:
Behind Enemy Lines skipped three constructors, Beyond the Call of Duty four
(hand-written seeds), and Desperados stopped at its first _initterm_e entry.

This finds every such table by shape rather than by name, so the static CRT's
private _initterm counts too. A table is [start, end) inside a data section,
4-byte aligned, at most 4096 entries, every entry 0 or an address in the code,
and it is either
  - two pushed immediates (end, then start) followed by a call (the DLL CRT's
    _initterm/_initterm_e, the static CRT's _initterm), or
  - two registers loaded with them, `mov esi, start; mov edi, end`, followed by
    an indirect call: the loop MSVC 8's static CRT inlines for its C++
    constructors (Commandos' 47-entry table).
Each non-zero entry is a seed.

    py -3 initterm.py IMAGE [-o seeds.json] [--merge existing.json]
"""
import argparse
import json
import struct
import sys

import pefile
from capstone import CS_ARCH_X86, CS_MODE_32, Cs
from capstone.x86 import X86_OP_IMM

MAX_ENTRIES = 4096


def find_tables(path):
    pe = pefile.PE(path)
    base = pe.OPTIONAL_HEADER.ImageBase
    image = pe.get_memory_mapped_image()
    code, data = [], []
    for s in pe.sections:
        lo, hi = base + s.VirtualAddress, base + s.VirtualAddress + max(s.Misc_VirtualSize, s.SizeOfRawData)
        (code if s.Characteristics & 0x20000000 else data).append((lo, hi, s))
    in_code = lambda v: any(lo <= v < hi for lo, hi, _ in code)   # noqa: E731
    in_data = lambda v: any(lo <= v < hi for lo, hi, _ in data)   # noqa: E731

    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    tables = {}

    def table(a, b, call):
        start, end = min(a, b), max(a, b)
        n = (end - start) // 4
        if not (in_data(start) and in_data(end - 1) and start < end and (end - start) % 4 == 0 and n <= MAX_ENTRIES):
            return
        raw = image[start - base:end - base]
        ents = list(struct.unpack('<%dI' % n, raw)) if len(raw) == 4 * n else None
        if ents and all(e == 0 or in_code(e) for e in ents) and any(ents):
            tables[(start, end)] = (call, ents)

    for lo, hi, s in code:
        blob = image[lo - base:hi - base]
        pushes = []          # the last immediates pushed, newest last: (va, value)
        movs = []            # the last `mov reg, imm` into data, newest last: (va, value)
        off = 0
        while off < len(blob):
            got = False
            for i in md.disasm(blob[off:], lo + off):
                got = True
                if i.mnemonic == 'push' and i.operands and i.operands[0].type == X86_OP_IMM:
                    pushes = (pushes + [(i.address, i.operands[0].imm & 0xFFFFFFFF)])[-2:]
                    continue
                if (i.mnemonic == 'mov' and len(i.operands) == 2 and i.operands[1].type == X86_OP_IMM
                        and in_data(i.operands[1].imm & 0xFFFFFFFF)):
                    movs = (movs + [(i.address, i.operands[1].imm & 0xFFFFFFFF)])[-2:]
                if i.mnemonic == 'call' and len(pushes) == 2 and i.address - pushes[1][0] <= 16:
                    table(pushes[1][1], pushes[0][1], i.address)   # pushed end first, start last
                    pushes = []
                    continue
                if (i.mnemonic == 'call' and len(movs) == 2 and i.operands[0].type != X86_OP_IMM
                        and movs[1][0] - movs[0][0] <= 16 and i.address - movs[1][0] <= 48):
                    table(movs[0][1], movs[1][1], i.address)
                    movs = []
                    continue
                if i.mnemonic in ('ret', 'int3'):
                    pushes, movs = [], []
                elif i.mnemonic == 'jmp' or i.mnemonic.startswith('j'):
                    pushes = []
                elif i.mnemonic != 'mov' and i.mnemonic != 'lea':
                    # anything between the pushes and the call that is not a
                    # register set-up breaks the pattern
                    if pushes and i.address - pushes[-1][0] > 16:
                        pushes = []
            # capstone stops at bytes it cannot decode: step over one
            off = (i.address + i.size - lo) if got else off + 1
            if got and off < len(blob) and not any(True for _ in md.disasm(blob[off:off + 16], lo + off)):
                off += 1
    return tables


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('image')
    ap.add_argument('-o', '--out', help='write the seeds here (JSON, disasm32 --seed-functions format)')
    ap.add_argument('--merge', help='add to this seeds file (no duplicates)')
    a = ap.parse_args()
    tables = find_tables(a.image)
    seeds, seen = [], set()
    for (start, end), (call, ents) in sorted(tables.items()):
        print('  table 0x%08X-0x%08X (%d entries, %d set), called at 0x%08X'
              % (start, end, len(ents), sum(1 for e in ents if e), call))
        for e in ents:
            if e and e not in seen:
                seen.add(e)
                seeds.append({'address': e, 'address_hex': '0x%08X' % e,
                              'note': 'CRT initializer table 0x%08X (called at 0x%08X)' % (start, call)})
    print('%d initializer tables, %d functions' % (len(tables), len(seeds)))
    out = a.out or a.merge
    if out:
        cur = []
        if a.merge:
            try:
                cur = json.load(open(a.merge))
            except (OSError, ValueError):
                cur = []
        have = {e['address'] for e in cur}
        cur += [s for s in seeds if s['address'] not in have]
        json.dump(cur, open(out, 'w'), indent=1)


if __name__ == '__main__':
    sys.exit(main())
