#!/usr/bin/env python3
"""Put every module Dungeon Siege runs at its fixed VA, in work/rebased/.

DungeonSiege.exe (Gas Powered Games / Microsoft, v1.11.1, GOG build 52932
"AMD RDNA fix", linked 2011-01-13 with MSVC 6 (linker 6.0), static CRT,
DirectDraw 7 + Direct3D 7, Miles, Bink) is the only lifted module, and it stays
at its linked base, 0x00400000 (it has no relocations anyway). The step is kept
(and named) as in the Commandos, Desperados and JA2 projects: it is where byte
patches go, and catalog.py and run_lift.py read MODULES from here. Its DLLs
(mss32.dll, binkw32.dll, GOG's ddraw.dll, Windows' own) are loaded natively by
the 32-bit host. The image written here is also what the installed host maps
at run time (build.ps1 copies it beside the game as DungeonSiege.recomp.img).

    py -3 tools/rebase.py            # game/ -> work/rebased/
"""
import hashlib
import os
import sys
import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# module -> base. Keep in step with src/runtime/host.c.
MODULES = {
    'DungeonSiege.exe': 0x00400000,   # linked base: unchanged
}
# The exe this project was made with: the GOG release of Dungeon Siege 1.11.1
# (game id 1185868626), setup_dungeon_siege_1.11.1_amd_rdna_fix_(52932).exe,
# DungeonSiege.exe linked 2011-01-13. Other versions need host.c checked.
KNOWN = {'DungeonSiege.exe': '41f14b145e030f2decd95e9f434ccd1de0729ba13d1c5628c4bd9536ee938a02'}
# Byte patches applied to the images, before lifting: (module, VA, the
# original bytes, the new ones). Each is checked against the original.
PATCHES = [
    # The main menu's Multiplayer button. This release answers it with a box
    # that says "Disabled", though all of multiplayer is still behind it (the
    # start option zonematch=true gets there). The button now puts the menu
    # away and opens the Multiplayer screen:
    #   mov ecx, esi            ; the front end
    #   call 0x004BD8C2         ; hide its menus
    #   mov ecx, [0x007A0610]   ; UIMultiplayer
    #   call 0x00490F4E         ; its own "show_multiplayer_main"
    #   nop (14 times), and on to the button's sound, as before
    ('DungeonSiege.exe', 0x004BB7CF,
     bytes.fromhex('8d45f0680874770050e82d1af7ff5959508bcee8c66d00008d4df0e8c774f4ff'),
     bytes.fromhex('8bcee8ec2000008b0d10067a00e86d57fdff') + b'\x90' * 14),
]


def rebase(raw, base):
    """The file's bytes with every HIGHLOW fixup applied for `base`."""
    pe = pefile.PE(data=raw)
    data = bytearray(pe.__data__)
    delta = (base - pe.OPTIONAL_HEADER.ImageBase) & 0xFFFFFFFF
    if delta:
        if not hasattr(pe, 'DIRECTORY_ENTRY_BASERELOC'):
            sys.exit('no relocations, cannot move to 0x%08X' % base)
        for blk in pe.DIRECTORY_ENTRY_BASERELOC:
            for e in blk.entries:
                if e.type == 3:                         # IMAGE_REL_BASED_HIGHLOW
                    off = pe.get_offset_from_rva(e.rva)
                    v = int.from_bytes(data[off:off + 4], 'little')
                    data[off:off + 4] = ((v + delta) & 0xFFFFFFFF).to_bytes(4, 'little')
                elif e.type != 0:
                    sys.exit('relocation type %d not handled' % e.type)
        off = pe.OPTIONAL_HEADER.get_file_offset() + 28  # ImageBase
        data[off:off + 4] = base.to_bytes(4, 'little')
    return bytes(data)


def find(game, name):
    for f in os.listdir(game):
        if f.lower() == name.lower():
            return os.path.join(game, f)
    sys.exit('%s not found in %s' % (name, game))


def main():
    game = os.environ.get('DS_GAME') or os.path.join(ROOT, 'game')
    out = os.path.join(ROOT, 'work', 'rebased')
    os.makedirs(out, exist_ok=True)
    for name, base in MODULES.items():
        src = find(game, name)
        # An installed recomp: the original exe is kept beside it (build.ps1).
        orig = os.path.join(game, os.path.splitext(name)[0] + '.original.exe')
        if os.path.exists(orig):
            src = orig
        raw = open(src, 'rb').read()
        digest = hashlib.sha256(raw).hexdigest()
        if KNOWN.get(name) and digest != KNOWN[name]:
            print('warning: %s is not the known retail exe (sha256 %s); addresses may differ' % (name, digest))
        img = bytearray(rebase(raw, base))
        pe = pefile.PE(data=bytes(img))
        for mod, va, old, new in PATCHES:
            if mod != name:
                continue
            off = pe.get_offset_from_rva(va - base)
            if img[off:off + len(old)] != old:
                sys.exit('%s 0x%08X: expected %s, found %s' % (mod, va, old.hex(), img[off:off + len(old)].hex()))
            img[off:off + len(new)] = new
        open(os.path.join(out, name), 'wb').write(img)
        size = pefile.PE(data=bytes(img)).OPTIONAL_HEADER.SizeOfImage
        print('%-14s 0x%08X-0x%08X' % (name, base, base + size))


if __name__ == '__main__':
    main()
