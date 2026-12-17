"""
Build the quest-giver table for Fallout 3 Access: who, in Fallout3.esm and the
DLCs, starts a quest by talking to the player.

The scanner's "quest givers" category lists the nearest of them whose quest
the player has not got yet, with the quest's name.

A QUEST GIVER is the speaker of a dialogue line (INFO) whose result script
puts a quest's FIRST objective on the journal:

  * what a script puts on the journal: SetObjectiveDisplayed Q n 1 in the
    line's own scripts, or in the stage scripts of the stages it sets
    (SetStage Q n, followed three levels down - the line that ends one
    quest's stage and so starts the next: Three Dog's "Scientific Pursuits");
  * a quest's first objective: the lowest objective any script that can run
    shows (a stage nothing sets never runs: "Ask Moira Brown about her book"
    is never shown, so Moira's own lines start the Wasteland Survival Guide);
  * the line's conditions must hold for a quest not begun - stage 0, no stage
    done, its variables 0 - so the lines in the middle of a quest drop out,
    and so do the Replicated Man's rumours, which need a clue found first;
  * the speaker: the line's GetIsID condition (on the subject); its placed
    characters (ACHR/ACRE). Holotape voices, never placed, drop out.

Each row also keeps the quest the line belongs to: a quest's dialogue is
spoken only while that quest runs, which is what keeps the next main quest's
giver off the list until the one before it got that far.

Ids are written like the door table's (tools/generate_world_doors.py): the top
byte is the plugin's index in the file's module table (0 = Fallout3.esm); the
mod puts in the real load-order byte and leaves out unloaded DLCs.

Output (little-endian), default data/roadnet/givers.dat:
    char[4] 'F3AG', u32 version (1), u32 nModules, u32 nEntries
    nModules x char name[64]
    nEntries x { u32 ref, u32 base, u32 quest, u32 dialogueQuest, u32 space,
                 f32 x, f32 y, f32 z, u32 refFlags }
    refFlags: the reference's record flags (0x400 persistent, 0x800 starts
    disabled)

Usage:
    python generate_quest_givers.py [--data DIR] [--output PATH] [--verbose]
"""

import argparse
import os
import re
import struct
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from generate_world_doors import subrecords, body_of, masters_of, text   # noqa: E402

DEFAULT_DATA = r"D:\SteamLibrary\steamapps\common\Fallout 3 goty\Data"
DEFAULT_PLUGINS = ['Fallout3.esm', 'Anchorage.esm', 'ThePitt.esm', 'BrokenSteel.esm',
                   'PointLookout.esm', 'Zeta.esm']
MAGIC = b'F3AG'
VERSION = 1
FLAG_DELETED = 0x20
F_GETISID, F_GETSTAGE, F_GETSTAGEDONE, F_GETQUESTVARIABLE = 72, 58, 59, 79
VERB = re.compile(r'(?i)\b(setstage|startquest|setobjectivedisplayed)\s+(\w+)'
                  r'(?:\s+(-?\d+))?(?:\s+(-?\d+))?')
COMPARE = [lambda a, b: a == b, lambda a, b: a != b, lambda a, b: a > b,
           lambda a, b: a >= b, lambda a, b: a < b, lambda a, b: a <= b]


class Game:
    def __init__(self):
        self.quests = {}          # fid -> {edid, name, stages{n: src}, objs{n: text}}
        self.infos = {}           # fid -> {quest, conds, scripts}
        self.actors = {}          # base fid -> name
        self.placed = {}          # ref fid -> (base, space, x, y, z, flags)
        self.scripts = []         # every script that can run on its own


def read(path, module, modules, g):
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
                label, gtype = struct.unpack_from('<II', data, off + 8)
                w, c, inter = world, cell, interior
                if gtype == 1:
                    w, inter = canon(label), False
                elif gtype in (2, 3):
                    w, inter = 0, True
                elif gtype in (6, 8, 9, 10):
                    c = canon(label)
                walk(off + 24, off + size, w, c, inter)
                off += size
                continue
            flags, raw = struct.unpack_from('<II', data, off + 8)
            fid = canon(raw)
            start = off
            off += 24 + size
            if fid is None:
                continue
            if flags & FLAG_DELETED:
                g.placed.pop(fid, None)
                continue
            body = body_of(data, start, size, flags)
            if body is None:
                continue
            if typ not in (b'QUST', b'INFO', b'NPC_', b'CREA', b'ACHR', b'ACRE'):
                if b'SCTX' in body:
                    g.scripts.extend(text(sd) for st, sd in subrecords(body) if st == b'SCTX')
                continue
            subs = subrecords(body)
            first = {}
            for st, sd in subs:
                first.setdefault(st, sd)
            if typ == b'QUST':
                q = dict(edid=text(first.get(b'EDID', b'')), name=text(first.get(b'FULL', b'')),
                         stages=defaultdict(str), objs={})
                stage = obj = None
                for st, sd in subs:
                    if st == b'INDX':
                        stage, obj = struct.unpack_from('<h', sd)[0], None
                    elif st == b'SCTX' and stage is not None:
                        q['stages'][stage] += text(sd) + '\n'
                    elif st == b'QOBJ':
                        obj, stage = struct.unpack_from('<i', sd)[0], None
                    elif st == b'NNAM' and obj is not None:
                        q['objs'][obj] = text(sd)
                g.quests[fid] = q
            elif typ == b'INFO':
                conds, scripts = [], []
                for st, sd in subs:
                    if st == b'CTDA' and len(sd) >= 24:
                        ty, val = sd[0], struct.unpack_from('<f', sd, 4)[0]
                        fn, p1, p2, run_on = struct.unpack_from('<IIII', sd, 8)
                        if fn in (F_GETISID, F_GETSTAGE, F_GETSTAGEDONE, F_GETQUESTVARIABLE):
                            p1 = canon(p1) or 0
                        conds.append((ty, val, fn, p1, p2, run_on))
                    elif st == b'SCTX':
                        scripts.append(text(sd))
                qsti = first.get(b'QSTI')
                g.infos[fid] = dict(quest=canon(struct.unpack_from('<I', qsti)[0]) if qsti else 0,
                                    conds=conds, scripts=scripts)
                g.scripts.extend(scripts)
            elif typ in (b'NPC_', b'CREA'):
                g.actors[fid] = text(first.get(b'FULL', b'') or first.get(b'EDID', b''))
            elif b'NAME' in first and b'DATA' in first and len(first[b'DATA']) >= 12:
                base = canon(struct.unpack_from('<I', first[b'NAME'])[0])
                space = cell if interior else world
                if base and space:
                    x, y, z = struct.unpack_from('<3f', first[b'DATA'])
                    g.placed[fid] = (base, space, x, y, z, flags)
            else:
                g.placed.pop(fid, None)

    hdr = struct.unpack_from('<I', data, 4)[0]
    walk(24 + hdr, len(data), 0, 0, False)


def strip(src):
    return '\n'.join(line.split(';')[0] for line in src.splitlines())


def find_givers(g):
    by_edid = {q['edid'].lower(): f for f, q in g.quests.items()}

    def effects(src, depth=0, seen=None):
        """(quest, objective) pairs a script puts on the journal."""
        out = set()
        seen = set() if seen is None else seen
        for m in VERB.finditer(strip(src)):
            verb, qf = m.group(1).lower(), by_edid.get(m.group(2).lower())
            if qf is None or m.group(3) is None:
                continue
            n = int(m.group(3))
            if verb == 'setobjectivedisplayed':
                if m.group(4) != '0':
                    out.add((qf, n))
            elif verb == 'setstage' and depth < 3 and (qf, n) not in seen:
                seen.add((qf, n))
                out |= effects(g.quests[qf]['stages'].get(n, ''), depth + 1, seen)
        return out

    shown = defaultdict(set)
    for src in g.scripts:
        for qf, o in effects(src):
            shown[qf].add(o)
    first = {qf: min(v) for qf, v in shown.items()}

    def fresh(qf, conds):
        """The conditions with the quest not begun; anything else passes.
        OR binds a condition to the next."""
        ok, group = True, None
        for ty, val, fn, p1, p2, run_on in conds:
            r = True
            op = ty >> 5
            if p1 == qf and op < 6 and not ty & 4 and fn in (F_GETSTAGE, F_GETSTAGEDONE,
                                                            F_GETQUESTVARIABLE):
                r = COMPARE[op](0, val)
            group = r if group is None else (group or r)
            if not ty & 1:
                ok, group = ok and group, None
        return ok and (group is None or group)

    givers = set()        # (speaker base, quest, dialogue quest)
    for i in g.infos.values():
        for qf, o in effects('\n'.join(i['scripts'])):
            q = g.quests[qf]
            if not q['name'] or o != first.get(qf) or not fresh(qf, i['conds']):
                continue
            for ty, val, fn, p1, p2, run_on in i['conds']:
                if fn == F_GETISID and run_on == 0 and p1 and ty >> 5 == 0 and val == 1:
                    givers.add((p1, qf, i['quest'] or qf))
    return givers


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[1])
    ap.add_argument('--data', default=DEFAULT_DATA)
    ap.add_argument('--output', default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), '..', 'data', 'roadnet', 'givers.dat'))
    ap.add_argument('--verbose', action='store_true')
    args = ap.parse_args()
    if args.verbose:
        sys.stdout.reconfigure(encoding='utf-8')
    modules = [p for p in DEFAULT_PLUGINS if os.path.exists(os.path.join(args.data, p))]
    if not modules or modules[0].lower() != 'fallout3.esm':
        raise SystemExit('Fallout3.esm must be there, first')
    g = Game()
    for i, m in enumerate(modules):
        read(os.path.join(args.data, m), i, modules, g)
        print('%-18s read' % m)

    by_base = defaultdict(list)
    for ref, (base, space, x, y, z, flags) in g.placed.items():
        by_base[base].append(ref)
    rows = set()
    for base, qf, dq in find_givers(g):
        for ref in by_base.get(base, ()):
            _, space, x, y, z, flags = g.placed[ref]
            rows.add((ref, base, qf, dq, space, x, y, z, flags & 0xC00))
    rows = sorted(rows)
    if args.verbose:
        for ref, base, qf, dq, space, x, y, z, flags in rows:
            print('  %08X %-26s %-12s %-30s (dialogue of %s)%s' % (
                ref, g.actors.get(base, '?')[:26], g.quests[qf]['edid'], g.quests[qf]['name'][:30],
                g.quests.get(dq, {}).get('edid', '?'),
                '' if flags & 0x400 else '  NOT persistent'))
    print('%d quests, %d givers' % (len({r[2] for r in rows}), len({r[0] for r in rows})))

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, 'wb') as f:
        f.write(MAGIC + struct.pack('<III', VERSION, len(modules), len(rows)))
        for m in modules:
            f.write(m.encode('ascii')[:63].ljust(64, b'\0'))
        for row in rows:
            f.write(struct.pack('<IIIII3fI', *row))
    print('%d rows -> %s (%d bytes)' % (len(rows), args.output, os.path.getsize(args.output)))


if __name__ == '__main__':
    main()
