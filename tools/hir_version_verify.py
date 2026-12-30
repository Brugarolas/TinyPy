#!/usr/bin/env python3
"""Check against real RegVM dumps that range loops with try statements in
their body get a fast copy (hir_version.c, version_handlers) where they can,
keep one copy where they cannot, and that the fast copy keeps a tuple or list
bound in its try body virtual. A build without range versioning (with the JIT)
is skipped."""
import argparse
import os
import subprocess
from pathlib import Path
from hir_verify import parse_dump, require

# BEGIN_TRY in the register code: twice those of the loop body, plus any
# try statement around the loop.
VERSIONED = {
    'never_raises': 2, 'raises_at': 2, 'raises_often': 2, 'partial_updates': 2, 'handler_continue': 2,
    'handler_break': 2, 'handler_return': 2, 'handler_reraises': 3, 'nested_try_in_handler': 4,
    'try_finally': 3, 'try_except_finally': 4, 'try_else': 2, 'handler_reads_tuple': 2,
    'handler_changes_type': 2, 'handler_rebinds_tuple': 2, 'objects': 2, 'lists': 2, 'try_in_inner_loop': 2,
    'calls_in_try': 2, 'uncaught_traceback': 3, 'handler_locals': 2, 'deletes_in_try': 2, 'big_ints': 2,
    'two_tries': 4, 'binding_across_try': 2, 'call_in_handler': 2, 'construct_in_handler': 2,
}
# A handler that goes on into a finally clause: no copy.
SINGLE = {'try_except_finally_falls': 2}
# Bound in the try body, kept virtual there in the fast copy (scalar banks).
VIRTUAL = {'never_raises': 'BUILD_TUPLE', 'handler_rebinds_tuple': 'BUILD_TUPLE'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    env['TINYPY_REGVM_DUMP'] = '1'
    run = subprocess.run([str(args.executable.resolve(strict=True)), str(root / 'tests/hir_try_in_loops.py')],
                         cwd=root, env=env, capture_output=True, text=True, timeout=120)
    require(run.returncode == 0 and run.stdout.strip().endswith('ok'),
            f'Semantic tests failed:\n{run.stdout}\n{run.stderr[-2000:]}')
    functions, _ = parse_dump(run.stderr)

    def ops(name):
        require(name in functions and functions[name], f'Missing dump for {name}')
        return [op for op, _ in functions[name]]

    if ops('plain_reference').count('FOR_ITER') < 2:
        print('HIR range versioning is off in this build: skipped')
        return
    for name, count in {**VERSIONED, **SINGLE}.items():
        actual = ops(name).count('BEGIN_TRY')
        require(actual == count, f'{name}: {actual} BEGIN_TRY, expected {count}')
    for name, build in VIRTUAL.items():
        code = ops(name)
        begin = code.index('BEGIN_TRY')
        body = code[begin:code.index('END_TRY', begin)]
        require(build not in body, f'{name}: {build} in the fast copy\'s try body: {body}')
    print(f'HIR range versioning with try statements: {len(VERSIONED)} loops versioned, {len(SINGLE)} kept: ok')


if __name__ == '__main__':
    main()
