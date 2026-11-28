#!/usr/bin/env python3
"""Find the functions of a DOL and write them as dtk-format symbols for recomp.py.

dtk 1.9.1 analyses this DOL (with dtk_prep.py's analysis copy) but crashes while
splitting, the only step that writes symbols.txt, and older releases fail elsewhere.
recomp.py needs only where each function starts and how long it is: it finds jump-table
labels and mid-function entries itself, from the code. So this finds starts and sizes:

  starts   the entry point, every `bl` target, and every pointer into the code (a word in
           a data section, or a `lis`/`addi`|`ori` pair) that is not a jump-table entry;
  rule     a start must follow an instruction control cannot fall through (`blr`, `b`,
           `bctr`, `rfi`) or padding. Anything else is a mid-function entry and is left to
           recomp.py, which compiles such a function once, with several entry points;
  tables   a run of two or more code pointers in data whose address a function loads,
           and whose entries all fall in that function, is its jump table: the entries are
           labels, not starts;
  gaps     code after the last instruction a function can reach, up to the next start,
           opens a new function (code reached only through pointers made at run time);
  sizes    each function runs to the next start, or the end of its section.

    find_functions.py <main.dol> <out symbols.txt> [<extra starts file>]

The extra starts file lists `ADDR [name]` lines (hex): functions the rules miss, and
names. Prints counts only.
"""
import bisect
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'gcn-recomp', 'recomp'))
from dol import Dol  # noqa: E402
import ppc  # noqa: E402


def sjlj_labels(d, texts, words, branch):
    """(store pc, label, base register, offset) for each GCC SJLJ landing-label store: a
    code address made with lis/addi and stored at off(base) in a stretch of straight-line
    code that also stores r1 at off+8(base). The record the buffer belongs to starts 12
    bytes below the label's slot (see analysis/gen_sjlj.py)."""
    def in_text(x):
        return any(a <= x < e for a, e in texts)
    out = []
    for a, e in texts:
        hi, val, stores = {}, {}, []
        for pc in range(a, e, 4):
            i = words[pc]
            op, rd, ra = i >> 26, (i >> 21) & 31, (i >> 16) & 31
            if op == 36:
                stores.append((pc, rd, ra, ppc.sx16(i), val.get(rd)))
            if op == 15 and ra == 0:
                hi[rd] = (i & 0xFFFF) << 16
                val.pop(rd, None)
            elif op == 14 and ra in hi:
                v = (hi[ra] + ppc.sx16(i)) & 0xFFFFFFFF
                if in_text(v):
                    val[rd] = v
                else:
                    val.pop(rd, None)
            elif branch(pc) is not None:
                # The buffer is written in one straight run; match within each run.
                sp_slots = {(ra_, off) for _, rd_, ra_, off, _ in stores if rd_ == 1}
                for spc, rd_, ra_, off, v in stores:
                    if v is not None and (ra_, off + 8) in sp_slots:
                        out.append((spc, v, ra_, off))
                hi, val, stores = {}, {}, []
            elif op not in (36, 37, 38, 39, 44, 45, 47, 52, 53, 54, 55):
                hi.pop(rd, None)
                val.pop(rd, None)
    return out


def main():
    dol_path, out_path = sys.argv[1:3]
    extra_path = sys.argv[3] if len(sys.argv) > 3 else None
    d = Dol(dol_path)
    texts = sorted((a, a + s) for a, s, _ in d.text_sections())
    datas = [(a, s, o) for a, s, o, t in d.sections if not t]

    def in_text(x):
        return any(a <= x < e for a, e in texts) and not (x & 3)

    def section_end(x):
        for a, e in texts:
            if a <= x < e:
                return e
        raise KeyError(hex(x))

    words = {}
    for a, e in texts:
        for pc in range(a, e, 4):
            words[pc] = d.read32(pc)

    def branch(pc):
        return ppc.decode_branch(pc, words[pc])

    def terminates(pc):
        """Control cannot fall through the instruction at pc."""
        w = words.get(pc)
        if w is None or w == 0:
            return True
        if (w >> 26) == 19 and ((w >> 1) & 0x3FF) == 50:  # rfi
            return True
        br = branch(pc)
        if br is None or br.cond is not None or br.ctr_dec:
            return False
        return br.kind in ('blr', 'bctr', 'b') and not br.link

    def may_start(x):
        return in_text(x) and words[x] != 0 and (x in (a for a, _ in texts) or terminates(x - 4))

    # ---- seeds ----
    extra = {}
    if extra_path and os.path.exists(extra_path):
        for line in open(extra_path):
            line = line.split('#', 1)[0].split()
            if line:
                extra[int(line[0], 16)] = line[1] if len(line) > 1 else None
    strong = {d.entry} | {a for a, _ in texts} | set(extra)
    for pc in words:
        br = branch(pc)
        if br and br.link and br.target is not None and in_text(br.target):
            strong.add(br.target)

    # Code pointers in data, by address, and the addresses code materialises.
    data_ptr = {}
    for a, s, o in datas:
        for k in range(0, s - 3, 4):
            v = struct.unpack_from('>I', d.data, o + k)[0]
            if in_text(v):
                data_ptr[a + k] = v
    made = []  # (pc, value) for lis + addi/ori pairs
    for a, e in texts:
        hi = {}
        for pc in range(a, e, 4):
            i = words[pc]
            op, rd, ra = i >> 26, (i >> 21) & 31, (i >> 16) & 31
            if op == 15 and ra == 0:
                hi[rd] = (i & 0xFFFF) << 16
                continue
            if op in (14, 24) and ra in hi:
                lo = i & 0xFFFF
                v = ((hi[ra] + ppc.sx16(lo)) if op == 14 else (hi[ra] | lo)) & 0xFFFFFFFF
                made.append((pc, v))
            if branch(pc) is not None:
                hi = {}
            elif rd in hi:
                del hi[rd]

    # Jump tables: a run of data code pointers whose start some function materialises,
    # every entry inside that function's span (bounded by the strong starts).
    strong_sorted = sorted(strong)

    def strong_span(pc):
        k = bisect.bisect_right(strong_sorted, pc) - 1
        lo = strong_sorted[k]
        hi = strong_sorted[k + 1] if k + 1 < len(strong_sorted) else section_end(lo)
        return lo, min(hi, section_end(lo))

    labels = set()
    tables = 0
    for pc, v in made:
        if v not in data_ptr or not in_text(pc):
            continue
        lo, hi = strong_span(pc)
        run, a = [], v
        while a in data_ptr and lo <= data_ptr[a] < hi:
            run.append(data_ptr[a])
            a += 4
        if len(run) >= 2:
            labels.update(run)
            tables += 1

    # Exception landing labels (GCC SJLJ): a function stores a label of its own at
    # off(base) and r1 at off+8(base), building a __builtin_setjmp buffer. The label is a
    # place in that function, never a function of its own.
    sjlj = sjlj_labels(d, texts, words, branch)
    labels.update(v for _, v, _, _ in sjlj)

    weak = {v for v in data_ptr.values() if v not in labels} | {v for _, v in made if in_text(v) and v not in labels}

    starts = {x for x in strong if may_start(x)} | {x for x in weak if may_start(x)}
    starts |= set(extra) | {d.entry} | {a for a, _ in texts}

    # ---- gaps: code past what each function can reach ----
    sjlj_by_store = {spc: v for spc, v, _, _ in sjlj}
    table_labels = sorted(labels - set(sjlj_by_store.values()))

    def reach(s, end):
        """The highest instruction reachable from s without leaving [s, end). Jump-table
        cases in the span count as reachable: they belong to the function holding them. A
        landing label counts once the store that registers it is reached: a span can hold
        the next function's labels before that function is found."""
        lo, hi = bisect.bisect_right(table_labels, s), bisect.bisect_left(table_labels, end)
        seen, todo, top = set(), [s] + table_labels[lo:hi], s
        while todo:
            pc = todo.pop()
            while s <= pc < end and pc not in seen:
                seen.add(pc)
                top = max(top, pc)
                br = branch(pc)
                if br and br.kind in ('b', 'bc') and not br.link and br.target is not None and s <= br.target < end:
                    todo.append(br.target)
                t = sjlj_by_store.get(pc)
                if t is not None and s <= t < end:
                    todo.append(t)
                if terminates(pc):
                    break
                pc += 4
        return top

    gaps = 0
    while True:
        order = sorted(starts)
        added = set()
        for k, s in enumerate(order):
            end = min(order[k + 1] if k + 1 < len(order) else section_end(s), section_end(s))
            pc = reach(s, end) + 4
            while pc < end and words[pc] == 0:
                pc += 4
            if pc < end and terminates(pc - 4) and pc not in labels:
                added.add(pc)
        if not added:
            break
        starts |= added
        gaps += len(added)

    # ---- write ----
    order = sorted(starts)
    out = []
    for k, s in enumerate(order):
        end = min(order[k + 1] if k + 1 < len(order) else section_end(s), section_end(s))
        sect = '.init' if s < texts[0][1] and texts[0][0] == 0x80003100 and len(texts) > 1 else '.text'
        name = extra.get(s) or f'fn_{s:08X}'
        out.append(f'{name} = {sect}:0x{s:08X}; // type:function size:0x{end - s:X}')
    open(out_path, 'w', newline='\n').write('\n'.join(out) + '\n')
    print(f'{len(order)} functions: {len(strong)} call/entry seeds, {len(weak)} pointer candidates, '
          f'{tables} jump tables ({len(labels)} labels), {gaps} from gaps; '
          f'{len(strong - starts)} seeds were mid-function entries')


if __name__ == '__main__':
    main()
