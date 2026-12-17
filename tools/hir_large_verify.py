#!/usr/bin/env python3
"""Exercise structural SSA beyond the former 32K/8K source budgets."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile


def run(exe, script, function, operations, diagnostics, root, registers=None):
    env = os.environ.copy()
    for key in ('TINYPY_REGVM_DUMP', 'TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE',
                'TINYPY_REGVM_OPSTATS', 'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    result = subprocess.run([str(exe), str(script)], cwd=root, env=env,
                            capture_output=True, text=True, timeout=120)
    if result.returncode:
        raise RuntimeError(f'{function} failed: {result.stdout}\n{result.stderr}')
    if diagnostics:
        marker = f'[TinyPy HIR direct] {function}: {operations} operations,'
        if registers is not None:
            marker += f' {registers} registers'
        if marker not in result.stderr or '[TinyPy HIR compatibility]' in result.stderr:
            raise RuntimeError(f'Missing direct SSA marker for {function}: {result.stderr}')
    print(f'{function}: {operations} source operations, execution passed')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--diagnostics', action='store_true')
    args = parser.parse_args()
    exe = args.executable.resolve(strict=True)
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-large-') as tmp:
        path = Path(tmp) / 'large.py'
        for n in (9000, 20000):
            path.write_text('def hir_large(x):\n' + '    x = x + 1\n' * n +
                            f'    return x\nassert hir_large(0) == {n}\n', encoding='utf-8')
            run(exe, path, 'hir_large', 4*n+3, args.diagnostics, root, registers=2)
        n = 23000
        path.write_text('def hir_large_gen():\n' + '    x = (1, 2, 3, (yield 4))\n' * n +
                        '    yield x\ng = hir_large_gen()\nassert next(g) == 4\n' +
                        f'for i in range({n-1}):\n    assert g.send(i) == 4\n' +
                        'assert g.send(99) == (1, 2, 3, 99)\n', encoding='utf-8')
        run(exe, path, 'hir_large_gen', 8*n+5, args.diagnostics, root, registers=6)
        n = 2000
        expression = 'a + (' * n + 'a' + ')' * n
        path.write_text('def hir_large_deep(a,b,c,d):\n    return ' + expression +
                        f'\nassert hir_large_deep(2,0,0,0) == {2*(n+1)}\n', encoding='utf-8')
        run(exe, path, 'hir_large_deep', 2*n+3, args.diagnostics, root, registers=5)
        # Every old alias of a must survive the named-expression store.
        expression = 'a + (' * n + '(a := b)' + ')' * n
        path.write_text('def hir_large_alias(a,b,c,d):\n    return ' + expression +
                        f'\nassert hir_large_alias(2,7,0,0) == {2*n+7}\n', encoding='utf-8')
        run(exe, path, 'hir_large_alias', 2*n+5, args.diagnostics, root)
    print('Large structural SSA verification: ok')


if __name__ == '__main__':
    main()
