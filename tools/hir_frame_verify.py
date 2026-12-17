#!/usr/bin/env python3
"""Check global frame optimization against real RegVM output."""
import argparse
import os
from pathlib import Path
import re
import subprocess

from hir_verify import parse_dump, require


def inspect(executable, root):
    env = dict(os.environ, TINYPY_REGVM_DUMP='1')
    run = subprocess.run([str(executable.resolve(strict=True)),
                          str(root / 'tests/hir_frame_dse.py')],
                         cwd=root, env=env, capture_output=True, text=True,
                         timeout=90, check=False)
    require(run.returncode == 0, f'Semantic probe failed:\n{run.stdout}\n{run.stderr}')
    return parse_dump(run.stderr)[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--baseline', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    functions = inspect(args.executable, root)
    for name, count in {'frame_lines': 2, 'frame_branch': 1,
                        'frame_diamond': 2, 'frame_partial': 2,
                        'frame_live': 2, 'frame_loop': 2}.items():
        require(name in functions, f'Missing dump for {name}')
        actual = sum(op == 'LOAD_I16' for op, _ in functions[name])
        require(actual == count, f'{name}: expected {count} integer loads, got {actual}')
    for name in ('frame_merge', 'frame_truth'):
        require(any(op == 'LOAD_BOOL' and re.search(r'\bC=[1-9]\d*\b', line)
                    for op, line in functions[name]), f'{name}: guarded boolean fold missing')
    require(any(op == 'NOT' for op, _ in functions['frame_mixed']),
            'Mixed truth values must retain dynamic NOT')
    if args.baseline:
        before = inspect(args.baseline, root)
        for name in ('frame_lines', 'frame_branch', 'frame_diamond', 'frame_loop'):
            require(len(functions[name]) < len(before[name]), f'{name}: no instruction reduction')
            print(f'{name}: {len(before[name])} -> {len(functions[name])} instructions')
    print('HIR global frame optimization: bytecode and semantics verified')


if __name__ == '__main__':
    main()
