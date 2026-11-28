#!/usr/bin/env python3
"""Locate the Dolphin SDK routines gcn-recomp's tables need, in a DOL without names.

    find_sdk.py <main.dol> <symbols.txt>

Prints candidate addresses for OSSaveContext, OSLoadContext, OSReport, OSPanic, Reset,
OSResetSystem and the scheduler's idle spin, each with the evidence that picked it.
Matches code shapes and the SDK's own message strings; prints addresses only.
"""
import bisect
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'gcn-recomp', 'recomp'))
from dol import Dol  # noqa: E402
import ppc  # noqa: E402


def main():
    d = Dol(sys.argv[1])
    funcs = []
    for line in open(sys.argv[2]):
        m = re.search(r':0x([0-9A-Fa-f]+); // type:function size:0x([0-9A-Fa-f]+)', line)
        if m:
            funcs.append((int(m.group(1), 16), int(m.group(2), 16)))
    funcs.sort()
    starts = [a for a, _ in funcs]

    def func_of(pc):
        k = bisect.bisect_right(starts, pc) - 1
        return starts[k] if k >= 0 and pc < starts[k] + funcs[k][1] else None

    def body(f):
        k = bisect.bisect_left(starts, f)
        return range(f, f + funcs[k][1], 4)

    W = {}
    for a, s, _ in d.text_sections():
        for pc in range(a, a + s, 4):
            W[pc] = d.read32(pc)

    def spr(i):
        return ((i >> 16) & 31) | (((i >> 11) & 31) << 5)

    def calls(f):
        out = []
        for pc in body(f):
            br = ppc.decode_branch(pc, W[pc])
            if br and br.link and br.kind == 'b':
                out.append((pc, br.target))
        return out

    # OSSaveContext / OSLoadContext by shape.
    save, load = [], []
    for f in starts:
        ins = [W[pc] for pc in body(f)]
        stmw13 = any((i >> 26) == 47 and ((i >> 21) & 31) == 13 and (i & 0xFFFF) == 0x34 for i in ins)
        lmw13 = any((i >> 26) == 46 and ((i >> 21) & 31) == 13 and (i & 0xFFFF) == 0x34 for i in ins)
        gqr_rd = sum((i >> 26) == 31 and ((i >> 1) & 0x3FF) == 339 and 913 <= spr(i) <= 919 for i in ins)
        gqr_wr = sum((i >> 26) == 31 and ((i >> 1) & 0x3FF) == 467 and 913 <= spr(i) <= 919 for i in ins)
        srr_wr = sum((i >> 26) == 31 and ((i >> 1) & 0x3FF) == 467 and spr(i) in (26, 27) for i in ins)
        rfi = any((i >> 26) == 19 and ((i >> 1) & 0x3FF) == 50 for i in ins)
        if stmw13 and gqr_rd >= 7:
            save.append(f)
        if lmw13 and gqr_wr >= 7 and srr_wr >= 2 and rfi:
            load.append(f)
    print('OSSaveContext candidates:', ' '.join(f'{f:08X}' for f in save) or 'none')
    print('OSLoadContext candidates:', ' '.join(f'{f:08X}' for f in load) or 'none')

    # Strings the SDK prints, located in data; then the code that materialises them.
    datas = [(a, s, o) for a, s, o, t in d.sections if not t]

    def find_str(needle):
        out = []
        for a, s, o in datas:
            blob = d.data[o:o + s]
            k = blob.find(needle)
            while k >= 0:
                out.append(a + k)
                k = blob.find(needle, k + 1)
        return out

    def refs(addr):
        """(pc, function) for lis/addi|ori pairs that make `addr`."""
        out = []
        for a, s, _ in d.text_sections():
            hi = {}
            for pc in range(a, a + s, 4):
                i = W[pc]
                op, rd, ra = i >> 26, (i >> 21) & 31, (i >> 16) & 31
                if op == 15 and ra == 0:
                    hi[rd] = (i & 0xFFFF) << 16
                    continue
                if op in (14, 24) and ra in hi:
                    v = ((hi[ra] + ppc.sx16(i & 0xFFFF)) if op == 14 else (hi[ra] | (i & 0xFFFF))) & 0xFFFFFFFF
                    if v == addr:
                        out.append((pc, func_of(pc)))
                if rd in hi and op not in (36, 37, 38, 39, 44, 45, 47, 52, 53, 54, 55):
                    del hi[rd]
        return out

    for label, needle in (('panic " in "%s" on line %d."', b' in "%s" on line %d.'),
                          ('panic "Address:  Back Chain"', b'Address:'),
                          ('reset "OSResetSystem"', b'OSResetSystem'),
                          ('"OSPanic"', b'OSPanic')):
        hits = find_str(needle)
        print(f'string {label}: {len(hits)} in data')
        for h in hits[:4]:
            for pc, f in refs(h)[:6]:
                nxt = next(((p, t) for p, t in calls(f) if p > pc), None) if f else None
                print(f'    made at {pc:08X} in function {f:08X}' if f else f'    made at {pc:08X}',
                      f'; next call {nxt[0]:08X} -> {nxt[1]:08X}' if nxt else '')

    # OSResetSystem: the SDK's hardware Reset writes the PI reset register 0xCC003024 as
    # (lis 0xCC00; ori 0x3000) + 0x24, and OSResetSystem calls it. Some SDK versions print
    # nothing that would name either. A routine writing it as lis 0xCC00 + 0x3024 is the
    # game's own (a crash path), not the SDK's.
    resets = []
    for f in starts:
        hi, full = {}, {}
        for pc in body(f):
            i = W[pc]
            op, rd, ra = i >> 26, (i >> 21) & 31, (i >> 16) & 31
            if op == 15 and ra == 0:
                hi[rd] = (i & 0xFFFF) << 16
                continue
            if op == 24 and ra in hi:
                full[rd] = hi[ra] | (i & 0xFFFF)
                continue
            if op == 36 and ra in full and (full[ra] + ppc.sx16(i)) & 0xFFFFFFFF == 0xCC003024:
                resets.append(f)
                break
    for r in resets:
        callers = sorted({f for f in starts if any(t == r for _, t in calls(f))})
        print(f'Reset (writes 0xCC003024): {r:08X}; OSResetSystem candidates (its callers):',
              ' '.join(f'{c:08X}' for c in callers) or 'none')

    # Idle spin: in a function calling both save and load, a backward conditional branch
    # over at most 4 instructions.
    for f in starts:
        cs = {t for _, t in calls(f)}
        if not (cs & set(save) and cs & set(load)):
            continue
        for pc in body(f):
            br = ppc.decode_branch(pc, W[pc])
            if br and br.kind == 'bc' and not br.link and br.target is not None and pc - 16 <= br.target < pc:
                print(f'idle spin candidate: {pc:08X} (loop of {(pc - br.target) // 4 + 1} instructions) in {f:08X}')


if __name__ == '__main__':
    main()
