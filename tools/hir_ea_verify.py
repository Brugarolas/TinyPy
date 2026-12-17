#!/usr/bin/env python3
"""Check cross-block scalar replacement and local truth against real RegVM dumps."""
import argparse
import os
import re
from pathlib import Path
import subprocess
from hir_verify import parse_dump, require


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--disabled', action='store_true',
                        help='Expect both phase-5 optimizations disabled')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    env['TINYPY_REGVM_DUMP'] = '1'
    run = subprocess.run([str(args.executable.resolve(strict=True)),
                          str(root / 'tests/hir_global_escape.py')],
                         cwd=root, env=env, capture_output=True, text=True, timeout=60)
    require(run.returncode == 0, f'Semantic tests failed:\n{run.stdout}\n{run.stderr}')
    functions, frames = parse_dump(run.stderr)

    def ops(name):
        require(name in functions and functions[name], f'Missing dump for {name}')
        result = [op for op, _ in functions[name]]
        print(f'{name}: {len(result)} instructions, {frames[name]} registers')
        return result

    for name in ('hir_ea_diamond', 'hir_ea_nested', 'hir_ea_repeated',
                 'hir_ea_two_families', 'hir_ea_aliased_inputs', 'hir_ea_effect_order'):
        actual = ops(name)
        require(('BUILD_LIST' in actual) == args.disabled, f'{name}: list allocation: {actual}')
        require(('UNPACK_SEQUENCE' in actual) == args.disabled, f'{name}: unpack: {actual}')
        require(actual.count('BUILD_TUPLE') >= 1, f'{name}: escaping return lost')
        if not args.disabled:
            require(actual.count('BUILD_TUPLE') == 1, f'{name}: temporary tuple remains')
    for name in ('hir_ea_local_escape', 'hir_ea_mixed_width', 'hir_ea_mixed_object'):
        require('UNPACK_SEQUENCE' in ops(name), f'{name}: unsafe scalarization')
    actual = ops('hir_ea_escape')
    require('BUILD_LIST' in actual and 'BUILD_TUPLE' in actual, 'Escaping object removed')
    for name in ('hir_local_truth', 'hir_local_false'):
        require(('NOT' in ops(name)) == args.disabled, f'{name}: local truth')
    require('NOT' in ops('hir_local_call'), 'hir_local_call: invalid local propagation')
    # Phase 14 supports cross-line local truth with trace-aware recovery.
    actual = ops('hir_local_line')
    require('NOT' in actual or any(op == 'LOAD_BOOL' and re.search(r'\bC=[1-9]\d*\b', line)
                                    for op, line in functions['hir_local_line']),
            'hir_local_line: missing dynamic NOT or trace-aware fold')
    require('JUMP_IF_FALSE' in ops('hir_local_branch'), 'Observable branch pruned')
    print('HIR phase-5 bytecode and semantic verification: ok')


if __name__ == '__main__':
    main()
