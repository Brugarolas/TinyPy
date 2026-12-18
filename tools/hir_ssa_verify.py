#!/usr/bin/env python3
"""Check real RegVM lowering and observable behavior of whole-body SSA passes."""

import argparse
import os
from pathlib import Path
import subprocess

from hir_verify import parse_dump, require


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--disabled', action='store_true',
                        help='Expect TINYPY_HIR_GLOBAL_SSA=0 (or a previous version)')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    env['TINYPY_REGVM_DUMP'] = '1'
    result = subprocess.run([str(args.executable.resolve(strict=True)),
                             str(root / 'tests' / 'hir_global_ssa.py')],
                            cwd=root, env=env, capture_output=True, text=True, timeout=60)
    require(result.returncode == 0, f'Semantic test failed:\n{result.stdout}\n{result.stderr}')
    functions, frames = parse_dump(result.stderr)
    for name in ('hir_not_literal', 'hir_not_merge', 'hir_not_mixed', 'hir_dead_branch',
                 'hir_dead_else', 'hir_loop', 'hir_dynamic_truth', 'hir_annotated'):
        require(name in functions and functions[name], f'No register dump for {name}')
        ops = [op for op, _ in functions[name]]
        if name in ('hir_not_literal', 'hir_not_merge'):
            require(('NOT' in ops) == args.disabled, f'{name}: unexpected NOT: {ops}')
            if not args.disabled and name == 'hir_not_literal':
                require(ops == ['LOAD_BOOL', 'RETURN'], f'{name}: dead literal not removed: {ops}')
        elif name in ('hir_dead_branch', 'hir_dead_else'):
            require(('LOAD_CONST' in ops) == args.disabled, f'{name}: dead branch: {ops}')
            conditional = any(op in ('JUMP_IF_TRUE', 'JUMP_IF_FALSE') for op in ops)
            require(conditional == args.disabled, f'{name}: unexpected conditional jump: {ops}')
        elif name != 'hir_loop':
            require('NOT' in ops, f'{name}: dynamic truth removed: {ops}')
        print(f'{name}: {len(ops)} instructions, {frames[name]} registers')
    print('HIR SSA register-bytecode and semantic verification: ok')


if __name__ == '__main__':
    main()
