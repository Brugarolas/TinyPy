#!/usr/bin/env python3
"""Differential fuzzer of dicts and sets against CPython.

    python3 tools/dictfuzz.py build-mimalloc-jit/release-clang-arm64/bin/tinypy [--seed N] [--count N]

Each program is a random sequence of operations on small dicts and sets (the
storage shapes of PyDict.c: no key, one key, the joined block, separate
buffers, and every step between them; int, string, float, bool, None, tuple
keys, and objects with their own __hash__ and __eq__), in straight-line code
and inside hot functions. It is run under CPython (the interpreter running
this script) and under every EXE, plain and under the collector's stress
modes and JIT fuel: the outputs must be equal.

Without --seed one is picked, and printed at the start. A failure prints the
seed and the number of its program, the command that runs that one program
again, and keeps the program; the exit status is 1.

    --count N     programs to generate (default 50)
    --only I      program number I of the seed and no other
    --modes A,B   of plain, majors, minors, fuel (default: all four)
    --keep DIR    where failing programs are left (default: a temporary directory)
"""
import argparse, os, random, subprocess, sys, tempfile

HEAD = '''
class K:
    def __init__(self, v): self.v = v
    def __hash__(self): return [self.v % 3][0]
    def __eq__(self, o): return type(o) is K and [self.v][0] == o.v
    def __repr__(self): return 'K%d' % self.v
KS = [K(i) for i in range(6)]
class E:
    # equal to the int or the string it holds, with its hash: found where that key is
    def __init__(self, v): self.v = v
    def __hash__(self): return hash(self.v)
    def __eq__(self, o): return (type(o) is E and o.v == self.v) or (type(o) is type(self.v) and o == self.v)
    def __repr__(self): return 'E(%r)' % (self.v,)
EQ = [E(8), E(16), E('a'), E('a much longer key than the others')]
out = []
def rec(*a): out.append(repr(a))
def show(d): return (len(d), list(d.items()))
def sshow(s): return (len(s), sorted(s))
'''
INT_KEYS = [0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 24, 32, 40, 64, -1, -8, 1 << 33]
STR_KEYS = ['a', 'b', 'c', 'dd', 'eee', 'ffffffff', 'a much longer key than the others']

def key(rnd, hot):
    r = rnd.random()
    if hot and r < 0.5: return rnd.choice(['i', 'i + 8', 'i + 16', 'i * 16', 'i % 3', 'i % 5 * 8', '-i', 'i + %d' % rnd.randint(1, 40)])
    if r < 0.50: return repr(rnd.choice(INT_KEYS))
    if r < 0.78: return repr(rnd.choice(STR_KEYS))
    if r < 0.86: return 'KS[%d]' % rnd.randint(0, 5)
    # Floats equal to ints, or not; True is equal to 1. Never a float equal to a bool (1.0, 0.0):
    # TinyPy says 1.0 != True, so a dict with both has two keys there and one in CPython.
    if r < 0.91: return rnd.choice(['8.0', '16.0', '2.5', '-1.0', '3.0', '-8.0'])
    if r < 0.94: return rnd.choice(['True', 'None'])
    if r < 0.97: return 'EQ[%d]' % rnd.randint(0, 3)
    return '(%d, %r)' % (rnd.randint(0, 2), rnd.choice('xy'))

def ikey(rnd, hot):
    if hot and rnd.random() < 0.5: return rnd.choice(['i', 'i + 8', 'i + 16', 'i % 4', 'i * 8'])
    return repr(rnd.choice(INT_KEYS))

def value(rnd, hot):
    return rnd.choice(['i', 'None', '"v"', '[i]', 'i * 2.5', '(i, i)']) if hot else rnd.choice(['1', 'None', '"v"', '[1, 2]', '2.5', '(1, 2)', 'KS[0]'])

def op(rnd, hot, nd=3, ns=2):
    d, e = 'd%d' % rnd.randrange(nd), 'd%d' % rnd.randrange(nd)
    s, t = 's%d' % rnd.randrange(ns), 's%d' % rnd.randrange(ns)
    k, v = key(rnd, hot), value(rnd, hot)
    r = rnd.random()
    table = [
        (0.22, ['%s[%s] = %s' % (d, k, v)]),
        (0.08, ['try: del %s[%s]' % (d, k), 'except KeyError: rec("nokey")']),
        (0.04, ['rec(%s.pop(%s, "none"))' % (d, k)]),
        (0.03, ['try: rec(%s.popitem())' % d, 'except KeyError: rec("empty")']),
        (0.03, ['%s.clear()' % d]),
        (0.04, ['%s = {}' % d]),
        (0.04, ['%s = %s.copy()' % (d, e)]),
        (0.02, ['%s = dict(%s)' % (d, e)]),
        (0.02, ['%s = {**%s, %s: %s}' % (d, e, k, v)]),
        (0.03, ['%s.update(%s)' % (d, e)]),
        (0.03, ['rec(%s.setdefault(%s, %s))' % (d, k, v)]),
        (0.05, ['rec(show(%s))' % d]),
        (0.05, ['rec(%s in %s, %s.get(%s, "none"))' % (k, d, d, k)]),
        (0.02, ['rec(%s == %s, len(%s))' % (d, e, d)]),
        (0.03, ['%s = {%s}' % (d, ', '.join('%s: %s' % (key(rnd, hot), value(rnd, hot)) for _ in range(rnd.randint(0, 6))))]),
        (0.02, ['%s = {k: %s for k in %r}' % (d, v, rnd.choice(['', 'x', 'xy', 'xyz', 'wxyz', 'vwxyz']))]),
        (0.02, ['rec([k for k in %s], list(%s.values()))' % (d, d)]),
        (0.02, ['for k in list(%s):' % d, '    if %s: del %s[k]' % (rnd.choice(['True', 'k == %s' % k, 'len(%s) > 2' % d]), d)]),
        (0.05, ['%s.add(%s)' % (s, ikey(rnd, hot))]),
        (0.03, ['%s.discard(%s)' % (s, ikey(rnd, hot))]),
        (0.02, ['try: %s.remove(%s)' % (s, ikey(rnd, hot)), 'except KeyError: rec("nomember")']),
        (0.02, ['%s = set(%s)' % (s, t)]),
        (0.01, ['%s = %s.copy()' % (s, t)]),
        (0.02, ['%s = {%s}' % (s, ', '.join(ikey(rnd, hot) for _ in range(rnd.randint(1, 5))))]),
        (0.01, ['%s = set()' % s, '%s.clear()' % t]),
        (0.02, ['rec(sshow(%s), %s in %s)' % (s, ikey(rnd, hot), s)]),
        (0.02, ['rec(sshow(%s | %s), sshow(%s & %s), %s == %s)' % (s, t, s, t, s, t)]),
        (0.01, ['rec(sshow(frozenset(%s)), len({x for x in %s}))' % (s, s)]),
    ]
    r *= sum(w for w, _ in table)
    for w, lines in table:
        if r < w: return lines
        r -= w
    return table[0][1]

def program(seed, index):
    """Program `index` of `seed`: its own stream, so that it can be made again alone."""
    rnd = random.Random('%d/%d' % (seed, index))
    lines = [HEAD, 'd0 = {}; d1 = {}; d2 = {}; s0 = set(); s1 = set()']
    for block in range(rnd.randint(2, 5)):
        if rnd.random() < 0.5:
            for _ in range(rnd.randint(10, 60)):
                lines += op(rnd, False)
            lines.append('rec(show(d0), show(d1), show(d2), sshow(s0), sshow(s1))')
        else:
            name = 'hot%d' % block
            lines.append('def %s(n):' % name)
            lines.append('    acc = 0')
            lines.append('    for i in range(n):')
            lines.append('        d0 = {}; d1 = {}; d2 = {}; s0 = set(); s1 = set()')
            for _ in range(rnd.randint(4, 24)):
                for line in op(rnd, True):
                    lines.append('        ' + line)
            lines.append('        acc += len(d0) * 7 + len(d1) * 5 + len(d2) * 3 + len(s0) + len(s1)')
            lines.append('        if i %% %d == 0: rec(show(d0), show(d1), show(d2), sshow(s0), sshow(s1))' % rnd.choice([97, 131, 499]))
            lines.append('    return acc')
            lines.append('n0 = len(out)')
            lines.append('rec(%s(%d))' % (name, rnd.choice([30, 300, 1500])))
            lines.append('del out[n0 + 40:-1]')
    lines.append('for line in out: print(line)')
    return '\n'.join(lines) + '\n'

MODES = {
    'plain': '',
    'majors': 'TINYPY_GC_STRESS=1 TINYPY_GC_EVACUATE=all TINYPY_GC_VERIFY=1 TINYPY_GC_STACK=poison',
    'minors': 'TINYPY_GC_STRESS=1 TINYPY_GC_YOUNG_COPY=all TINYPY_GC_VERIFY=1 TINYPY_GC_STACK=poison',
    'fuel': 'TINYPY_JIT_FUEL=5',
}

def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0], usage='%(prog)s EXE... [--seed N] [--count N] [--only I] [--modes A,B] [--keep DIR]')
    parser.add_argument('exes', nargs='+', metavar='EXE')
    parser.add_argument('--seed', type=int)
    parser.add_argument('--count', type=int, default=50)
    parser.add_argument('--only', type=int)
    parser.add_argument('--modes', default='plain,majors,minors,fuel')
    parser.add_argument('--keep')
    args = parser.parse_args()
    modes = args.modes.split(',')
    for mode in modes:
        if mode not in MODES: parser.error('unknown mode %r (of %s)' % (mode, ', '.join(MODES)))
    for exe in args.exes:
        if not os.path.isfile(exe): parser.error('no such executable: %s' % exe)
    seed = args.seed if args.seed is not None else random.SystemRandom().randrange(1 << 31)
    work = args.keep or tempfile.mkdtemp(prefix='dictfuzz-')
    os.makedirs(work, exist_ok=True)
    indices = [args.only] if args.only is not None else range(args.count)
    print('dictfuzz seed=%d: %d programs, modes %s' % (seed, len(indices), ','.join(modes)), flush=True)
    bad = runs = 0
    for index in indices:
        path = os.path.join(work, 'dictfuzz_%d_%d.py' % (seed, index))
        with open(path, 'w') as f: f.write(program(seed, index))
        again = 'python3 %s %s --seed %d --only %d' % (sys.argv[0], ' '.join(args.exes), seed, index)
        ref = subprocess.run([sys.executable, path], capture_output=True, text=True, timeout=600)
        if ref.returncode != 0:
            # CPython itself rejects the program: the generator's fault
            print('GENERATOR BUG seed=%d program=%d (%s): %s' % (seed, index, path, ref.stderr.strip()[-300:]), flush=True)
            bad += 1
            continue
        failed = False
        for exe in args.exes:
            for mode in modes:
                env = dict(os.environ)
                for item in MODES[mode].split():
                    name, value_ = item.split('=', 1)
                    env[name] = value_
                runs += 1
                try:
                    got = subprocess.run([exe, path], capture_output=True, text=True, timeout=1200, env=env)
                    same = got.returncode == 0 and got.stdout == ref.stdout
                    detail = 'rc=%d %s' % (got.returncode, got.stderr.strip()[-300:])
                    if got.returncode == 0 and not same: detail = 'output differs from CPython'
                except subprocess.TimeoutExpired:
                    same, detail = False, 'timeout'
                if not same:
                    failed = True
                    print('FAIL seed=%d program=%d [%s, %s]: %s' % (seed, index, exe, mode, detail), flush=True)
                    if MODES[mode]: print('     env: %s' % MODES[mode], flush=True)
        if failed:
            bad += 1
            print('     program kept: %s' % path, flush=True)
            print('     again: %s' % again, flush=True)
        else:
            os.remove(path)
    print('dictfuzz seed=%d: %d programs, %d runs, %d bad' % (seed, len(indices), runs, bad), flush=True)
    if not bad and not args.keep:
        try: os.rmdir(work)
        except OSError: pass
    sys.exit(1 if bad else 0)

if __name__ == '__main__':
    main()
