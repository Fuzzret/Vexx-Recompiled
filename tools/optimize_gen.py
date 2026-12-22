#!/usr/bin/env python3
"""Make the generated C cheaper to run, without changing what it computes.

    py -3 tools/optimize_gen.py [IN_DIR] [OUT_DIR]
    (defaults: vexx/src/recomp/gen -> vexx/src/recomp/gen_opt)

The recompiler keeps the x87 stack in memory: every `fld`, `fmul` and `fstp`
goes through g_fp_stack[g_fp_top], and the game's maths is almost all x87.
Compilers cannot take that apart, because the index is a variable. Here the
index is known: within a stretch of straight-line code this script follows the
stack depth and gives each slot a local variable, writing back only what is
still on the stack where the stretch ends (a jump, a label something jumps to,
a call, a return, or anything the script does not recognise).

It also turns the compare idiom
    fcomp / fnstsw ax / test ah, mask / jcc
into one C comparison, and leaves out the write to ax where nothing reads it.

The rules are the exact line shapes tools.recomp prints. A line with x87 in it
that matches none of them is copied as it is, with the stack in memory.
"""
import os
import re
import sys
from collections import Counter

STAT = Counter()

LABEL = re.compile(r'^(loc_[0-9A-F]+): ;')
FUNC = re.compile(r'^void (sub_[0-9A-F]+)(?:_gen)?\(void\)$')
GOTO = re.compile(r'\bgoto (loc_[0-9A-F]+);')
# A line that leaves the straight line, or that may run other guest code.
LEAVES = re.compile(r'\b(goto|return|switch|case|RECOMP_ABI_CALL|RECOMP_I\w+|'
                    r'RECOMP_BACK_EDGE|RECOMP_STUB_HIT|RECOMP_UNIMPL|sub_[0-9A-F]+\w*|'
                    r'xbox_\w+|recomp_setjmp_slot|recomp_guest_longjmp|recomp_popfd)\b')
SLOT = r'(?:fp_top\(\)|fp_st1\(\)|g_fp_stack\[\(g_fp_top \+ \d+\) & 7\])'
SLOT_RE = re.compile(SLOT)
FPWORD = re.compile(r'\b(fp_\w+|g_fp_\w+)\b')
# Functions of the x87 value alone: safe to call on a local.
CMP = re.compile(r'^g_fp_cmp = RECOMP_FCMP\((.*)\); g_fp_cc = RECOMP_FCMP_CC\(g_fp_cmp\);((?: fp_pop\(\);)*)$')
FNSTSW = 'eax = (eax & 0xFFFF0000u) | (uint32_t)(uint16_t)(((g_fp_top & 7u) << 11) | g_fp_cc);'
SWAP = re.compile(r'^\{ double _t = (%s); (%s) = (%s); (%s) = _t; \}$' % (SLOT, SLOT, SLOT, SLOT))
DUP = re.compile(r'^\{ double _t = (%s); fp_push\(_t\); \}$' % SLOT)
PUSH = re.compile(r'^fp_push\((.*)\);$')
ASSIGN = re.compile(r'^(%s) = (.*?);((?: fp_pop\(\);)*)$' % SLOT)
READONLY = re.compile(r'^(S?MEM\w+\(.*\) = .*?;)((?: fp_pop\(\);)*)$')
TESTAH = re.compile(r'^_fa = \(uint32_t\)\(HI8\(eax\)\) & 0xFFu; _fb = \(uint32_t\)\((0x[0-9A-Fa-f]+|\d+)\) & 0xFFu;')
IFGOTO = re.compile(r'^if \((.*)\) goto (loc_[0-9A-F]+);')
FLAG_USE = re.compile(r'\b_f[ab]s?\b')


def split_top(args):
    """Split a macro's two arguments at the top-level comma."""
    depth = 0
    for i, c in enumerate(args):
        if c in '([':
            depth += 1
        elif c in ')]':
            depth -= 1
        elif c == ',' and depth == 0:
            return args[:i].strip(), args[i + 1:].strip()
    raise ValueError(args)


def slot_index(text):
    if text == 'fp_top()':
        return 0
    if text == 'fp_st1()':
        return 1
    return int(re.search(r'\+ (\d+)', text).group(1))


def strip_comment(line):
    s = line.strip()
    p = s.find('/*')
    if p >= 0 and s.endswith('*/') and s.find('/*', p + 2) < 0:
        return s[:p].rstrip(), s[p:]
    return s, ''


# Functions that reach a device's registers through a pointer, found by counting
# traps in a running game: DirectSound's HRTF writer and the USB interrupt.
MMIO_FUNCS = {'sub_001B7AA5', 'sub_001FD4C3', 'sub_001FD57D', 'sub_001FDB97'}
MMIO_CONST = re.compile(r'^(-\d+|0x[0-9A-Fa-f]+)u?$')


def is_mmio(addr, name, write=False):
    m = MMIO_CONST.match(addr)
    if m:
        va = int(m.group(1), 0) & 0xFFFFFFFF
        return 0xFE800000 <= va < 0xFE880000 or 0xFED00000 <= va < 0xFED10000 \
            or (write and 0xFEC00000 <= va < 0xFEC01000)
    return name in MMIO_FUNCS and not re.match(r'^(ebp|esp)\b', addr)


def closing(s, i):
    depth = 0
    for j in range(i, len(s)):
        depth += (s[j] == '(') - (s[j] == ')')
        if depth == 0:
            return j
    raise ValueError(s)


def mmio(line, name):
    """Device registers are read and written by a call, not by a trap."""
    if 'MEM32(' not in line:
        return line
    s, com = strip_comment(line)
    ind = line[:len(line) - len(line.lstrip())]
    was = s
    if s.startswith('MEM32('):
        e = closing(s, 5)
        if s[e + 1:e + 4] == ' = ' and s.endswith(';') and s.count(';') == 1 \
                and is_mmio(s[6:e], name, True):
            s = 'RECOMP_MMIO_W32(%s, %s);' % (s[6:e], s[e + 4:-1])
    i = 0
    while True:
        m = re.search(r'\bMEM32\(', s[i:])
        if not m:
            break
        at = i + m.start()
        e = closing(s, at + 5)
        i = at + 6
        if is_mmio(s[at + 6:e], name) and not re.match(r' [-+|&^]?= ', s[e + 1:]):
            s = s[:at] + 'RECOMP_MMIO_R32(' + s[at + 6:]
    if s == was:
        return line
    STAT['device registers'] += 1
    return ind + s + (' ' + com if com else '')


class Stack:
    """The x87 stack of one straight line: depth change and slot -> local."""

    def __init__(self, out):
        self.out = out
        self.reset()
        self.used = set()

    def reset(self):
        self.d = 0            # current top, relative to g_fp_top in memory
        self.local = {}       # virtual slot -> local variable
        self.dirty = set()

    def name(self):
        busy = set(self.local.values())
        for i in range(16):
            n = '_s%d' % i
            if n not in busy:
                self.used.add(n)
                return n
        raise RuntimeError('out of locals')

    def emit(self, s):
        self.out.append('    ' + s)

    def mem(self, v):
        v &= 7
        return 'g_fp_stack[(g_fp_top + %du) & 7u]' % v if v else 'g_fp_stack[g_fp_top]'

    def read(self, i):
        v = self.d + i
        if v not in self.local:
            n = self.name()
            self.emit('%s = %s;' % (n, self.mem(v)))
            self.local[v] = n
        return self.local[v]

    def write(self, i):
        """The local to assign to for slot i. The value is evaluated first by
        the C statement itself, so reusing the slot's own local is fine."""
        v = self.d + i
        if v not in self.local:
            self.local[v] = self.name()
        self.dirty.add(v)
        return self.local[v]

    def pop(self):
        self.local.pop(self.d, None)
        self.dirty.discard(self.d)
        self.d += 1

    def expr(self, text):
        return SLOT_RE.sub(lambda m: self.read(slot_index(m.group(0))), text)

    def flush(self):
        for v in sorted(self.dirty):
            self.emit('%s = %s;' % (self.mem(v), self.local[v]))
        self.dirty.clear()
        if self.d:
            self.emit('g_fp_top = (g_fp_top + %du) & 7u;' % (self.d & 7))
            self.local = {v - self.d: n for v, n in self.local.items()}
            self.d = 0


# fnstsw's ah after a compare: 0x01 less, 0x40 equal, 0x45 unordered, 0 greater.
# The host comparison each (mask, test) pair amounts to, NaN included.
def direct(mask, cond, a, b):
    nz = {'TEST_NZ(_fa, _fb)': True, 'TEST_Z(_fa, _fb)': False}.get(cond)
    pe = {'RECOMP_PARITY8((_fa) & (_fb))': True,
          '(!RECOMP_PARITY8((_fa) & (_fb)))': False}.get(cond)
    t = None
    if nz is not None:
        t = {0x01: '!(%s >= %s)', 0x05: '!(%s >= %s)', 0x41: '!(%s > %s)',
             0x45: '!(%s > %s)'}.get(mask)
        flip = not nz
    elif pe is not None:
        t = {0x41: '!(%s <= %s)', 0x05: '!(%s < %s)', 0x44: '!(%s == %s)'}.get(mask)
        flip = not pe
    if t is None:
        return None
    s = t % (a, b)
    return s[2:-1] if flip else s


def hand_written(name):
    """The C runtime's maths helpers are assembly and do pass a status word
    about in ax; a compiler's code never does."""
    va = int(name[4:], 16)
    return 0x116000 <= va < 0x11C000 or 0x183000 <= va < 0x187000


def eax_dead_after(lines, i, labels, strict, seen=None):
    """True when no path from line i reads the ax that fnstsw left before
    writing it. A compiler treats eax as a scratch register in this idiom, so
    a call or a return ends the search; `strict` counts those as reads."""
    if seen is None:
        seen = set()
    n = len(lines)
    while i < n:
        if i in seen:
            return True
        seen.add(i)
        if len(seen) > 1500:
            return False
        s, _ = strip_comment(lines[i])
        g = GOTO.search(s)
        if g and not s.startswith('goto'):
            if re.search(r'\b(eax|g_eax)\b', s) or not s.startswith('if ('):
                return False
            t = labels.get(g.group(1))
            if t is None or not eax_dead_after(lines, t, labels, strict, seen):
                return False
        elif g:
            t = labels.get(g.group(1))
            if t is None:
                return False
            i = t
            continue
        elif s == FNSTSW:
            return True
        elif re.search(r'\b(eax|g_eax)\b', s):
            m = re.match(r'^eax = (.*)$', s)
            return bool(s == 'POP32(esp, eax);'
                        or (m and not re.search(r'\b(eax|g_eax)\b', m.group(1))))
        elif LEAVES.search(s):
            return not strict
        i += 1
    return not strict


def optimise(name, body):
    """body: the lines between { and }. Returns the new lines."""
    before = STAT.copy()
    out, orphans = rewrite(name, body, hand_written(name))
    if orphans and not hand_written(name):
        # Some fnstsw reads the result of a compare in another stretch: the
        # condition word has to be in memory after every compare then.
        STAT.clear()
        STAT.update(before)
        out, orphans = rewrite(name, body, True)
    return out


def rewrite(name, body, keep_cc):
    orphans = 0
    labels = {}
    for i, l in enumerate(body):
        m = LABEL.match(l)
        if m:
            labels[m.group(1)] = i
    targets = set()
    for l in body:
        targets.update(GOTO.findall(l))

    out = []
    st = Stack(out)
    cmpn = None        # (a, b) locals of the last compare, while still valid
    cc_pending = False # that compare has not reached g_fp_cc in memory
    used_cmp = False
    decl_at = None

    def cc_store():
        nonlocal cc_pending
        if cc_pending:
            st.emit('g_fp_cc = RECOMP_FCMP_CC(RECOMP_FCMP(_ca, _cb));')
            cc_pending = False

    i, n = 0, len(body)
    while i < n:
        line = body[i]
        s, com = strip_comment(line)
        i += 1
        if line.lstrip().startswith('#') or 'define fp_' in line \
                or 'g_fp_top = (g_fp_top + 7u) & 7u; \\' in line \
                or line.rstrip().endswith('while (0)'):
            out.append(line)
            continue
        m = LABEL.match(line)
        if m:
            if decl_at is None:
                decl_at = len(out)
            if m.group(1) in targets:
                cc_store()
                st.flush()
                st.reset()
                cmpn = None
            out.append(line)
            continue

        # ---- the compare idiom ------------------------------------------
        if s == FNSTSW:
            if cmpn is None:
                STAT['fnstsw without its compare'] += 1
                orphans += 1
                st.flush()
                out.append(line)
                continue
            # The next statements: test ah, mask; (_fas...); if (cond) goto.
            j = i
            t = TESTAH.match(body[j].strip()) if j < n else None
            done = False
            if t and j + 2 < n and body[j + 1].strip().startswith('_fas = '):
                s2, c2 = strip_comment(body[j + 2])
                g = IFGOTO.match(s2)
                d = direct(int(t.group(1), 0), g.group(1), '_ca', '_cb') if g else None
                if d:
                    # From the jump on: the test itself is what is replaced.
                    dead = eax_dead_after(body, j + 2, labels, hand_written(name))
                    if not dead:
                        st.emit('eax = (eax & 0xFFFF0000u) | (uint32_t)(uint16_t)((((g_fp_top + %du) & 7u) << 11)'
                                ' | RECOMP_FCMP_CC(RECOMP_FCMP(_ca, _cb)));' % (st.d & 7))
                        out.append(body[j])
                        out.append(body[j + 1])
                        STAT['compare, ax kept'] += 1
                    else:
                        STAT['compare, ax dropped'] += 1
                        if flags_live(body, j + 3, labels, g.group(2)):
                            # Something later reads the test's flags.
                            st.emit('_fa = RECOMP_FCMP_CC(RECOMP_FCMP(_ca, _cb)) >> 8;'
                                    ' _fb = %s; _fas = (int32_t)(int8_t)_fa; _fbs = (int32_t)_fb;' % t.group(1))
                            STAT['compare flags kept'] += 1
                    if keep_cc:
                        cc_store()
                    cc_pending = False
                    st.flush()
                    st.emit('if (%s) goto %s; %s' % (d, g.group(2), com and '/* fcom, test ah */'))
                    i = j + 3
                    done = True
            if not done:
                STAT['compare, general'] += 1
                st.emit('eax = (eax & 0xFFFF0000u) | (uint32_t)(uint16_t)((((g_fp_top + %du) & 7u) << 11)'
                        ' | RECOMP_FCMP_CC(RECOMP_FCMP(_ca, _cb)));' % (st.d & 7))
                if keep_cc:
                    cc_store()
                cc_pending = False
            continue

        if not FPWORD.search(s):
            if LEAVES.search(s):
                cc_store()
                st.flush()
                out.append(line)
                g = GOTO.search(s)
                if not (g and s.startswith('if (')):
                    # A call may change the whole stack; after a plain goto or
                    # a return the next line is a label or dead.
                    st.reset()
                    cmpn = None
                continue
            out.append(line)
            continue

        m = CMP.match(s)
        if m:
            a, b = split_top(m.group(1))
            a, b = st.expr(a), st.expr(b)
            if 'g_fp_' not in a + b and 'fp_' not in a + b:
                st.emit('_ca = %s; _cb = %s; %s' % (a, b, com))
                used_cmp = True
                cmpn = True
                cc_pending = True
                for _ in range(m.group(2).count('fp_pop')):
                    st.pop()
                STAT['compares'] += 1
                continue
            raise RuntimeError('compare: ' + s)
        if s == 'fp_pop();':
            st.pop()
            STAT['pops'] += 1
            continue
        m = SWAP.match(s)
        if m and m.group(1) == m.group(2) and m.group(3) == m.group(4):
            x, y = slot_index(m.group(1)), slot_index(m.group(3))
            st.read(x)
            st.read(y)
            vx, vy = st.d + x, st.d + y
            st.local[vx], st.local[vy] = st.local[vy], st.local[vx]
            st.dirty.update((vx, vy))
            STAT['swaps'] += 1
            continue
        m = DUP.match(s)
        if m:
            src = st.read(slot_index(m.group(1)))
            st.d -= 1
            st.local.pop(st.d, None)
            st.emit('%s = %s; %s' % (st.write(0), src, com))
            STAT['pushes'] += 1
            continue
        m = PUSH.match(s)
        if m and 'fp_push' not in m.group(1):
            e = st.expr(m.group(1))
            if not FPWORD.search(e):
                st.d -= 1
                st.local.pop(st.d, None)
                st.emit('%s = %s; %s' % (st.write(0), e, com))
                STAT['pushes'] += 1
                continue
        m = ASSIGN.match(s)
        if m and ';' not in m.group(2):
            e = st.expr(m.group(2))
            if not re.search(r'\bfp_\w+|g_fp_(stack|top|cc|cmp)', e) :
                st.emit('%s = %s; %s' % (st.write(slot_index(m.group(1))), e, com))
                for _ in range(m.group(3).count('fp_pop')):
                    st.pop()
                STAT['arithmetic'] += 1
                continue
        m = READONLY.match(s)
        if m and ';' not in m.group(1)[:-1]:
            e = st.expr(m.group(1))
            if not re.search(r'\bfp_\w+|g_fp_(stack|top|cc|cmp)', e):
                st.emit('%s %s' % (e, com))
                for _ in range(m.group(2).count('fp_pop')):
                    st.pop()
                STAT['stores'] += 1
                continue
        # Anything else: the stack goes back to memory and the line runs as
        # the recompiler wrote it.
        STAT['left alone'] += 1
        UNKNOWN[re.sub(r'\d+', 'n', s)[:110]] += 1
        cc_store()
        st.flush()
        st.reset()
        cmpn = None
        out.append(line)

    cc_store()
    st.flush()
    decl = []
    if st.used:
        names = sorted(st.used, key=lambda x: int(x[2:]))
        decl.append('    double %s;' % ', '.join(names))
    if used_cmp:
        decl.append('    double _ca, _cb;')
    if decl:
        out[decl_at:decl_at] = decl
    return out, orphans


UNKNOWN = Counter()


def flags_live(lines, i, labels, target, seen=None):
    """Whether _fa/_fb set before line i (and before a jump to target) may be
    read before they are written again."""
    if seen is None:
        seen = set()
    todo = [i]
    if target in labels:
        todo.append(labels[target])
    while todo:
        i = todo.pop()
        while i < len(lines):
            if i in seen:
                break
            seen.add(i)
            if len(seen) > 3000:
                return True
            s, _ = strip_comment(lines[i])
            if FLAG_USE.search(s):
                # `_fa = ...` first on the line, with no flag in its value
                m = re.match(r'^(_f[ab]s?) = ([^;]*);', s)
                if not m or FLAG_USE.search(m.group(2)):
                    return True
                if m.group(1) == '_fa' and '_fb = ' in s:
                    break
                # only one of the pair written: assume the other is read
                return True
            g = GOTO.search(s)
            if g:
                t = labels.get(g.group(1))
                if t is None:
                    return True
                todo.append(t)
                if s.startswith('goto'):
                    break
            elif re.search(r'\breturn;', s) and not s.startswith('if'):
                break
            i += 1
    return False


FP_LINE = re.compile(r'^    _s\d+ = ')
MSVC_LIMIT = 800


def convert(text):
    lines = text.split('\n')
    out = []
    i = 0
    while i < len(lines):
        m = FUNC.match(lines[i])
        if not m or i + 1 >= len(lines) or lines[i + 1] != '{':
            out.append(lines[i])
            i += 1
            continue
        end = i + 2
        while lines[end] != '}':
            end += 1
        out += lines[i:i + 2]
        body = [mmio(l, m.group(1)) for l in lines[i + 2:end]]
        new = optimise(m.group(1), body)
        if sum(1 for l in new if FP_LINE.match(l)) > MSVC_LIMIT:
            # cl /O2 does not get through these in any reasonable time.
            STAT['kept as it was for MSVC'] += 1
            out += ['#if defined(_MSC_VER) && !defined(__clang__)'] + body + ['#else'] + new + ['#endif']
        else:
            out += new
        out.append('}')
        STAT['functions'] += 1
        i = end + 1
    return '\n'.join(out)


TYPES = [
    # Newer copies of the header already have these three.
    ('extern RECOMP_TLS uint32_t g_eax, g_ecx, g_edx, g_esp;\nextern RECOMP_TLS uint32_t g_ebx, g_esi, g_edi;', True),
    ('extern RECOMP_TLS int g_fp_top;', True),
    ('#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + g_xbox_mem_offset)', False),
]


DISP = re.compile(r'\b(S?MEM(?:8|16|32|64)|MEMF|MEMD)\(([^()]*?[^()\s]) ([+-]) (0x[0-9A-Fa-f]+|\d+)\)')


def displacements(text):
    """MEM32(eax + 0x28) -> MEM32_D(eax, 0x28).

    x86 adds the displacement in 32 bits, which the host can only do with an
    instruction of its own; added in 64 bits it is part of the load. The two
    differ when the sum wraps, so when the pointer itself lies within the
    displacement of 0 or of 4 GB. Neither end is memory a game can use. Large
    displacements are left alone: there the constant is the pointer and the
    register an index, which may well be negative.
    """
    def sub(m):
        d = int(m[4], 0)
        if d == 0 or d >= 0x1000 or not re.search(r'[a-z_]', m[2]):
            return m[0]
        STAT['small displacements'] += 1
        return '%s_D(%s, %s%s)' % (m[1], m[2], '-' if m[3] == '-' else '', m[4])
    return DISP.sub(sub, text)


def types_header(text):
    if 'RECOMP_FIXED_REGS' not in text:
        for old, regs in TYPES:
            assert text.count(old) == 1, old
            if regs:
                new = '#ifndef RECOMP_FIXED_REGS   /* else recomp_host_regs.h has them */\n%s\n#endif' % old
            else:
                new = ('#ifdef RECOMP_FIXED_BASE   /* in a register: see recomp_host_regs.h */\n'
                       '#define XBOX_PTR(addr) ((uintptr_t)(uint32_t)(addr) + (uintptr_t)g_guest_base)\n'
                       '#else\n%s\n#endif' % old)
            text = text.replace(old, new)
    # Guest memory is volatile unless a build says otherwise (-DRECOMP_MEM_VOL=).
    old = '/** Read/write N bytes at a flat Xbox memory address. */'
    assert text.count(old) == 1
    text = text.replace(old, '''#ifndef RECOMP_MEM_VOL
#define RECOMP_MEM_VOL volatile
#endif
''' + old)
    text, n = re.subn(r'\(\*\(volatile (\w+ *\*\)XBOX_PTR)', r'(*(RECOMP_MEM_VOL \1', text)
    assert n == 9, n
    # The same with a small displacement kept apart, for the host's addressing
    # mode: see displacements().
    disp = ''.join('#define %s_D(addr, d) (*(RECOMP_MEM_VOL %s *)XBOX_PTR_D(addr, d))\n' % (m, t)
                   for m, t in (('MEM8', 'uint8_t'), ('MEM16', 'uint16_t'), ('MEM32', 'uint32_t'),
                                ('SMEM8', 'int8_t'), ('SMEM16', 'int16_t'), ('SMEM32', 'int32_t'),
                                ('SMEM64', 'int64_t'), ('MEMF', 'float'), ('MEMD', 'double')))
    old = '/** Signed memory reads. */'
    assert text.count(old) == 1
    text = text.replace(old, '#define XBOX_PTR_D(addr, d) (XBOX_PTR(addr) + (intptr_t)(d))\n' + disp + '\n' + old)
    old = '#define RECOMP_FP_PC(x) ('
    assert text.count(old) == 1
    # Rounding every result to 24 bits is for a game that sets the x87 to
    # single precision. Vexx never does; the check says so if that is wrong.
    text = text.replace(old, '''void recomp_fp_single_precision(void);
#define RECOMP_FP_CW_CHECK() do { if (!(g_fp_control_word & 0x300u)) recomp_fp_single_precision(); } while (0)
#define RECOMP_FP_PC(x) ((double)(x))
#define RECOMP_FP_PC_CHECKED(x) (''')
    old = '/** Signed memory reads. */'
    assert text.count(old) == 1
    return text.replace(old, '''/* A device register, or a pointer that may be one: see xbox_MmioRead32. */
uint32_t xbox_MmioRead32(uint32_t va);
void xbox_MmioWrite32(uint32_t va, uint32_t value);
static inline uint32_t recomp_mmio_r32(uint32_t va)
{
    return va >= 0xFD000000u ? xbox_MmioRead32(va) : MEM32(va);
}
static inline void recomp_mmio_w32(uint32_t va, uint32_t v)
{
    if (va >= 0xFD000000u) xbox_MmioWrite32(va, v);
    else MEM32(va) = v;
}
#define RECOMP_MMIO_R32(addr) recomp_mmio_r32((uint32_t)(addr))
#define RECOMP_MMIO_W32(addr, v) recomp_mmio_w32((uint32_t)(addr), (uint32_t)(v))

''' + old)


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    src = sys.argv[1] if len(sys.argv) > 1 else os.path.join(root, 'vexx', 'src', 'recomp', 'gen')
    dst = sys.argv[2] if len(sys.argv) > 2 else os.path.join(root, 'vexx', 'src', 'recomp', 'gen_opt')
    os.makedirs(dst, exist_ok=True)
    names = sorted(f for f in os.listdir(src) if f.endswith(('.c', '.h')))
    for old in os.listdir(dst):
        if old.endswith(('.c', '.h')) and old not in names:
            os.remove(os.path.join(dst, old))
    for f in names:
        with open(os.path.join(src, f), encoding='utf-8', newline='') as fh:
            text = fh.read()
        crlf = '\r\n' in text
        text = text.replace('\r\n', '\n')
        if re.match(r'recomp_\d+\.c$', f):
            text = displacements(convert(text))
            text = re.sub(r'(?m)^(\s*g_fp_control_word = [^;]*;)', r'\1 RECOMP_FP_CW_CHECK();', text)
        elif f == 'recomp_types.h':
            text = types_header(text)
        if crlf:
            text = text.replace('\n', '\r\n')
        path = os.path.join(dst, f)
        # Unchanged files keep their time, so a rebuild skips them.
        if os.path.exists(path):
            with open(path, encoding='utf-8', newline='') as fh:
                if fh.read() == text:
                    continue
        with open(path, 'w', encoding='utf-8', newline='') as fh:
            fh.write(text)
    for k, v in sorted(STAT.items()):
        print('  %-32s %d' % (k, v))
    for k, v in UNKNOWN.most_common(25):
        print('  %6d  %s' % (v, k))


if __name__ == '__main__':
    main()
