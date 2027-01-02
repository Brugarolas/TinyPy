#!/usr/bin/env python3
"""Differential fuzzer of instances and their attributes against CPython.

    python3 tools/objfuzz.py build-mimalloc-jit/release-clang-arm64/bin/tinypy [--seed N] [--count N]

Each program defines a few classes (an __init__ that stores from none to
forty attributes, a base class, methods that read, write and add attributes,
a property) and runs a random sequence of operations on their instances:
attributes set, read, deleted and added from outside, far more of them than
an instance has room for (shape.h: its fields then move out of the object),
methods, __dict__, pickle; in straight-line code and inside hot functions
over lists of instances of one shape, of several, and of both kinds of
storage. It is run under CPython (the interpreter running this script) and
under every EXE, plain and under the collector's stress modes and JIT fuel:
the outputs must be equal. (The stress modes, which collect at every step,
run each program with its loops a tenth as long.)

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
import pickle
out = []
def rec(*a): out.append(repr(a))
def show(o):
    # attributes by name: their order after a deletion is not the same everywhere
    return (type(o).__name__, sorted((k, brief(v)) for k, v in vars(o).items()))
def brief(v):
    if isinstance(v, (int, float, str, bool)) or v is None: return v
    if isinstance(v, (list, tuple)): return [brief(x) for x in v]
    return '<' + type(v).__name__ + '>'
def get(o, name):
    return brief(getattr(o, name, 'missing'))
def num(o, name):
    v = getattr(o, name, 0)
    return v if isinstance(v, (int, float)) and not isinstance(v, bool) else 1
'''

EXTRA = ['x%d' % i for i in range(48)]


def classes(rnd):
    """The source of the program's classes and what each one's __init__ stores."""
    lines, fields = [], {}
    count = rnd.randint(2, 4)
    for c in range(count):
        name = 'C%d' % c
        base = 'C%d' % rnd.randrange(c) if c and rnd.random() < 0.4 else None
        own = rnd.choice([0, 1, 2, 2, 3, 4, 5, 6, 8, 12, 20, 33, 40])
        names = ['f%d_%d' % (c, i) for i in range(own)]
        lines.append('class %s%s:' % (name, '(%s)' % base if base else ''))
        lines.append('    def __init__(self, a, b):')
        if base: lines.append('        %s.__init__(self, b, a)' % base)
        for i, f in enumerate(names):
            value = rnd.choice(['a', 'b', 'a + %d' % i, 'b * 2', '%d' % i, '%d.5' % i, 'None', '"s%d"' % i, '[a, %d]' % i])
            lines.append('        self.%s = %s' % (f, value))
        if rnd.random() < 0.3 and names:
            lines.append('        self.pick = lambda: num(self, %r)' % names[0])     # self in a cell
        if not names and not base: lines.append('        pass')
        every = names + (fields[base] if base else [])
        fields[name] = every
        # methods: a sum of what it has, a store, attributes added outside __init__, a property
        reads = rnd.sample(every, min(len(every), rnd.randint(1, 4))) if every else []
        lines.append('    def total(self):')
        lines.append('        return ' + (' + '.join('num(self, %r)' % f for f in reads) if reads else '0'))
        if every:
            f = rnd.choice(every)
            lines.append('    def bump(self, k):')
            lines.append('        self.%s = num(self, %r) + k' % (f, f))
            lines.append('        return self.%s' % f)
        else:
            lines.append('    def bump(self, k):')
            lines.append('        return k')
        late = rnd.sample(EXTRA, rnd.randint(1, 10))
        lines.append('    def setup(self, k):')
        for i, f in enumerate(late):
            lines.append('        self.%s = k + %d' % (f, i))
        lines.append('        return %d' % len(late))
        lines.append('    @property')
        lines.append('    def size(self):')
        lines.append('        return len(vars(self))')
        lines.append('')
    return lines, fields


def attr(rnd, fields, cls):
    own = fields[cls]
    if own and rnd.random() < 0.55: return rnd.choice(own)
    return rnd.choice(EXTRA)


def value(rnd, hot):
    if hot: return rnd.choice(['i', 'i * 2', 'i + 0.5', 'None', '"v"', '[i]', 'o', '(i, i)', 'i & 3', '-i'])
    return rnd.choice(['1', '2.5', 'None', '"v"', '[1, 2]', '(3, 4)', '7', '-1', '1 << 40', 'True'])


def op(rnd, fields, names, hot):
    """One operation on the instance `o` (of any class of the program)."""
    cls = rnd.choice(names)
    a, b = attr(rnd, fields, cls), attr(rnd, fields, cls)
    v = value(rnd, hot)
    table = [
        (0.20, ['o.%s = %s' % (a, v)]),
        (0.12, ['acc += num(o, %r)' % a]),
        (0.08, ['rec(get(o, %r), get(o, %r))' % (a, b)]),
        (0.05, ['try: del o.%s' % a, 'except AttributeError: rec("noattr")']),
        (0.05, ['rec(hasattr(o, %r), hasattr(o, %r))' % (a, b)]),
        (0.06, ['setattr(o, %r, %s)' % (a, v)]),
        (0.06, ['acc += o.total()']),
        (0.05, ['acc += num(o, "size") + o.bump(%d)' % rnd.randint(1, 5)]),
        (0.04, ['acc += o.setup(%d)' % rnd.randint(0, 9)]),
        (0.04, ['o.%s = num(o, %r) + num(o, %r)' % (a, a, b)]),
        (0.03, ['for k in range(%d): setattr(o, "g%%d" %% k, k)' % rnd.choice([3, 9, 30, 40])]),
        (0.03, ['rec(show(o))']),
        (0.02, ['rec(len(o.__dict__), sorted(o.__dict__)[:3])']),
        (0.02, ['if hasattr(o, "pick"): acc += o.pick()']),
        (0.02, ['o.__dict__[%r] = %s' % (a, v)] if not hot else ['o.%s = o.%s if hasattr(o, %r) else 0' % (a, b, b)]),
    ]
    if not hot:
        table += [
            # (a lambda among the attributes is not something pickle takes)
            (0.03, ['p = pickle.loads(pickle.dumps(o)) if not hasattr(o, "pick") else o', 'rec(show(p) == show(o), type(p) is type(o))']),
            (0.03, ['o.__dict__.update({%r: %s, %r: 0})' % (a, v, b)]),
            (0.02, ['vars(o).clear()' if rnd.random() < 0.3 else 'rec(sorted(vars(o))[-2:])']),
        ]
    r = rnd.random() * sum(w for w, _ in table)
    for w, lines in table:
        if r < w: return lines
        r -= w
    return table[0][1]


def trips(rnd, small, counts, fewer):
    """How many times a loop runs: one of `counts`, or the entry of `fewer` in its place for the
    short form of the program (the same program otherwise: the same random choices)."""
    k = rnd.randrange(len(counts))
    return fewer[k] if small else counts[k]


def late(rnd, block, small):
    """A class of its own whose instances are their own storage while a function over them gets hot;
    then some are given more attributes than they have room for, and the function runs again."""
    k = rnd.choice([1, 2, 3, 5, 8])
    cls, fn = 'L%d' % block, 'late%d' % block
    fields = ['m%d' % i for i in range(k)]
    a, b = rnd.choice(fields), rnd.choice(fields)
    lines = ['class %s:' % cls, '    def __init__(self, v):']
    lines += ['        self.%s = v + %d' % (f, i) for i, f in enumerate(fields)]
    lines += ['    def both(self):', '        return self.%s + self.%s' % (a, b), '']
    lines += ['def %s(items, n):' % fn, '    acc = 0', '    for i in range(n):', '        o = items[i % len(items)]']
    body = rnd.sample([
        'acc += o.%s + o.%s' % (a, b),
        'o.%s = o.%s + 1' % (a, b),
        'acc += o.both()',
        'acc += num(o, "z0")',
        'o.%s = i & 7' % b,
        'if hasattr(o, "z1"): o.z1 = o.z1 + 1',
        'acc += len(vars(o)) if i % 64 == 0 else 0',
    ], rnd.randint(2, 5))
    lines += ['        ' + line for line in body]
    lines += ['    return acc']
    count = rnd.choice([10, 24, 40])
    lines += ['items = [%s(i) for i in range(%d)]' % (cls, count),
              'rec(%s(items, %d))' % (fn, trips(rnd, small, [3000, 8000], [300, 700])),
              # beyond the room of the first instances and of the later ones, on some of them
              'for o in items[%d::%d]:' % (rnd.randrange(3), rnd.choice([1, 2, 3])),
              '    for z in range(%d): setattr(o, "z%%d" %% z, z)' % rnd.choice([1, 2, 4, 9, 40]),
              'rec(%s(items, %d))' % (fn, trips(rnd, small, [3000, 8000], [300, 700])),
              'items += [%s(i) for i in range(%d)]' % (cls, rnd.choice([1, 8])),
              'for o in items[-3:]: o.z0 = 5; o.z1 = 6',
              'rec(%s(items, %d), [show(o) for o in items[:3] + items[-2:]])' % (fn, 300 if small else 3000)]
    return lines


def program(seed, index, small=False):
    """Program `index` of `seed`: its own stream, so that it can be made again alone. `small`: the
    same program with its loops a tenth as long, for the modes that collect at every step."""
    rnd = random.Random('%d/%d' % (seed, index))
    lines = [HEAD]
    source, fields = classes(rnd)
    lines += source
    names = sorted(fields)
    lines.append('def make(i):')
    lines.append('    return [%s][i %% %d]' % (', '.join('%s(i, i + 1)' % n for n in names), len(names)))
    lines.append('objs = [make(i) for i in range(%d)]' % rnd.choice([6, 12, 24]))
    lines.append('acc = 0')
    for block in range(rnd.randint(2, 5)):
        kind = rnd.random()
        if kind < 0.2:
            lines += late(rnd, block, small)
        elif kind < 0.5:
            for _ in range(rnd.randint(10, 50)):
                lines.append('o = objs[%d %% len(objs)]' % rnd.randrange(24))
                lines += op(rnd, fields, names, False)
            lines.append('rec(acc, [show(o) for o in objs[:4]])')
        else:
            # a hot function over instances: of one class (one shape at first), or of all of them
            name = 'hot%d' % block
            one = rnd.random() < 0.6
            lines.append('def %s(items, n):' % name)
            lines.append('    acc = 0')
            lines.append('    for i in range(n):')
            lines.append('        o = items[i % len(items)]')
            for _ in range(rnd.randint(3, 14)):
                for line in op(rnd, fields, names, True):
                    lines.append('        ' + line)
            if rnd.random() < 0.5:
                lines.append('        if i %% %d == 0: items[i %% len(items)] = make(i)' % rnd.choice([7, 50, 301]))
            lines.append('        if i %% %d == 0: rec(i, acc if isinstance(acc, int) else round(acc, 3), show(o))' % rnd.choice([97, 131, 499]))
            lines.append('    return acc')
            cls = rnd.randrange(len(names))
            if one:
                lines.append('items = [make(i * %d + %d) for i in range(%d)]' % (len(names), cls, rnd.choice([1, 4, 16])))
            else:
                lines.append('items = list(objs) + [make(i) for i in range(%d)]' % rnd.choice([3, 10]))
            lines.append('n0 = len(out)')
            lines.append('r = %s(items, %d)' % (name, trips(rnd, small, [40, 400, 2500], [40, 100, 250])))
            lines.append('rec(r if isinstance(r, int) else round(r, 3), [show(o) for o in items[:3]])')
            lines.append('del out[n0 + 30:-1]')
    lines.append('for line in out: print(line)')
    return '\n'.join(lines) + '\n'


MODES = {
    'plain': '',
    'majors': 'TINYPY_GC_STRESS=1 TINYPY_GC_EVACUATE=all TINYPY_GC_VERIFY=1 TINYPY_GC_STACK=poison',
    'minors': 'TINYPY_GC_STRESS=1 TINYPY_GC_YOUNG_COPY=all TINYPY_GC_VERIFY=1 TINYPY_GC_STACK=poison',
    'fuel': 'TINYPY_JIT_FUEL=5',
}
# The modes that collect at every step run the short form of each program.
SHORT = ('majors', 'minors')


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
    work = args.keep or tempfile.mkdtemp(prefix='objfuzz-')
    os.makedirs(work, exist_ok=True)
    indices = [args.only] if args.only is not None else range(args.count)
    print('objfuzz seed=%d: %d programs, modes %s' % (seed, len(indices), ','.join(modes)), flush=True)
    bad = runs = 0
    for index in indices:
        forms = {}
        for small in sorted(set(mode in SHORT for mode in modes)):
            path = os.path.join(work, 'objfuzz_%d_%d%s.py' % (seed, index, '_short' if small else ''))
            with open(path, 'w') as f: f.write(program(seed, index, small))
            forms[small] = (path, subprocess.run([sys.executable, path], capture_output=True, text=True, timeout=600))
        again = 'python3 %s %s --seed %d --only %d' % (sys.argv[0], ' '.join(args.exes), seed, index)
        wrong = [(path, ref) for path, ref in forms.values() if ref.returncode != 0]
        if wrong:
            # CPython itself rejects the program: the generator's fault
            print('GENERATOR BUG seed=%d program=%d (%s): %s' % (seed, index, wrong[0][0], wrong[0][1].stderr.strip()[-300:]), flush=True)
            bad += 1
            continue
        failed = False
        for exe in args.exes:
            for mode in modes:
                path, ref = forms[mode in SHORT]
                env = dict(os.environ)
                for item in MODES[mode].split():
                    name, value_ = item.split('=', 1)
                    env[name] = value_
                runs += 1
                try:
                    got = subprocess.run([exe, path], capture_output=True, text=True, timeout=1800, env=env)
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
            print('     program kept: %s' % ', '.join(path for path, _ in forms.values()), flush=True)
            print('     again: %s' % again, flush=True)
        else:
            for path, _ in forms.values(): os.remove(path)
    print('objfuzz seed=%d: %d programs, %d runs, %d bad' % (seed, len(indices), runs, bad), flush=True)
    if not bad and not args.keep:
        try: os.rmdir(work)
        except OSError: pass
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
