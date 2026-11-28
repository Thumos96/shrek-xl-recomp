"""Guest registers in C locals.

The translator writes every guest register access as c->r[N], c->f[N], c->cr[N] and so
on. The C compiler cannot keep any of them in a host register across a guest store: a
store goes through a uint8_t pointer into guest memory, which may alias anything, so
every instruction reloads its operands from the CPU structure and writes its result
back. This pass rewrites one emitted function so that the registers it uses live in
locals, which the compiler can allocate, and the CPU structure is brought up to date
only where something else can look at it.

What can look at it is anything handed `c`: a call to another recompiled function or
call_indirect, a runtime helper (hle_*, unimpl), the interrupt poll on a back-edge's slow
path, the idle hint, and the return. Around each of those the registers that may differ
from the structure are stored back (FLUSH) and, after it, the registers that may be read
before they are next assigned are loaded again (RELOAD); the entry loads only those read
before being assigned too. Both sets come from two passes over the function's labels and
gotos (_prune): stored back and loaded again were every register the function writes and
uses, some thirty each way at every call in a large function, and that was a sixth of the
guest thread's time in the recompiled code. options.txt regcache_full goes back to that.
That keeps the function's behaviour exactly what it was: the structure holds
the true value whenever anything but this function's own code runs, and the locals hold
it otherwise. A statement that calls something with `c` is left as it was, on the
structure, between a FLUSH and a RELOAD, so whatever the callee does to the registers
is what the function goes on with.

The back-edge count is cached the same way, in vc_ (a function with back-edges only): the
interrupt check counts in the local, which is stored to g_vcount with the registers, and
every guest memory access becomes its _V form (runtime/recomp.h), which stores it before an
access leaves main RAM -- a hardware register reads and schedules by the time.

Two exceptions are made inline because they are hot and touch only known registers: the
paired-single quantised load and store, whose float format path is a plain load or store
and whose integer path calls out with only the one register in the structure.

A function holding a setjmp (an exception landing pad, the context switch's resume point)
is left alone: a longjmp back into it would find locals the C standard leaves
indeterminate.
"""
import re

# Calls that receive c but are handled here rather than as barriers.
NOT_BARRIERS = {'psq_load', 'psq_store', 'FPSCR_READ'}
# Macros that read or write registers inside themselves through c: a statement using one
# stays on the structure.
BARRIER_MACROS = ('SET_CR(', 'GET_XER(', 'SET_XER(', 'SET_OV(')
SKIP = re.compile(r'GCN_SETJMP|eh_sjlj|hle_context_jmpbuf')
CALL_C = re.compile(r'\b([A-Za-z_]\w*)\(c[,)]')


def _args(s, i):
    """s[i] is '('. Returns (list of top-level argument strings, index after ')')."""
    depth = 0
    args, cur = [], []
    j = i
    while j < len(s):
        ch = s[j]
        if ch == '(':
            depth += 1
            if depth > 1:
                cur.append(ch)
        elif ch == ')':
            depth -= 1
            if depth == 0:
                args.append(''.join(cur).strip())
                return args, j + 1
            cur.append(ch)
        elif ch == ',' and depth == 1:
            args.append(''.join(cur).strip())
            cur = []
        else:
            cur.append(ch)
        j += 1
    raise ValueError('unbalanced parentheses in ' + s)


def _expand(s, name, fn):
    """Replace every call of macro `name` in s by fn(args), innermost first."""
    pat = re.compile(r'\b' + name + r'\(')
    while True:
        # The last match is the innermost of any nesting, or a later sibling: either way
        # its arguments hold no further call of the same macro.
        ms = list(pat.finditer(s))
        if not ms:
            return s
        m = ms[-1]
        args, end = _args(s, m.end() - 1)
        s = s[:m.start()] + fn(args) + s[end:]


def _cr_macros(s):
    """CRB, SET_CRB, SET_CR0 and GET_CR spelled out on c->cr[...], so that they are
    rewritten with the rest."""
    def crb(a):
        n = int(a[0])
        return f'((c->cr[{n >> 2}] >> {3 - (n & 3)}) & 1)'

    def set_crb(a):
        n = int(a[0])
        f, sh = n >> 2, 3 - (n & 3)
        return (f'do {{ c->cr[{f}] = (uint8_t)((c->cr[{f}] & ~{1 << sh}) | ((!!({a[1]})) << {sh})); }} '
                f'while (0)')

    def set_cr0(a):
        return f'(c->cr[0] = CMPS((int32_t)({a[0]}), 0))'

    def get_cr(a):
        return '(' + ' | '.join(f'((uint32_t)c->cr[{i}] << {28 - 4 * i})' for i in range(8)) + ')'
    s = _expand(s, 'CRB', crb)
    s = _expand(s, 'SET_CRB', set_crb)
    s = _expand(s, 'SET_CR0', set_cr0)
    s = _expand(s, 'GET_CR', get_cr)
    # The compares read XER[SO] on every use; spelled out, it is a local like the rest.
    # As in recomp.h: the three flags side by side, not a chain of selects.
    s = _expand(s, 'CMPS', lambda a: f'((uint8_t)(((({a[0]}) < ({a[1]})) << 3) | ((({a[0]}) > ({a[1]})) << 2) '
                                     f'| ((({a[0]}) == ({a[1]})) << 1) | c->xer_so))')
    s = _expand(s, 'CMPU', lambda a: f'((uint8_t)((((uint32_t)({a[0]}) < (uint32_t)({a[1]})) << 3) | '
                                     f'(((uint32_t)({a[0]}) > (uint32_t)({a[1]})) << 2) | '
                                     f'(((uint32_t)({a[0]}) == (uint32_t)({a[1]})) << 1) | c->xer_so))')
    return s


def _psq(s):
    def load(a):
        ea, d, w, g = a[1], int(a[2]), a[3], a[4]
        return (f'do {{ if (LIKELY(((c->gqr[{g}] >> 16) & 7) < 4)) {{ c->f[{d}].d = LDF32({ea}); '
                f'c->ps1[{d}] = ({w}) ? 1.0 : LDF32(({ea}) + 4); }} else {{ @SAVE_F{d}@ @SYNC_V@ '
                f'psq_load_quantised(c, {ea}, {d}, {w}, {g}); @LOAD_F{d}@ }} }} while (0)')

    def store(a):
        ea, d, w, g = a[1], int(a[2]), a[3], a[4]
        return (f'do {{ if (LIKELY((c->gqr[{g}] & 7) < 4)) {{ STF32({ea}, c->f[{d}].d); '
                f'if (!({w})) STF32(({ea}) + 4, c->ps1[{d}]); }} else {{ @SAVE_F{d}@ @SYNC_V@ '
                f'psq_store_quantised(c, {ea}, {d}, {w}, {g}); }} }} while (0)')
    s = _expand(s, 'psq_load', load)
    s = _expand(s, 'psq_store', store)
    return s


SUBS = [
    (re.compile(r'c->r\[(\d+)\]'), r'r_\1'),
    (re.compile(r'c->f\[(\d+)\]'), r'f_\1'),
    (re.compile(r'c->ps1\[(\d+)\]'), r'p_\1'),
    (re.compile(r'c->cr\[(\d+)\]'), r'cr_\1'),
    (re.compile(r'c->ctr\b'), 'ctr_'),
    (re.compile(r'c->xer_ca\b'), 'ca_'),
    (re.compile(r'c->xer_so\b'), 'so_'),
]
LOCAL = re.compile(r'\b(r_\d+|f_\d+|p_\d+|cr_\d+|ctr_|ca_|so_|vc_)\b')
WRITTEN = re.compile(r'\b(r_\d+|f_\d+|p_\d+|cr_\d+|ctr_|ca_|so_|vc_)(?:\.[du])?\s*'
                     r'(?:=(?!=)|[-+*/%&|^]=|<<=|>>=|\+\+|--)')
PREINC = re.compile(r'(?:\+\+|--)\s*(r_\d+|ctr_|ca_|vc_)\b')
# Guest memory accesses, which in a function keeping the back-edge count in vc_ become their
# _V forms (runtime/recomp.h): those bring g_vcount up to date before leaving main RAM.
MEM_V = re.compile(r'\b(LD32|LD16|LDS16|LD8|LD32BR|LD16BR|LD64|LDF32|ST32|ST16|ST8|ST32BR|ST16BR|ST64|STF32)\(')


def _decl(name):
    k = name.split('_')[0]
    struct = {'r': f'c->r[{name[2:]}]', 'f': f'c->f[{name[2:]}]', 'p': f'c->ps1[{name[2:]}]',
              'cr': f'c->cr[{name[3:]}]', 'ctr': 'c->ctr', 'ca': 'c->xer_ca', 'so': 'c->xer_so',
              'vc': 'g_vcount'}[k]
    ctype = {'r': 'uint32_t', 'f': 'FPR', 'p': 'double', 'cr': 'uint8_t', 'ctr': 'uint32_t', 'ca': 'uint8_t', 'so': 'uint8_t',
             'vc': 'uint64_t'}[k]
    return ctype, struct


def _order(name):
    k, _, n = name.partition('_')
    return ({'r': 0, 'f': 1, 'p': 2, 'cr': 3, 'ctr': 4, 'ca': 5, 'so': 6, 'vc': 7}[k], int(n) if n else 0)


GOTO = re.compile(r'\bgoto\s+(L_[0-9A-F]+)\s*;')
LABEL = re.compile(r'^\s*(L_[0-9A-F]+):')
DEF = re.compile(r'^(r_\d+|f_\d+|p_\d+|cr_\d+|ctr_|ca_|so_|vc_)(?:\.[du])?\s*=(?!=)(.*)$', re.S)
CONTROL = re.compile(r'\bif\s*\(|\bgoto\b|\bswitch\b|\bRET\(|@|\breturn\b|\bwhile\b|\bfor\s*\(')


def _statements(line):
    """A line's statements in order, split at top-level semicolons and braces."""
    out, cur, depth = [], [], 0
    for ch in line:
        if ch == '(':
            depth += 1
        elif ch == ')':
            depth -= 1
        if depth == 0 and ch in ';{}':
            t = ''.join(cur).strip()
            if t:
                out.append(t)
            cur = []
        else:
            cur.append(ch)
    t = ''.join(cur).strip()
    if t:
        out.append(t)
    return out


def _uses_kills(line):
    """The locals a line reads before it writes them, and those it surely overwrites. A
    line with any control flow in it (a condition, a jump, a return, a slow path) kills
    nothing and reads everything it mentions: only a straight run of assignments is taken
    apart, statement by statement, and only `x = ...` overwrites x (`x += ...` and the
    like read it first, and match no DEF)."""
    names = set(LOCAL.findall(line))
    if CONTROL.search(line):
        return names, set()
    uses, kills = set(), set()
    for st in _statements(line):
        m = DEF.match(st)
        reads = LOCAL.findall(m.group(2)) if m else LOCAL.findall(st)
        uses.update(n for n in reads if n not in kills)
        if m:
            kills.add(m.group(1))
    return uses, kills


def _prune(out, barrier, used, written_by_line, entries):
    """The registers each flush must store and each reload must load, from two passes over
    the function's control flow (labels and gotos; every line may also fall through to the
    next, which only adds paths).

    Dirty, forwards: the registers whose local may differ from the structure. None is at
    entry or after a call statement's flush. A flush stores the dirty ones.
    Live, backwards: the registers whose local may be read before it is next assigned --
    including by a flush, which reads what it stores, so that a local left stale after a
    call (not reloaded, being dead there) is never written back over what the call left.
    A reload loads the live ones, and the entry the ones live there. A call statement that
    can jump out before its reload (a jump table) keeps everything live through it.
    Returns None for a shape it does not follow (a jump to a label it cannot find)."""
    n = len(out)
    label_at = {}
    for i, line in enumerate(out):
        m = LABEL.match(line)
        if m:
            label_at[m.group(1)] = i
    succ = []
    for i, line in enumerate(out):
        targets = GOTO.findall(line)
        if any(t not in label_at for t in targets):
            return None
        s = set(label_at[t] for t in targets)
        if i + 1 < n:
            s.add(i + 1)
        succ.append(s)
    pred = [set() for _ in range(n)]
    for i, s in enumerate(succ):
        for j in s:
            pred[j].add(i)
    starts = {0} | set(label_at[e] for e in entries if e in label_at)

    # Dirty, forwards. A line not yet reached contributes nothing to its successors.
    dout = [None] * n
    din = [set() for _ in range(n)]
    work = sorted(starts, reverse=True)
    seen = set(work)
    while work:
        i = work.pop()
        new_in = set()
        for p in pred[i]:
            if dout[p] is not None:
                new_in |= dout[p]
        din[i] = new_in
        o = set() if barrier[i] else (new_in | written_by_line[i])
        if o != dout[i] or i not in seen:
            seen.add(i)
            dout[i] = o
            work.extend(succ[i])
    flush = [din[i] if barrier[i] else (din[i] | written_by_line[i]) for i in range(n)]

    # Live, backwards.
    uk = [None if barrier[i] else _uses_kills(out[i]) for i in range(n)]
    lin = [set() for _ in range(n)]
    lout = [set() for _ in range(n)]
    work = list(range(n))
    while work:
        i = work.pop()
        o = set()
        for j in succ[i]:
            o |= lin[j]
        lout[i] = o
        if barrier[i]:
            new = set(flush[i])
            if GOTO.search(out[i]):
                new |= o
        else:
            uses, kills = uk[i]
            new = uses | (o - kills)
            if '@FLUSH@' in out[i]:
                new |= flush[i]
            for d in re.findall(r'@SAVE_F(\d+)@', out[i]):
                new |= {f'f_{d}', f'p_{d}'}
        new &= used
        if new != lin[i]:
            lin[i] = new
            work.extend(pred[i])
    entry_live = set()
    for k in starts:
        entry_live |= lin[k]
    reload = [lout[i] & used for i in range(n)]
    return flush, reload, entry_live


def cache_registers(body, entries=(), prune=True):
    """body: the function's lines after its ENTER and entry switch (labels and one line per
    instruction); entries: the labels the entry switch jumps to. Returns (declarations, new
    body), or None to leave the function as is. prune=False stores every register the
    function writes at each flush and loads every one it uses at each reload and at entry,
    as before the dataflow passes (options.txt regcache_full)."""
    text = '\n'.join(body)
    if SKIP.search(text):
        return None
    # A function with back-edges keeps their count in vc_ (runtime/recomp.h, LD32_V).
    count_edges = 'IRQ_CHECK()' in text
    out = []
    barrier = []
    for line in body:
        line = _cr_macros(line)
        calls = [m.group(1) for m in CALL_C.finditer(line)]
        is_barrier = any(n not in NOT_BARRIERS for n in calls) or any(b in line for b in BARRIER_MACROS)
        if not is_barrier:
            line = _psq(line)
            if count_edges:
                line = line.replace('IRQ_CHECK()',
                                    'do { if (UNLIKELY(++vc_ >= g_vlimit)) { @FLUSH@ irq_poll(c); @RELOAD@ } } while (0)')
                line = MEM_V.sub(lambda m: m.group(1) + '_V(vc_, ', line)
                line = line.replace('@SYNC_V@', 'g_vcount = vc_;')
            else:
                line = line.replace('@SYNC_V@', '')
            line = line.replace('IDLE_CHECK()', 'do { @FLUSH@ idle_hint(c); @RELOAD@ } while (0)')
            line = line.replace('RET()', 'do { @FLUSH@ RET(); } while (0)')
            for pat, rep in SUBS:
                line = pat.sub(rep, line)
        out.append(line)
        barrier.append(is_barrier)
    used, written = set(), set()
    written_by_line = []
    for line, b in zip(out, barrier):
        w = set()
        if not b:
            used.update(LOCAL.findall(line))
            w.update(m.group(1) for m in WRITTEN.finditer(line))
            w.update(PREINC.findall(line))
            # A psq load writes its register; a psq call out needs it in the structure.
            for d in re.findall(r'@SAVE_F(\d+)@', line):
                used.update((f'f_{d}', f'p_{d}'))
            for d in re.findall(r'@LOAD_F(\d+)@', line):
                w.update((f'f_{d}', f'p_{d}'))
        written_by_line.append(w)
        written |= w
    if not used:
        return None
    written_by_line = [w & used for w in written_by_line]
    order = lambda names: sorted(names, key=_order)
    pruned = _prune(out, barrier, used, written_by_line, entries) if prune else None
    if pruned is None:
        all_w = set(written) & used
        flush_at = [all_w] * len(out)
        reload_at = [set(used)] * len(out)
        entry_live = set(used)
    else:
        flush_at, reload_at, entry_live = pruned
    st = lambda names: ' '.join(f'{_decl(n)[1]} = {n};' for n in order(names))
    ld = lambda names: ' '.join(f'{n} = {_decl(n)[1]};' for n in order(names))
    zero = {'uint32_t': '0', 'FPR': '{0}', 'double': '0', 'uint8_t': '0', 'uint64_t': '0'}
    decls = [f'\t{_decl(n)[0]} {n} = {_decl(n)[1] if n in entry_live else zero[_decl(n)[0]]};'
             for n in order(used)]
    res = []
    for i, (line, b) in enumerate(zip(out, barrier)):
        flush, reload = st(flush_at[i]), ld(reload_at[i])
        if b:
            # The statement runs on the structure: bring it up to date, then take back
            # whatever the call left there. A label at the head of the line stays first.
            m = re.match(r'^(\s*(?:L_[0-9A-F]+:\s*)?)(.*)$', line)
            line = f'{m.group(1)}{{ {flush} }} {m.group(2)} {{ {reload} }}' if flush or reload else line
        else:
            line = line.replace('@FLUSH@', flush).replace('@RELOAD@', reload)
            line = re.sub(r'@SAVE_F(\d+)@', lambda m: f'c->f[{m.group(1)}] = f_{m.group(1)}; '
                          f'c->ps1[{m.group(1)}] = p_{m.group(1)};', line)
            line = re.sub(r'@LOAD_F(\d+)@', lambda m: f'f_{m.group(1)} = c->f[{m.group(1)}]; '
                          f'p_{m.group(1)} = c->ps1[{m.group(1)}];', line)
        res.append(line)
    return decls, res
