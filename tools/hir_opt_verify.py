#!/usr/bin/env python3
"""Verify phase-4 semantic cases and the real register-bytecode rewrites."""

import argparse
import os
from pathlib import Path
import subprocess

from hir_verify import parse_dump, require


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--disabled', action='store_true',
                        help='Expect TINYPY_HIR_OPTIMIZE=0 (phase 3 behavior)')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    env['TINYPY_REGVM_DUMP'] = '1'
    run = subprocess.run([str(args.executable.resolve(strict=True)),
                          str(root / 'tests' / 'hir_optimization.py')],
                         cwd=root, env=env, capture_output=True, text=True, timeout=60)
    require(run.returncode == 0, f'Semantic tests failed:\n{run.stdout}\n{run.stderr}')
    functions, frames = parse_dump(run.stderr)

    def ops(name):
        require(name in functions and functions[name], f'No register dump for {name}')
        result = [op for op, _ in functions[name]]
        print(f'{name}: {len(result)} instructions, {frames[name]} registers')
        return result

    for name in ('hir_pruned_merge', 'hir_nested_not'):
        actual = ops(name)
        if not args.disabled:
            require(actual == ['LOAD_BOOL', 'RETURN'], f'{name}: {actual}')
        else:
            require(len(actual) > 2, f'{name}: unexpected optimized baseline: {actual}')
    for name in ('hir_identity', 'hir_identity_types'):
        require(('IS' in ops(name)) == args.disabled, f'{name}: identity folding')
    require(('INVERT' in ops('hir_invert')) == args.disabled, 'Constant invert was not folded')
    require('INVERT' in ops('hir_invert_dynamic'), 'Nonconstant invert was removed')
    for name in ('hir_short_taken', 'hir_short_fall', 'hir_short_and', 'hir_short_and_fall'):
        actual = ops(name)
        require(any(op.endswith('_OR_POP') for op in actual) == args.disabled,
                f'{name}: short-circuit branch: {actual}')
        if not args.disabled:
            require('LOAD_NONLOCAL' not in actual, f'{name}: unreachable load retained')
    stores = ops('hir_dead_store')
    require(stores.count('LOAD_I16') == (3 if args.disabled else 1), f'Dead stores: {stores}')
    live = ops('hir_live_store')
    require(live.count('LOAD_I16') == 2 and 'CALL' in live, f'Observable store removed: {live}')
    effect = ops('hir_dce_effect')
    require('CALL' in effect and ('IS' in effect) == args.disabled, f'Effectful DCE: {effect}')
    unbound = ops('hir_unbound')
    require('CHECK_BOUND' in unbound, 'Unbound-local check removed')
    require('INVERT' in ops('hir_raises'), 'Potentially throwing invert removed')
    print('HIR phase-4 register-bytecode and semantic verification: ok')


if __name__ == '__main__':
    main()
