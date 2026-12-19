#!/usr/bin/env python3
"""Verify GVN, scalar LICM and single-component EA in real bytecode dumps."""
import argparse
import os
from pathlib import Path
import subprocess
from hir_verify import parse_dump, require


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--no-licm', action='store_true',
                        help='Expect LICM disabled (the default with JIT)')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    env['TINYPY_REGVM_DUMP'] = '1'
    run = subprocess.run([str(args.executable.resolve(strict=True)),
                          str(root / 'tests/hir_value_numbering.py')],
                         cwd=root, env=env, capture_output=True, text=True, timeout=60)
    require(run.returncode == 0, f'Semantic tests failed:\n{run.stdout}\n{run.stderr}')
    functions, frames = parse_dump(run.stderr)

    def check(name, opcode, count, registers=None):
        require(name in functions and functions[name], f'Missing dump for {name}')
        ops = [op for op, _ in functions[name]]
        require(ops.count(opcode) == count, f'{name}: expected {count} {opcode}, got {ops}')
        if registers is not None:
            require(frames[name] <= registers, f'{name}: unexpectedly large frame: {frames[name]}')
        print(f'{name}: {len(ops)} instructions, {frames[name]} registers, {count} {opcode}')

    check('hir_gvn_local', 'LOAD_I16', 1, 4)
    check('hir_gvn_join', 'LOAD_I16', 2, 7)
    check('hir_gvn_conflict', 'LOAD_I16', 3, 7)
    check('hir_gvn_pool', 'LOAD_CONST', 1, 4)
    check('hir_gvn_float', 'LOAD_CONST', 1, 4)
    check('hir_gvn_signed_zero', 'LOAD_CONST', 2, 4)
    check('hir_gvn_dynamic', 'NOT', 2, 4)
    check('hir_ea_single', 'UNPACK_SEQUENCE', 0, 6)
    # LICM loads each hoisted literal once in the prologue, into a register
    # pinned for the whole function (one more than the loop needed), and
    # hoists the literals of every loop (hir_licm_reentry: two).
    check('hir_licm_loop', 'LOAD_I16', 4 if args.no_licm else 3, 10)
    check('hir_licm_float', 'LOAD_CONST', 4 if args.no_licm else 3, 10)
    check('hir_licm_calls', 'LOAD_I16', 3 if args.no_licm else 2, 11)
    check('hir_licm_nested', 'LOAD_I16', 4 if args.no_licm else 3, 13)
    check('hir_licm_reentry', 'LOAD_I16', 5 if args.no_licm else 3, 11)
    check('hir_licm_control', 'LOAD_I16', 4 if args.no_licm else 3, 10)
    check('hir_licm_dynamic', 'LOAD_I16', 2 if args.no_licm else 1, 9)
    print('HIR phase-6 bytecode and semantic verification: ok')


if __name__ == '__main__':
    main()
