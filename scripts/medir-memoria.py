#!/usr/bin/env python3
"""Memory of TinyPy against CPython: bytes per live object, and peak of whole programs.

  python3 medir-memoria.py TINYPY                     bytes per object (about a minute)
  python3 medir-memoria.py TINYPY --programs DIR      peak of DIR/benchmarks and DIR/competitive
  ... --json OUT.json                                 keep the numbers
  ... --against OLD.json                              show the change against a kept run

Linux: peak RSS. macOS: peak memory footprint (/usr/bin/time -l). Each number is
a whole process; those per object, less an empty program. Run it with CPython.
"""
import argparse, glob, json, os, re, subprocess, sys, tempfile

CASES = [  # name, setup, the i-th element, how many
 ('ref (None)', '', 'None', 2000000),
 ('str 7 chars', '', 'str(1000000 + i)', 1000000),
 ('str 20 chars', '', '"abcdefghijklm" + str(1000000 + i)', 1000000),
 ('bytes 10', '', 'b"abc" + str(1000000 + i).encode()', 1000000),
 ('tuple 2 int', '', '(i, i + 1)', 1000000),
 ('list []', '', '[]', 1000000),
 ('list [i, i+1]', '', '[i, i + 1]', 1000000),
 ('list 8 refs', 's = "a shared string of some length"', '[s, s, s, s, s, s, s, s]', 500000),
 ('list append 1 ref', 's = "a shared string of some length"\ndef f(i):\n    r = []\n    r.append(s)\n    return r', 'f(i)', 1000000),
 ('list append 5 refs', 's = "a shared string of some length"\ndef f(i):\n    r = []\n    for _ in range(5): r.append(s)\n    return r', 'f(i)', 500000),
 ('dict {}', '', '{}', 1000000),
 ('dict literal 1', '', '{"id": i}', 500000),
 ('dict literal 3', '', '{"id": i, "x": 1, "y": 2}', 500000),
 ('dict literal 5', '', '{"id": i, "x": 1, "y": 2, "name": None, "w": 1.5}', 300000),
 ('dict literal 10', '', '{"id": i, "x": 1, "y": 2, "name": None, "w": 1.5, "h": 2, "a": 3, "b": 4, "c": 5, "d": 6}', 200000),
 ('dict stores 1', 'def f(i):\n    d = {}\n    d[i] = i\n    return d', 'f(i)', 500000),
 ('dict stores 3', 'def f(i):\n    d = {}\n    d["id"] = i\n    d["x"] = 1\n    d["y"] = 2\n    return d', 'f(i)', 500000),
 ('set()', '', 'set()', 500000),
 ('set 3', '', '{i, i + 1, i + 2}', 500000),
 ('object 0 fields', 'class A:\n    pass', 'A()', 1000000),
 ('object 2 fields', 'class A:\n    def __init__(self, i):\n        self.a = i\n        self.b = i', 'A(i)', 1000000),
 ('object 4 fields', 'class A:\n    def __init__(self, i):\n        self.a = i\n        self.b = i\n        self.c = i\n        self.d = i', 'A(i)', 1000000),
 ('object 8 fields', 'class A:\n    def __init__(self, i):\n        self.a = i\n        self.b = i\n        self.c = i\n        self.d = i\n        self.e = i\n        self.f = i\n        self.g = i\n        self.h = i', 'A(i)', 500000),
 ('closure', 'def mk(i):\n    def f(): return i\n    return f', 'mk(i)', 500000),
 ('generator', 'def g(i):\n    yield i', 'g(i)', 300000),
]
WHOLE = [  # name, program, items
 ('dict 1M int:int', 'x = {}\nfor i in range(1000000): x[i * 7] = i', 1000000),
 ('dict 1M str:int', 'x = {}\nfor i in range(1000000): x["k" + str(i)] = i', 1000000),
 ('set 1M int', 'x = set()\nfor i in range(1000000): x.add(i * 7)', 1000000),
 ('list append 4M int', 'x = []\nfor i in range(4000000): x.append(i)', 4000000),
 ('list append 4M ref', 's = "a shared string of some length"\nx = []\nfor i in range(4000000): x.append(s)', 4000000),
]

# The process reads its own peak: what wait4() gives on Linux starts from the
# memory of the process that launched it.
TAIL = """
def _peak_():
    f = open('/proc/self/status')
    text = f.read()
    f.close()
    f = open(%r, 'w')
    f.write(text)
    f.close()
_peak_()
"""

def peak(exe, text, cwd=None):
    """(peak bytes, whether it ran to its end) of one process running `text`."""
    mac = sys.platform == 'darwin'
    with tempfile.TemporaryDirectory() as d:
        path, note = os.path.join(d, 'program.py'), os.path.join(d, 'status')
        with open(path, 'w') as f: f.write(text if mac else text + TAIL % note)
        command = ['/usr/bin/time', '-l', exe, path] if mac else [exe, path]
        r = subprocess.run(command, cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True, text=True, errors='replace')
        if mac:
            m = re.search(r'(\d+)\s+peak memory footprint', r.stderr) or re.search(r'(\d+)\s+maximum resident set size', r.stderr)
            return int(m.group(1)), r.returncode == 0
        if not os.path.exists(note): return 0, False
        return int(re.search(r'VmHWM:\s+(\d+)', open(note).read()).group(1)) * 1024, r.returncode == 0

def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('tinypy'); p.add_argument('--programs'); p.add_argument('--json'); p.add_argument('--against')
    a = p.parse_args()
    tiny, ref = os.path.abspath(a.tinypy), os.path.realpath(sys.executable)
    old = json.load(open(a.against)) if a.against else {}
    out = {}
    def row(name, t, c, unit, bad=''):
        out[name] = t
        was = old.get(name)
        change = f'  was {was:8.1f}  {100 * (t / was - 1):+6.1f}%' if was else ''
        print(f'{name:36} {t:8.1f} {c:8.1f} {unit}  {"LOSES" if t > c * 1.02 and c > 0 else "     "}{change}{bad}', flush=True)
    print(f'{"":36} {"TinyPy":>8} {"CPython":>8}')
    base = [min(peak(e, 'x = None\n')[0] for _ in range(3)) for e in (tiny, ref)]
    row('empty program', base[0] / 2**20, base[1] / 2**20, 'MB')
    if a.programs:
        root = os.path.abspath(a.programs)
        for f in sorted(glob.glob(root + '/benchmarks/*.py') + glob.glob(root + '/competitive/*.py')):
            runs = [[peak(e, open(f).read(), root) for _ in range(3)] for e in (tiny, ref)]
            bad = ''.join(f'  ({n} failed)' for n, r in zip(('TinyPy', 'CPython'), runs) if not r[0][1])
            row(os.path.relpath(f, root), *[min(x[0] for x in r) / 2**20 for r in runs], 'MB', bad)
    else:
        for name, setup, item, n in CASES:
            text = f'{setup}\ndef build(n):\n    x = [None] * n\n    for i in range(n): x[i] = {item}\n    return x\nx = build({n})\n'
            row(name, *[(peak(e, text)[0] - b) / n for e, b in zip((tiny, ref), base)], 'B')
        for name, text, n in WHOLE:
            row(name, *[(peak(e, text + '\n')[0] - b) / n for e, b in zip((tiny, ref), base)], 'B')
        print('\nBytes per element include its place in the list that holds them (16 bytes in TinyPy, 8 in CPython).')
    if a.json: json.dump(out, open(a.json, 'w'), indent=1)

main()
