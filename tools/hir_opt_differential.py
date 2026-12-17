#!/usr/bin/env python3
"""Deterministic differential tests of operand values, side effects and CFG joins."""

import argparse
import random
from pathlib import Path
import subprocess
import tempfile


def expression(rng, depth):
    atoms = ('0', '1', '2', '3', '-1', 'False', 'True', 'None', 'a', 'b',
             'mark(0)', 'mark(1)', 'mark(None)', 'mark(a)', 'mark(b)', '~(1 if a else 3)')
    if depth <= 0 or rng.randrange(5) == 0:
        return rng.choice(atoms)
    op = rng.randrange(6)
    left = expression(rng, depth - 1)
    if op == 0:
        return f'(not {left})'
    right = expression(rng, depth - 1)
    if op == 1:
        condition = expression(rng, depth - 1)
        return f'({left} if {condition} else {right})'
    symbol = ('and', 'or', 'is', 'is not')[op - 2]
    return f'({left} {symbol} {right})'


def run(executable, path):
    result = subprocess.run([str(executable), str(path)], capture_output=True, timeout=60)
    if result.returncode:
        raise RuntimeError(f'{executable} exited {result.returncode}:\n{result.stderr.decode(errors="replace")}')
    return result.stdout.splitlines()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reference', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--cases', type=int, default=1000)
    parser.add_argument('--seed', type=int, default=20261215)
    args = parser.parse_args()
    if not 1 <= args.cases <= 100000:
        parser.error('--cases must be between 1 and 100000')
    reference = args.reference.resolve(strict=True)
    candidate = args.candidate.resolve(strict=True)
    rng = random.Random(args.seed)
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-diff-') as tmp:
        path = Path(tmp) / 'probe.py'
        for start in range(0, args.cases, 50):
            end = min(start + 50, args.cases)
            sources = ['events = []', 'def mark(value):', '    events.append(value)', '    return value']
            probes = []
            for i in range(start, end):
                expr = expression(rng, 4)
                probes.append(expr)
                sources += [f'def f{i}(a, b):', f'    return {expr}']
                # Small integers, None and booleans have consistent identity
                # behavior in TinyPy and CPython for this generated workload.
                for a, b in ((0, 1), (False, None), (2, 0), (True, 3)):
                    sources += [f'events = []', f'print(f{i}({a!r}, {b!r}), events)']
            path.write_text('\n'.join(sources) + '\n', encoding='utf-8')
            expected = run(reference, path)
            actual = run(candidate, path)
            if expected != actual:
                for line, (x, y) in enumerate(zip(expected, actual)):
                    if x != y:
                        raise AssertionError(f'Case {start + line // 4}: {probes[line // 4]}\n{x!r} != {y!r}')
                raise AssertionError(f'Output length mismatch in batch {start}')
    print(f'HIR differential: {args.cases} expressions, {args.cases * 4} evaluations passed')


if __name__ == '__main__':
    main()
