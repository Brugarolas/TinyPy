#!/usr/bin/env python3
"""Verify special-control rewrites, dynamic payloads and wire compatibility."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from hir_verify import parse_dump, require


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--baseline', type=Path)
    parser.add_argument('--disabled', action='store_true')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    exe = args.executable.resolve(strict=True)
    env = os.environ.copy()
    env['TINYPY_REGVM_DUMP'] = '1'
    src = root / 'tests/hir_exception_ssa.py'

    def run(binary, *argv):
        result = subprocess.run([str(binary), *map(str, argv)], cwd=root, env=env,
                                capture_output=True, text=True, timeout=60)
        require(result.returncode == 0, result.stdout + '\n' + result.stderr)
        return result

    def verify(binary, source, disabled):
        result = run(binary, source)
        require('HIR exceptional SCCP and suspended state: ok' in result.stdout, result.stdout)
        functions, _ = parse_dump(result.stderr)
        def ops(name):
            require(name in functions, 'Missing lowering: ' + name)
            return [op for op, _ in functions[name]]
        branch = ops('hir_special_branch')
        require(('CALL' in branch) == disabled, f'Constant branch: {branch}')
        require(('NOT' in branch) == disabled, f'Handler literal: {branch}')
        guarded = ops('hir_special_try')
        require(('NOT' in guarded) == disabled, f'Try/handler folding: {guarded}')
        require('BEGIN_TRY' in guarded and 'RAISE' in guarded, 'Handler was removed')
        effect = ops('hir_special_effect')
        require('NOT' in effect, 'Dynamic truth conversion was removed')
        gen = ops('hir_special_generator')
        require(gen.count('NOT') == (2 if disabled else 1), f'Generator NOT: {gen}')
        require('YIELD_RESUME' in gen, 'Missing resume operation')
        require('AWAIT' in ops('hir_special_await') and 'NOT' in ops('hir_special_await'),
                'Dynamic await operand was removed')

    verify(exe, src, args.disabled)
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-special-') as folder:
        pyc = Path(folder) / 'new.pyc'
        run(exe, '--compile', src, pyc)
        verify(exe, pyc, args.disabled)
        if args.baseline:
            baseline = args.baseline.resolve(strict=True)
            old = Path(folder) / 'old.pyc'
            run(baseline, '--compile', src, old)
            require(old.read_bytes() == pyc.read_bytes(), 'Legacy wire format changed')
            verify(baseline, src, True)
            verify(exe, old, args.disabled)
    print('HIR exceptional SCCP, payloads, GC and .pyc verification: ok')


if __name__ == '__main__':
    main()
