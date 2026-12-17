#!/usr/bin/env python3
"""Verify phase-15 aggregate rewrites in actual register bytecode."""
import argparse
import os
from pathlib import Path
import re
import subprocess
from hir_verify import parse_dump, require


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--no-local', action='store_true',
                        help='Expect guarded local EA disabled (including JIT builds)')
    parser.add_argument('--disabled', action='store_true', help='Expect phase-15 passes disabled')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    env['TINYPY_REGVM_DUMP'] = '1'
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    run = subprocess.run([str(args.executable.resolve(strict=True)),
                          str(root / 'tests/hir_advanced_escape.py')],
                         cwd=root, env=env, capture_output=True, text=True, timeout=60)
    require(run.returncode == 0, f'Semantic tests failed:\n{run.stdout}\n{run.stderr}')
    functions, frames = parse_dump(run.stderr)

    def inspect(name):
        require(name in functions and functions[name], f'Missing dump for {name}')
        words = functions[name]
        ops = [op for op, _ in words]
        guards = sum(op == 'LOAD_BOOL' and re.search(r'\bB=2\b', line) is not None
                     for op, line in words)
        print(f'{name}: {len(ops)} instructions, {frames[name]} registers, {guards} guards')
        return ops, guards

    for name in ('hir_ea_chain', 'hir_ea_chain_list', 'hir_ea_reuse'):
        ops, guards = inspect(name)
        require(not guards, f'{name}: unexpected guard')
        require(('UNPACK_SEQUENCE' in ops) == args.disabled, f'{name}: projection not removed')
        if not args.disabled:
            require(ops.count('BUILD_TUPLE') == 1 and 'BUILD_LIST' not in ops,
                    f'{name}: intermediate aggregate remains')
    for name, allocation in (('hir_ea_sink', 'BUILD_LIST'), ('hir_ea_sink_tuple', 'BUILD_TUPLE')):
        ops, _ = inspect(name)
        require(ops.count(allocation) == (2 if allocation == 'BUILD_TUPLE' else 1),
                f'{name}: escaping aggregate count changed')
        require(('UNPACK_SEQUENCE' in ops) == args.disabled, f'{name}: projection not removed')
    guarded = not (args.no_local or args.disabled)
    for name in ('hir_ea_local_return', 'hir_ea_local_kill', 'hir_ea_local_loop'):
        ops, guards = inspect(name)
        require(guards == int(guarded), f'{name}: wrong guard count')
        require('UNPACK_SEQUENCE' in ops, f'{name}: missing checked projection')
    for name, count in (('hir_ea_partial_branch', 3), ('hir_ea_partial_observer', 3),
                        ('hir_ea_partial_multiple', 4)):
        ops, guards = inspect(name)
        require(guards == (count if guarded else 0), f'{name}: wrong guard count')
        require('UNPACK_SEQUENCE' in ops, f'{name}: missing checked projection')
        require(ops.count('BUILD_LIST') + ops.count('BUILD_TUPLE') == (2 if guarded else 1),
                f'{name}: materialization paths')
    for name in ('hir_ea_local_observer', 'hir_ea_local_escape_again', 'hir_ea_local_width',
                 'hir_ea_local_call', 'hir_ea_observing_target', 'hir_ea_mixed_merge'):
        ops, guards = inspect(name)
        require(not guards and 'UNPACK_SEQUENCE' in ops, f'{name}: unsafe scalarization')
    print('HIR advanced aggregate escape verification: ok')


if __name__ == '__main__':
    main()
