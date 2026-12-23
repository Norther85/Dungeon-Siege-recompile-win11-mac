#!/usr/bin/env python3
"""Check src/mac/undname.c against LLVM's MSVC demangler, over the exe's exports.

FuBi (the Skrit binder) parses the undecorated name of each of the exe's
3,239 exports. On Windows DBGHELP undecorates them; on the Mac,
src/mac/undname.c does. LLVM has its own MSVC demangler, reached here through
llvm-nm (Xcode's command line tools) on a small COFF object that names every
export: its text is spaced differently from MSVC's ("char const *" alike,
but ", " between arguments, ">>", ") const"), so both are compared with the
spaces that only spacing decides taken out. A difference is a parse that
went wrong (a back-reference, a qualifier), not a matter of style.

    python3 tools/undname_check.py [game/DungeonSiege.exe]
"""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def exports(exe):
    pe = pefile.PE(exe, fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY['IMAGE_DIRECTORY_ENTRY_EXPORT']])
    return [e.name.decode() for e in pe.DIRECTORY_ENTRY_EXPORT.symbols if e.name]


def coff_object(names):
    """An i386 COFF object whose symbol table is every name, undefined."""
    strtab = bytearray(b'\0\0\0\0')
    syms = bytearray()
    for n in names:
        b = n.encode()
        if len(b) <= 8:
            field = b.ljust(8, b'\0')
        else:
            field = struct.pack('<II', 0, len(strtab))
            strtab += b + b'\0'
        syms += field + struct.pack('<IhHBB', 0, 0, 0x20, 2, 0)
    struct.pack_into('<I', strtab, 0, len(strtab))
    hdr = struct.pack('<HHIIIHH', 0x14C, 0, 0, 20, len(names), 0, 0)
    return bytes(hdr + syms + strtab)


def llvm_nm():
    for c in ('/Library/Developer/CommandLineTools/usr/bin/llvm-nm', shutil.which('llvm-nm')):
        if c and os.path.exists(c):
            return c
    sys.exit('llvm-nm not found (install the Xcode command line tools)')


def norm(s):
    s = re.sub(r'\s+', ' ', s.strip())
    # a pointer result's own const, which undname.c leaves out as DBGHELP's
    # text does (FuBi binds nema::Aspect::GetGoid only without it)
    s = re.sub(r'\*\s*const (?=__(cdecl|stdcall|thiscall|fastcall)\b)', '* ', s)
    # keep a space only between two word characters ("unsigned long", "class X")
    return re.sub(r'(?<=[^\w]) | (?=[^\w])', '', s)


def main():
    exe = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, 'game', 'DungeonSiege.exe')
    names = exports(exe)
    tmp = tempfile.mkdtemp()
    obj = os.path.join(tmp, 'exports.obj')
    with open(obj, 'wb') as f:
        f.write(coff_object(names))
    out = subprocess.run([llvm_nm(), '--demangle', '--no-sort', obj], capture_output=True, text=True).stdout
    theirs = []
    for line in out.splitlines():
        m = re.match(r'\s*U (.*)$', line)
        if m:
            theirs.append(m.group(1))
    if len(theirs) != len(names):
        sys.exit('llvm-nm listed %d names, expected %d' % (len(theirs), len(names)))
    tool = os.path.join(tmp, 'undname')
    subprocess.run(['cc', '-O1', '-DUNDNAME_MAIN', '-o', tool, os.path.join(ROOT, 'src', 'mac', 'undname.c')], check=True)
    ours = subprocess.run([tool], input='\n'.join(names) + '\n', capture_output=True, text=True).stdout.splitlines()
    bad = skipped = 0
    for n, t, o in zip(names, theirs, ours):
        if o == '!':
            skipped += 1
            if not n.startswith(('??_C@', '??_B')):
                print('NOT UNDECORATED  %s\n   llvm: %s' % (n, t))
                bad += 1
            continue
        if norm(o) != norm(t):
            bad += 1
            if bad <= 40:
                print('DIFF  %s\n   ours: %s\n   llvm: %s' % (n, o, t))
    print('%d names, %d differ, %d not undecorated (strings and guards are left to FuBi)' % (len(names), bad, skipped))
    shutil.rmtree(tmp)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
