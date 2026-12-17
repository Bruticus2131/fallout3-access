"""
Build the merchants table for Fallout 3 Access: the characters who trade,
from Fallout3.esm and the DLCs, with what they deal in.

The scanner's "merchants" category lists the nearest of them, even ones in a
shop on the other side of a door or in a town down the road, and says what
each one trades: weapons, armour, food, chems, repair...

A MERCHANT is a placed character (ACHR, or ACRE for a creature - Shakes, Mr
Buckingham) with a merchant container (XMRC): that is the chest the game's
barter takes its goods from, and only those characters can trade. What they
deal in is their base's AI data (NPC_/CREA AIDT, u32 at +8, "Buys/Sells and
Services"): 0x1 weapons, 0x2 armor, 0x4 alcohol, 0x8 books, 0x10 food,
0x20 chems, 0x40 stimpaks, 0x80 lights, 0x400 misc, 0x2000 potions,
0x4000 training, 0x10000 recharge, 0x20000 repair. Fallout3.esm: 46
merchants (all persistent references, so the running game keeps them in
memory wherever they are); The Pitt 2, Point Lookout 3.

References a later plugin deleted are left out; ones that start the game
switched off are kept - the mod asks the running game whether they are there.

Ids are written like the door table's (tools/generate_world_doors.py): the top
byte is the plugin's index in the file's module table (0 = Fallout3.esm); the
mod puts in the real load-order byte and leaves out unloaded DLCs.

Output (little-endian), default data/roadnet/merchants.dat:
    char[4] 'F3AM', u32 version (1), u32 nModules, u32 nEntries
    nModules x char name[64]
    nEntries x { u32 ref, u32 base, u32 space, f32 x, f32 y, f32 z, u32 services }

Usage:
    python generate_merchants.py [--data DIR] [--output PATH] [--verbose]
"""

import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from generate_world_doors import subrecords, body_of, masters_of, text   # noqa: E402

DEFAULT_DATA = r"D:\SteamLibrary\steamapps\common\Fallout 3 goty\Data"
DEFAULT_PLUGINS = ['Fallout3.esm', 'Anchorage.esm', 'ThePitt.esm', 'BrokenSteel.esm',
                   'PointLookout.esm', 'Zeta.esm']
MAGIC = b'F3AM'
VERSION = 1
FLAG_DELETED = 0x20


def read(path, module, modules, services, names, placed):
    data = open(path, 'rb').read()
    masters = masters_of(data)
    own = len(masters)
    lower = [m.lower() for m in modules]

    def canon(fid):
        h = fid >> 24
        if h >= own:
            m = module
        else:
            name = masters[h].lower()
            if name not in lower:
                return None
            m = lower.index(name)
        return (m << 24) | (fid & 0xFFFFFF)

    def walk(off, end, world, cell, interior):
        while off < end:
            typ = data[off:off + 4]
            size = struct.unpack_from('<I', data, off + 4)[0]
            if typ == b'GRUP':
                label = struct.unpack_from('<I', data, off + 8)[0]
                gtype = struct.unpack_from('<I', data, off + 12)[0]
                w, c, inter = world, cell, interior
                if gtype == 1:                 # world children
                    w, inter = canon(label), False
                elif gtype in (2, 3):          # interior cell block / sub-block
                    w, inter = 0, True
                elif gtype in (6, 8, 9, 10):   # cell children
                    c = canon(label)
                walk(off + 24, off + size, w, c, inter)
                off += size
                continue
            flags, raw = struct.unpack_from('<II', data, off + 8)
            fid = canon(raw)
            if fid is not None and typ in (b'NPC_', b'CREA', b'ACHR', b'ACRE'):
                if typ in (b'ACHR', b'ACRE') and flags & FLAG_DELETED:
                    placed.pop(fid, None)      # a later plugin took it out
                else:
                    body = body_of(data, off, size, flags)
                    if body is not None:
                        d = {}
                        for st, sd in subrecords(body):
                            d.setdefault(st, sd)
                        if typ in (b'NPC_', b'CREA'):
                            a = d.get(b'AIDT', b'')
                            if len(a) >= 12:
                                services[fid] = struct.unpack_from('<I', a, 8)[0]
                            names[fid] = text(d.get(b'FULL', b'') or d.get(b'EDID', b''))
                        elif b'XMRC' in d and b'NAME' in d and b'DATA' in d and len(d[b'DATA']) >= 12:
                            base = canon(struct.unpack_from('<I', d[b'NAME'])[0])
                            space = cell if interior else world
                            if base and space:
                                x, y, z = struct.unpack_from('<3f', d[b'DATA'])
                                placed[fid] = (base, space, x, y, z)
                        elif typ in (b'ACHR', b'ACRE'):
                            placed.pop(fid, None)  # a later plugin's version trades no more
            off += 24 + size

    hdr = struct.unpack_from('<I', data, 4)[0]
    walk(24 + hdr, len(data), 0, 0, False)


SERVICE_NAMES = [(0x1, 'weapons'), (0x2, 'armor'), (0x4, 'alcohol'), (0x8, 'books'),
                 (0x10, 'food'), (0x20, 'chems'), (0x40, 'stimpaks'), (0x400, 'misc'),
                 (0x4000, 'training'), (0x10000, 'recharge'), (0x20000, 'repair')]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[1])
    ap.add_argument('--data', default=DEFAULT_DATA)
    ap.add_argument('--output', default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), '..', 'data', 'roadnet', 'merchants.dat'))
    ap.add_argument('--verbose', action='store_true')
    args = ap.parse_args()
    if args.verbose:
        sys.stdout.reconfigure(encoding='utf-8')
    modules = [p for p in DEFAULT_PLUGINS if os.path.exists(os.path.join(args.data, p))]
    if not modules or modules[0].lower() != 'fallout3.esm':
        raise SystemExit('Fallout3.esm must be there, first')
    services, names, placed = {}, {}, {}
    for i, m in enumerate(modules):
        read(os.path.join(args.data, m), i, modules, services, names, placed)
        print('%-18s read' % m)

    rows = []
    for ref, (base, space, x, y, z) in sorted(placed.items()):
        sv = services.get(base, 0)
        rows.append((ref, base, space, x, y, z, sv))
        if args.verbose:
            what = ', '.join(n for bit, n in SERVICE_NAMES if sv & bit) or '-'
            print('  %08X %-28s in %08X: %s' % (ref, names.get(base, '?')[:28], space, what))

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, 'wb') as f:
        f.write(MAGIC + struct.pack('<III', VERSION, len(modules), len(rows)))
        for m in modules:
            f.write(m.encode('ascii')[:63].ljust(64, b'\0'))
        for row in rows:
            f.write(struct.pack('<III3fI', *row))
    print('%d merchants -> %s (%d bytes)' % (len(rows), args.output, os.path.getsize(args.output)))


if __name__ == '__main__':
    main()
