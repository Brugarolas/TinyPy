#!/usr/bin/env python3
"""Verify actual register-bytecode lowering in a built TinyPy executable."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


PROBE = """\
def hir_swap(a, b):
    a, b = b, a
    return a * 100 + b

def hir_literal_unpack():
    12345; a, b = [10, 20]
    return a * 100 + b

def hir_escape(a, b):
    return [a, b]

def hir_bad_unpack():
    a, b = [1]
    return a

def hir_frame(a, b, c, d):
    return (a, b, c, d)

def hir_math(a, b, c):
    return (a + b) * (b + c)

assert hir_frame(1, 2, 3, 4) == (1, 2, 3, 4)
assert hir_math(1, 2, 3) == 15
assert hir_swap(13, 29) == 2913
assert hir_literal_unpack() == 1020
assert hir_escape(1, 2) == [1, 2]
raised = False
try:
    hir_bad_unpack()
except ValueError:
    raised = True
assert raised, 'unpack must raise'
print('HIR bytecode probe: ok')
"""

HEADER = re.compile(r'^\[TinyPy RegVM\] (.*?): nregs=(\d+) nlocals=(\d+) length=(\d+)$')
WORD = re.compile(r'^\s*\d+\s+(\S+)\s+A=')


def parse_dump(stderr):
    functions = {}
    frames = {}
    current = None
    for line in stderr.splitlines():
        match = HEADER.match(line)
        if match:
            frames[match.group(1)] = int(match.group(2))
            current = functions.setdefault(match.group(1), [])
            continue
        match = WORD.match(line)
        if match and current is not None:
            current.append((match.group(1), line))
        elif line.strip():
            current = None
    return functions, frames


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--disabled', action='store_true',
                        help='Expect the baseline build with TINYPY_ENABLE_HIR=0')
    parser.add_argument('--no-compact-frames', action='store_true',
                        help='Expect the previous frame layout, with HIR scalarization still enabled')
    args = parser.parse_args()
    executable = args.executable.resolve(strict=True)
    root = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    env['TINYPY_REGVM_DUMP'] = '1'
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-') as tmp:
        probe = Path(tmp) / 'probe.py'
        probe.write_text(PROBE, encoding='utf-8')
        run = subprocess.run([str(executable), str(probe)], cwd=root, env=env,
                             capture_output=True, text=True, timeout=60, check=False)
    require(run.returncode == 0, f'Runtime probe failed:\n{run.stdout}\n{run.stderr}')
    functions, frames = parse_dump(run.stderr)
    for name in ('hir_swap', 'hir_literal_unpack', 'hir_escape', 'hir_bad_unpack'):
        require(name in functions and functions[name], f'No register dump for {name}:\n{run.stderr}')
    for name, allocation in (('hir_swap', 'BUILD_TUPLE'), ('hir_literal_unpack', 'BUILD_LIST')):
        ops = {op for op, _ in functions[name]}
        require((allocation in ops) == args.disabled, f'{name}: unexpected {allocation}: {ops}')
        require(('UNPACK_SEQUENCE' in ops) == args.disabled,
                f'{name}: unexpected UNPACK_SEQUENCE: {ops}')
    require(any(op == 'BUILD_LIST' for op, _ in functions['hir_escape']), 'Escaping list was removed')
    require(any(op == 'UNPACK_SEQUENCE' for op, _ in functions['hir_bad_unpack']), 'Failing unpack was removed')
    expected = (13, 8) if args.disabled or args.no_compact_frames else (9, 5)
    for name, count in zip(('hir_frame', 'hir_math'), expected):
        require(frames.get(name) == count, f'{name}: expected {count} registers, got {frames.get(name)}')
        print(f'{name}: {count} registers')
    subprocess.run([str(executable), str(root / 'tests' / 'hir_scalarization.py')],
                   cwd=root, timeout=60, check=True)
    print('HIR register-bytecode and semantic verification: ok')


if __name__ == '__main__':
    main()
