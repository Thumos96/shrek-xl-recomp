#!/usr/bin/env python3
"""Compare two GCN_STORE_RATE tables (runtime/store_rate.cpp) of the same scene, one run at
the native refresh rate and one at a multiple of it, and list the store sites that count
frames.

    store_rate.py <native.txt> <fast.txt> [--steps=steps.txt] [--ram=ram.bin] [--all] [--min=N]

Each input is the [strate] lines a run printed (stderr, or GCN_STORE_RATE_OUT), with
windows covering the same stretch of game time: frames a-b at the native rate and
a*k-b*k at k times it. For every site both runs changed a value at:

- `per s`: how many times as often it changed its value per second of game time in the
  fast run as in the native one;
- `size`: its typical change (the median) in the fast run over the native one.

A per-frame step the game scales by the frame's time changes k times as often by 1/k the
amount: `size` near 1/k, verdict `time`. One that counts frames changes by the same
amount every frame at both rates: `size` near 1 and `per s` near k, verdict `FRAMES`,
which runs k times too fast. A count that ran to its end inside both windows (a fade that
finishes) changes the same number of times in both, so `per s` is near 1 with `size` near
1 and changes on consecutive frames: `FRAMES?`, finished k times sooner. Everything else
(events, sizes that depend on the scene) is `-`.

By default only sites that look like steps are listed: most of their changes followed a
load of the same word (read-modify-write), they changed on consecutive frames, and an
integer's typical change is under 2^24 (larger ones are addresses, handles or a random
number's state). --all
lists every site both runs share. Sites in --steps are marked `listed`; a step listed
there is the arithmetic instruction, not the store, so the mark is on the store whose
step it is when --ram is given.

--ram=<a RAM dump of the run, GCN_RAM_DUMP_AT> adds the `step` column: the instruction
that computed the stored value from the old one and the operand that carries the old value
(steps.txt's letter), found by following the stored register back to an add, subtract,
multiply or multiply-add one of whose operands was loaded from the same address the store
writes. `?` when the code is not of that shape; the site then needs reading by hand.
"""
import struct
import sys


def load(path):
    head, sites = None, {}
    for line in open(path, errors='replace'):
        if not line.startswith('[strate] '):
            continue
        f = line.split()
        if f[1] == 'window':
            a, b = f[2].split('-')
            head = (int(a), int(b), float(f[4]))
        elif f[1] in ('#', 'end'):
            continue
        else:
            pc = int(f[1], 16)
            runs, run_frames, changes, change_frames, streak, rmw = map(int, f[3:9])
            sites[pc] = dict(kind=f[2], runs=runs, run_frames=run_frames, changes=changes,
                             change_frames=change_frames, streak=streak, rmw=rmw,
                             median=float(f[9]), mean=float(f[10]), mode=float(f[11]), mode_n=int(f[12]),
                             refills=int(f[13]) if len(f) > 13 else 0,
                             pointers=int(f[14]) if len(f) > 14 else 0,
                             ea=int(f[15], 16) if len(f) > 15 else 0)
    if head is None:
        sys.exit(f'{path}: no [strate] window line')
    return head, sites


def listed_steps(path):
    out = set()
    for line in open(path):
        f = line.split('#', 1)[0].split()
        if f:
            out.add(int(f[0], 16))
    return out


def stepish(s):
    return s['changes'] > 0 and s['rmw'] * 2 >= s['changes'] and s['streak'] >= 2


def handle(s):
    """An integer whose typical change is in the millions is an address, a handle or a
    random number's state, not a quantity something steps."""
    return s['kind'] in 'bhw' and s['median'] >= 1 << 24


# --- finding the step instruction behind a store --------------------------------------

class Code:
    def __init__(self, path):
        self.ram = open(path, 'rb').read()

    def word(self, pc):
        o = pc & 0x01FFFFFF
        return struct.unpack('>I', self.ram[o:o + 4])[0] if o + 4 <= len(self.ram) else 0


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


def sx12(v):
    return v - 0x1000 if v & 0x800 else v


def store_shape(i):
    """(float?, source reg, base reg, displacement or ('x', rB)) of a store, or None."""
    op = i >> 26
    s, a, b = (i >> 21) & 31, (i >> 16) & 31, (i >> 11) & 31
    if op in (36, 37, 38, 39, 44, 45):
        return False, s, a, sx16(i & 0xFFFF)
    if op in (52, 53, 54, 55):
        return True, s, a, sx16(i & 0xFFFF)
    if op in (60, 61):
        return True, s, a, sx12(i & 0xFFF)
    if op == 31:
        xo = (i >> 1) & 0x3FF
        if xo in (151, 183, 215, 247, 407, 439):
            return False, s, a, ('x', b)
        if xo in (663, 695, 727, 759):
            return True, s, a, ('x', b)
    return None


def load_shape(i):
    """(float?, dest reg, base reg, displacement or ('x', rB)) of a load, or None."""
    op = i >> 26
    d, a, b = (i >> 21) & 31, (i >> 16) & 31, (i >> 11) & 31
    if op in (32, 33, 34, 35, 40, 41, 42, 43):
        return False, d, a, sx16(i & 0xFFFF)
    if op in (48, 49, 50, 51):
        return True, d, a, sx16(i & 0xFFFF)
    if op in (56, 57):
        return True, d, a, sx12(i & 0xFFF)
    if op == 31:
        xo = (i >> 1) & 0x3FF
        if xo in (23, 55, 87, 119, 279, 311, 343, 375):
            return False, d, a, ('x', b)
        if xo in (535, 567, 599, 631):
            return True, d, a, ('x', b)
    return None


def gpr_written(i):
    """The GPR an instruction writes, or None."""
    op = i >> 26
    d, a = (i >> 21) & 31, (i >> 16) & 31
    if op in (7, 8, 12, 13, 14, 15, 32, 33, 34, 35, 40, 41, 42, 43):
        return d
    if op in (20, 21, 23, 24, 25, 26, 27, 28, 29):
        return a
    if op == 31:
        xo10 = (i >> 1) & 0x3FF
        xo9 = (i >> 1) & 0x1FF
        if xo9 in (266, 40, 104, 235, 491, 459, 10, 8, 138, 136, 202, 200, 234, 232, 75, 11):
            return d
        if xo10 in (444, 28, 316, 24, 536, 792, 824, 922, 954, 26, 124, 60, 412, 476, 284):
            return a
        if xo10 in (23, 55, 87, 119, 279, 311, 343, 375, 339, 19, 83, 371):
            return d
    return None


def fpr_written(i):
    op = i >> 26
    d = (i >> 21) & 31
    if op in (48, 49, 50, 51, 56, 57, 59):
        return d
    if op == 63:
        return d if ((i >> 1) & 0x3FF) not in (0, 32, 64, 38, 70, 134, 711, 583) else None
    if op == 4:
        return d
    if op == 31 and ((i >> 1) & 0x3FF) in (535, 567, 599, 631):
        return d
    return None


def writer(code, pc, reg, fp, limit):
    """Walk back from pc for the instruction that last wrote reg; (pc, word) or None."""
    for n in range(1, limit):
        p = pc - 4 * n
        i = code.word(p)
        op = i >> 26
        if op == 18 or (op == 19 and ((i >> 1) & 0x3FF) in (16, 528) and ((i >> 21) & 0x14) == 0x14):
            return None  # an unconditional branch: the code before it is another path
        w = fpr_written(i) if fp else gpr_written(i)
        if w == reg:
            return p, i
    return None


def follow_copy(code, pc, reg, fp, limit=48):
    """The writer of reg before pc, through register copies (mr, fmr, frsp) and the
    sign extensions and masks that narrow an integer to the width it is stored at."""
    for _ in range(4):
        hit = writer(code, pc, reg, fp, limit)
        if not hit:
            return None
        p, i = hit
        op = i >> 26
        if not fp and op == 31 and ((i >> 1) & 0x3FF) == 444 and ((i >> 21) & 31) == ((i >> 11) & 31):
            pc, reg = p, (i >> 21) & 31  # mr
            continue
        if not fp and op == 31 and ((i >> 1) & 0x3FF) in (922, 954):
            pc, reg = p, (i >> 21) & 31  # extsh, extsb
            continue
        if not fp and op == 21 and ((i >> 11) & 31) == 0:
            pc, reg = p, (i >> 21) & 31  # rlwinm with no rotation: a mask
            continue
        if fp and op == 63 and ((i >> 1) & 0x3FF) in (72, 12):
            pc, reg = p, (i >> 11) & 31  # fmr, frsp
            continue
        return hit
    return None


def base_kept(code, lo, hi, reg):
    """No instruction in (lo, hi) writes reg."""
    p = lo + 4
    while p < hi:
        if gpr_written(code.word(p)) == reg:
            return False
        p += 4
    return True


def arith_operands(i, fp):
    """{letter: register} for the operands of an add/subtract/multiply(-add), or None."""
    op = i >> 26
    a, b, c = (i >> 16) & 31, (i >> 11) & 31, (i >> 6) & 31
    if not fp:
        if op in (14, 12, 13):
            return {'A': a}
        if op == 31 and ((i >> 1) & 0x1FF) in (266, 40, 10, 8):
            return {'A': a, 'B': b}
        return None
    if op in (59, 63):
        xo = (i >> 1) & 0x1F
        if xo in (20, 21):
            return {'A': a, 'B': b}
        if xo == 25:
            return {'A': a, 'C': c}
        if xo in (28, 29, 30, 31):
            return {'A': a, 'B': b, 'C': c}
    if op == 4:
        xo = (i >> 1) & 0x1F
        if xo in (20, 21):
            return {'A': a, 'B': b}
        if xo in (25, 12, 13):
            return {'A': a, 'C': c}
        if xo in (28, 29, 30, 31, 14, 15):
            return {'A': a, 'B': b, 'C': c}
    return None


def carried(code, apc, ai, fp, base, disp, pc):
    """The letter of the operand of the arithmetic at apc that was loaded from the stored
    address, or None. pc is how far the base register must be left alone: the store for
    the nearest path, the arithmetic itself for one on another branch, whose straight-line
    distance to the store runs through the other branches' code."""
    ops = arith_operands(ai, fp)
    for letter, reg in (ops or {}).items():
        got = follow_copy(code, apc, reg, fp)
        if not got:
            continue
        lpc, li = got
        ls = load_shape(li)
        if ls and ls[0] == fp and ls[2] == base and ls[3] == disp and base_kept(code, lpc, pc, base) \
                and (not isinstance(disp, tuple) or base_kept(code, lpc, pc, disp[1])):
            return letter
    return None


def find_step(code, pc, span=64):
    """Every step behind the store at pc, as 'ADDR L' joined by commas, or '?'. The nearest
    writer of the stored register is one path; a store that several branches reach (a value
    that rises by one amount and falls by another) has an add or subtract on each, so the
    instructions before it are searched too for any other arithmetic that writes the stored
    register from a load of the same address. Missing one of them leaves that branch counted
    per frame while the listed one is scaled, which changes the value's shape over a cycle,
    not only its speed."""
    shape = store_shape(code.word(pc))
    if not shape:
        return '?'
    fp, src, base, disp = shape
    found = []
    hit = follow_copy(code, pc, src, fp)
    if hit:
        letter = carried(code, hit[0], hit[1], fp, base, disp, pc)
        if letter:
            found.append((hit[0], letter))
    for n in range(1, span):
        apc = pc - 4 * n
        ai = code.word(apc)
        w = fpr_written(ai) if fp else gpr_written(ai)
        if w != src or any(a == apc for a, _ in found):
            continue
        letter = carried(code, apc, ai, fp, base, disp, apc)
        if letter:
            found.append((apc, letter))
    return ','.join(f'{a:08X} {l}' for a, l in sorted(found, reverse=True)) or '?'


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    opts = dict((a[2:].split('=', 1) + [''])[:2] for a in sys.argv[1:] if a.startswith('--'))
    if len(args) != 2:
        sys.exit(__doc__)
    (fa, ta, ra), A = load(args[0])
    (fb, tb, rb), B = load(args[1])
    k = rb / ra
    secs_a = (ta - fa) / ra  # in native frames; only the ratio matters
    secs_b = (tb - fb) / rb
    steps = listed_steps(opts['steps']) if opts.get('steps') else set()
    code = Code(opts['ram']) if opts.get('ram') else None
    least = int(opts.get('min', '3'))
    rows = []
    for pc in sorted(set(A) & set(B)):
        a, b = A[pc], B[pc]
        if 'all' not in opts and not (stepish(a) or stepish(b)):
            continue
        if a['changes'] < least or b['changes'] < least:
            continue
        if 'all' not in opts and (handle(a) or handle(b)):
            continue
        per_s = (b['changes'] / secs_b) / (a['changes'] / secs_a)
        size = b['median'] / a['median'] if a['median'] else float('inf')
        streaky = a['streak'] >= 2 and b['streak'] >= 2
        if 0.6 / k <= size <= 1.7 / k:
            verdict = 'time'
        elif 0.6 <= size <= 1.7 and per_s >= 0.6 * k:
            verdict = 'FRAMES'
        elif 0.6 <= size <= 1.7 and streaky and per_s >= 0.6:
            verdict = 'FRAMES?'
        else:
            verdict = '-'
        rows.append((verdict, pc, a, b, per_s, size))
    order = {'FRAMES': 0, 'FRAMES?': 1, '-': 2, 'time': 3}
    rows.sort(key=lambda r: (order[r[0]], -r[3]['changes']))
    print(f'# native {args[0]}: frames {fa}-{ta} at {ra:g}x; fast {args[1]}: frames {fb}-{tb} at {rb:g}x (k = {k:g})')
    print(f'# {"pc":8} k {"chg":>7} {"chg":>7} {"per s":>6} {"median":>10} {"median":>10} {"size":>6} '
          f'{"strk":>5} {"strk":>5} {"rmw%":>4} {"address":8} {"step":10}  verdict')
    for verdict, pc, a, b, per_s, size in rows:
        step = find_step(code, pc) if code else ''
        mark = ' listed' if pc in steps or (step[:8] and step[:8] != '?' and int(step[:8], 16) in steps) else ''
        print(f'{pc:08X} {a["kind"]} {a["changes"]:7} {b["changes"]:7} {per_s:6.2f} {a["median"]:10.4g} {b["median"]:10.4g} '
              f'{size:6.3f} {a["streak"]:5} {b["streak"]:5} {100 * a["rmw"] // max(a["changes"], 1):4} {a["ea"]:08X} '
              f'{step:10}  {verdict}{mark}')
    only_a = [pc for pc in A if pc not in B and stepish(A[pc]) and A[pc]['changes'] >= least]
    only_b = [pc for pc in B if pc not in A and stepish(B[pc]) and B[pc]['changes'] >= least]
    if only_a or only_b:
        print(f'# step-like sites in one run only (the scenes differ there): native {len(only_a)}, fast {len(only_b)}')
        for name, pcs, t in (('native', only_a, A), ('fast', only_b, B)):
            for pc in sorted(pcs, key=lambda p: -t[p]['changes'])[:40]:
                s = t[pc]
                print(f'#   {name} {pc:08X} {s["kind"]} {s["changes"]} changes, median {s["median"]:.4g}, '
                      f'streak {s["streak"]}, address {s["ea"]:08X}')


if __name__ == '__main__':
    main()
