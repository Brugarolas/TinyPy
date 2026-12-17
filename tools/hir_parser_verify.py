#!/usr/bin/env python3
"""Check parser SSA, memo hits, dependency invalidation and legacy .pyc compatibility."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

from hir_verify import require


def run(exe, arguments, root, env):
    p = subprocess.run([str(exe), *map(str, arguments)], cwd=root, env=env,
                       capture_output=True, text=True, timeout=60)
    require(p.returncode == 0, f'{arguments}:\n{p.stdout}\n{p.stderr}')
    return p


def check_hits(p):
    for name in ('hir_memo_fib', 'hir_memo_linear', 'hir_memo_loop', 'hir_memo_many'):
        m = re.search(r'^\[memo\] ' + name + r': .*? hits=(\d+)\b', p.stderr, re.M)
        require(m and int(m.group(1)) > 0, f'No cache hits for {name}:\n{p.stderr}')
    require('HIR parser and memoization: ok' in p.stdout, p.stdout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--baseline', type=Path, help='Previous TinyPy executable with the legacy wire format')
    parser.add_argument('--eager', action='store_true',
                        help='Require parser SSA diagnostics (enable EAGER and DIAGNOSTICS)')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    exe = args.executable.resolve(strict=True)
    baseline = args.baseline.resolve(strict=True) if args.baseline else None
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP', 'TINYPY_REGVM_DUMP'):
        env.pop(key, None)
    env.update(TINYPY_MEMO='1', TINYPY_MEMO_STATS='1')
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-parser-') as tmp:
        tmp = Path(tmp)
        src = tmp / 'probe.py'
        src.write_bytes((root / 'tests/hir_parser_memo.py').read_bytes())
        pyc = tmp / 'probe.pyc'
        source = run(exe, [src], root, env)
        check_hits(source)
        if args.eager:
            for name in ('hir_memo_linear', 'hir_memo_loop', 'hir_memo_fib'):
                require(f'[TinyPy parser SSA] {name}:' in source.stderr,
                        f'{name} did not use parser-origin SSA')
        run(exe, ['--compile', src, pyc], root, env)
        loaded = run(exe, [pyc], root, env)
        check_hits(loaded)
        if baseline:
            old = tmp / 'old.pyc'
            run(baseline, ['--compile', src, old], root, env)
            require(old.read_bytes() == pyc.read_bytes(), 'Legacy projection changed serialized bytes')
            check_hits(run(exe, [old], root, env))
            check_hits(run(baseline, [pyc], root, env))
        disabled = run(exe, [src], root, dict(env, TINYPY_MEMO='0'))
        require('HIR parser and memoization: ok' in disabled.stdout, disabled.stdout)
        require(not re.search(r'^\[memo\] hir_memo_', disabled.stderr, re.M),
                'Memoization disabled but tables were created')
    print('Parser HIR, memo summaries, source/pyc compatibility: ok')


if __name__ == '__main__':
    main()
