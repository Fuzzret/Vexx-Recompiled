#!/usr/bin/env python3
"""Check that gen_opt does what gen does, function by function (Windows, MSVC).

    py -3 tools/gen_check/check.py WORK_DIR [GEN_A GEN_B]

Builds check.c with each set of generated code in WORK_DIR and compares what
they print. Prints the functions that differ; exit code 1 if there are any.
"""
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
JOBS = 8


def prepare(gen, out, count):
    os.makedirs(out, exist_ok=True)
    enter = set()
    names = []
    for f in sorted(os.listdir(gen)):
        if not f.endswith(('.c', '.h')):
            continue
        text = open(os.path.join(gen, f), encoding='utf-8').read()
        if f == 'recomp_types.h':
            text = re.sub(r'(?s)#ifdef RECOMP_FIXED_BASE.*?#else\n(.*?)#endif', r'\1', text)
            text = text.replace('va >= 0xFD000000u', '0')
            text = re.sub(r'#define XBOX_PTR_D\(addr, d\).*',
                          '#define XBOX_PTR_D(addr, d) test_ptr((uint32_t)(addr) + (uint32_t)(d))', text)
            text, n = re.subn(r'#define XBOX_PTR\(addr\).*', 'uintptr_t test_ptr(uint32_t addr);\nvoid test_call(uint32_t va);\n'
                              'void test_push(void);\nvoid test_pop(void);\nint test_slot(int i);\n'
                              '#define XBOX_PTR(addr) test_ptr((uint32_t)(addr))', text)
            assert n == 1
            # The macro reads its operands several times; once is enough to compare.
            text, n = re.subn(r'#define RECOMP_FCMP\(a, b\).*', 'static __inline int test_fcmp(double a, double b)'
                              ' { return (a != a || b != b) ? 2 : a < b ? -1 : a > b ? 1 : 0; }\n'
                              '#define RECOMP_FCMP(a, b) test_fcmp((a), (b))', text)
            assert n == 1
            text, n = re.subn(r'#define RECOMP_ABI_CALL\(va, fn\) \(fn\)\(\)', '#define RECOMP_ABI_CALL(va, fn) test_call(va)', text)
            assert n == 1
            text = text.replace('#ifdef RECOMP_GENERATED_CODE\n#define eax', '''#undef RECOMP_ICALL
#undef RECOMP_ICALL_SAFE
#undef RECOMP_ICALL_SAFE_CC
#undef RECOMP_ICALL_SAFE_AT
#undef RECOMP_ICALL_SAFE_AT_CC
#undef RECOMP_ITAIL
#define RECOMP_ICALL(v) test_call(v)
#define RECOMP_ICALL_SAFE(v, e) ((void)(e), test_call(v))
#define RECOMP_ICALL_SAFE_CC(v, e) ((void)(e), test_call(v))
#define RECOMP_ICALL_SAFE_AT(v, e, s) ((void)(e), test_call(v))
#define RECOMP_ICALL_SAFE_AT_CC(v, e, s) ((void)(e), test_call(v))
#define RECOMP_ITAIL(v) test_call(v)
#ifdef RECOMP_GENERATED_CODE
#define eax''')
            assert '#define RECOMP_ITAIL(v)' in text
        if count and re.match(r'recomp_\d+\.c$', f):
            text = text.replace('g_fp_top = (g_fp_top + 7u) & 7u; \\', 'test_push(); g_fp_top = (g_fp_top + 7u) & 7u; \\')
            text = text.replace('#define fp_pop() (g_fp_top', '#define fp_pop() (test_pop(), g_fp_top')
            text = text.replace('#define fp_top() g_fp_stack[g_fp_top]', '#define fp_top() fp_st(0)')
            text = text.replace('g_fp_stack[(g_fp_top + (i)) & 7u]', 'g_fp_stack[(g_fp_top + test_slot(i)) & 7u]')
            text = re.sub(r'g_fp_stack\[\(g_fp_top \+ (\d+)\) & 7\]', r'fp_st(\1)', text)
        if f == 'recomp_dispatch.c':
            text = re.sub(r'^static (?=(const )?(size_t|\w+) g_recomp_table)', '', text, flags=re.M)
        enter.update(re.findall(r'\bsub_[0-9A-F]+_enter\b', text))
        names.append(f)
        path = os.path.join(out, f)
        if not (os.path.exists(path) and open(path, encoding='utf-8').read() == text):
            open(path, 'w', encoding='utf-8', newline='\n').write(text)
    defined = set()
    used = set()
    for f in names:
        if f.endswith('.c'):
            t = open(os.path.join(out, f), encoding='utf-8').read()
            defined.update(re.findall(r'^void (sub_[0-9A-F]+(?:_gen)?)\(void\)', t, re.M))
            used.update(re.findall(r'\b(sub_[0-9A-F]+(?:_gen)?)\b(?=\(\);|\s*\})', t))
    with open(os.path.join(out, 'stubs.c'), 'w') as fh:
        fh.write('void test_call(unsigned va);\n')
        for e in sorted(enter):
            fh.write('void %s(void) {}\n' % e)
        for u in sorted(used - defined):
            fh.write('void %s(void) { test_call(0x%su); }\n' % (u, u[4:12]))
    return [f for f in names if f.endswith('.c')] + ['stubs.c']


def build(gen, out, count):
    files = prepare(gen, out, count)
    vswhere = os.path.expandvars(r'%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe')
    vs = subprocess.check_output([vswhere, '-latest', '-products', '*', '-property', 'installationPath'], text=True).strip()
    with open(os.path.join(out, 'cl.rsp'), 'w') as fh:
        fh.write('/nologo /Od /MP%d /bigobj /w /I. /Fecheck.exe "%s" %s /link /STACK:16777216\n'
                 % (JOBS, os.path.join(HERE, 'check.c'), ' '.join(files)))
    bat = os.path.join(out, 'b.bat')
    with open(bat, 'w') as fh:
        fh.write('@call "%s\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul\n@cd /d "%s"\n@cl @cl.rsp > cl.log\n' % (vs, out))
    if subprocess.call(['cmd', '/c', bat]) != 0:
        print(open(os.path.join(out, 'cl.log'), errors='replace').read()[-3000:])
        sys.exit(2)


def run(out, part, seeds):
    res = {}
    i = part
    while True:
        p = subprocess.run([os.path.join(out, 'check.exe'), str(i), str(JOBS), str(seeds)], capture_output=True, text=True)
        last = None
        for l in p.stdout.splitlines():
            f = l.split()
            if len(f) == seeds + 2 and f[0].isdigit():
                res[f[1]] = f[2:]
                last = int(f[0])
            elif 'hangs' in l:
                res[f[0]] = 'hangs'
        if p.returncode != 77:
            if p.returncode:
                print('part', part, 'ended with', p.returncode, 'after', last)
            return res
        i = (last + JOBS if last is not None else i) + JOBS


def main():
    work = os.path.abspath(sys.argv[1])
    gens = sys.argv[2:4] if len(sys.argv) > 3 else [os.path.join(ROOT, 'vexx', 'src', 'recomp', g) for g in ('gen', 'gen_opt')]
    seeds = int(os.environ.get('SEEDS', '14'))
    outs = [os.path.join(work, x) for x in ('a', 'b')]
    for g, o in zip(gens, outs):
        build(g, o, o is outs[0])
    results = []
    with ThreadPoolExecutor(JOBS * 2) as ex:
        fut = [[ex.submit(run, o, p, seeds) for p in range(JOBS)] for o in outs]
        for fs in fut:
            r = {}
            for f in fs:
                r.update(f.result())
            results.append(r)
    a, b = results
    diff, hang, unchecked = [], 0, []
    for k in sorted(set(a) | set(b)):
        x, y = a.get(k), b.get(k)
        if x == y == 'hangs':
            hang += 1
        elif not isinstance(x, list) or not isinstance(y, list):
            diff.append(k)
        else:
            good = [i for i, h in enumerate(x) if not h.endswith('!')]
            if not good:
                unchecked.append(k)
            elif any(x[i] != y[i] for i in good):
                diff.append(k)
    print('%d functions: %d hang in both, %d without a valid run, %d differ' % (len(a), hang, len(unchecked), len(diff)))
    print('  no valid run:', ' '.join(unchecked[:40]))
    for k in diff[:60]:
        print('  sub_%s %s' % (k, [i for i, h in enumerate(a[k]) if h != b[k][i] and not h.endswith('!')]
                               if isinstance(a.get(k), list) and isinstance(b.get(k), list) else 'missing in one'))
    sys.exit(1 if diff else 0)


if __name__ == '__main__':
    main()
