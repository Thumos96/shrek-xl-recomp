#!/usr/bin/env python3
"""Make the copy of main.dol that dtk analyses, and keep its patch list current.

dtk follows control flow past the end of a function in three cases here, and then fails
with "Found multiple functions inside a symbol: A and B":
  * an unconditional `bctr` it cannot resolve (a tail call through a function pointer);
  * a `bl` to a function that never returns to its caller (the game's task switch), as
    the function's last instruction;
  * a `b` into the middle of another function (hand-written code sharing a tail), which
    dtk cannot classify and so cannot finish the function ("Failed to finalize").
In the copy dtk reads, each listed `bctr` or `b` becomes a `blr` and each listed `bl` a
`b`, which dtk takes as a function end and a tail call. The recompiler finds mid-function
entries itself, from the real code. Only the analysis sees this copy: the
recompiler reads the verified main.dol, where both stay as they are.

    dtk_prep.py <main.dol> <out.dol> <patches.txt>
        write <out.dol>, with each listed `bctr`/`b` turned into `blr` and `bl` into `b`
    dtk_prep.py --from-log <main.dol> <dtk log> <patches.txt>
        if the log ends in that error, append the instruction that ends the function at A
        (the last unconditional `bctr` in [A, B), or a `bl` at B-4) to patches.txt and exit
        0; exit 1 if there is nothing to add

Prints addresses only, never instruction words or bytes.
"""
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'gcn-recomp', 'recomp'))
from dol import Dol  # noqa: E402
import ppc  # noqa: E402

BLR = 0x4E800020


def load_patches(path):
    out = []
    if os.path.exists(path):
        for line in open(path):
            line = line.split('#', 1)[0].strip()
            if line:
                out.append(int(line, 16))
    return out


def is_plain_bctr(d, a):
    br = ppc.decode_branch(a, d.read32(a))
    return br is not None and br.kind == 'bctr' and not br.link and br.cond is None


def is_plain_bl(d, a):
    br = ppc.decode_branch(a, d.read32(a))
    return br is not None and br.kind == 'b' and br.link


def is_plain_b(d, a):
    br = ppc.decode_branch(a, d.read32(a))
    return br is not None and br.kind == 'b' and not br.link


def file_offset(d, a):
    for sa, size, off, _ in d.sections:
        if sa <= a < sa + size:
            return off + a - sa
    raise KeyError(hex(a))


def write(dol_path, out_path, patches_path):
    d = Dol(dol_path)
    data = bytearray(d.data)
    for a in load_patches(patches_path):
        if is_plain_bctr(d, a) or is_plain_b(d, a):
            word = BLR
        elif is_plain_bl(d, a):
            word = d.read32(a) & ~1  # bl -> b: the same target, no link
        else:
            sys.exit(f'error: {a:08X} in {patches_path} is not an unconditional bctr, b or bl')
        struct.pack_into('>I', data, file_offset(d, a), word)
    open(out_path, 'wb').write(data)
    print(f'{out_path}: {len(load_patches(patches_path))} function end(s) shown to dtk')


def from_log(dol_path, log_path, patches_path):
    log = re.sub(r'\x1b\[[0-9;]*m', '', open(log_path, encoding='utf-8', errors='replace').read())
    m = re.search(r'Found multiple functions inside a symbol: \d+:0x([0-9A-Fa-f]+) and \d+:0x([0-9A-Fa-f]+)', log)
    if not m:
        return 1
    a, b = int(m.group(1), 16), int(m.group(2), 16)
    d = Dol(dol_path)
    have = set(load_patches(patches_path))
    if is_plain_bl(d, b - 4) and b - 4 not in have:
        t = ppc.decode_branch(b - 4, d.read32(b - 4)).target
        with open(patches_path, 'a') as f:
            f.write(f'{b - 4:08X}  # bl {t:08X}, which does not return, ends {a:08X}\n')
        print(f'added {b - 4:08X} (bl {t:08X}; function {a:08X}, next {b:08X})')
        return 0
    for pc in range(b - 4, a - 4, -4):
        if is_plain_bctr(d, pc) and pc not in have:
            with open(patches_path, 'a') as f:
                f.write(f'{pc:08X}  # ends the function at {a:08X}; {b:08X} follows\n')
            print(f'added {pc:08X} (function {a:08X}, next {b:08X})')
            return 0
    print(f'no bctr to add between {a:08X} and {b:08X}', file=sys.stderr)
    return 1


if __name__ == '__main__':
    if sys.argv[1] == '--from-log':
        sys.exit(from_log(*sys.argv[2:5]))
    write(*sys.argv[1:4])
