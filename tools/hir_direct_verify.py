#!/usr/bin/env python3
"""Exercise the direct SSA emitter, including the former stack-depth limit."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile
from hir_verify import parse_dump, require


def run(executable, script, root):
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    env['TINYPY_REGVM_DUMP'] = '1'
    return subprocess.run([str(executable), str(script)], cwd=root, env=env,
                          capture_output=True, text=True, timeout=60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--disabled', action='store_true', help='Expect TINYPY_HIR_DIRECT_LOWER=0')
    parser.add_argument('--diagnostics', action='store_true', help='Require TINYPY_HIR_DIRECT_DIAGNOSTICS=1 markers')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    executable = args.executable.resolve(strict=True)
    normal = run(executable, root / 'tests/hir_direct_lowering.py', root)
    require(normal.returncode == 0, normal.stdout + normal.stderr)
    if args.diagnostics and not args.disabled:
        for name in ('math', 'merge', 'alias', 'loop', 'call', 'keyword', 'short',
                     'unpack', 'aggregate', 'dict', 'method', 'fold', 'gvn'):
            require(f'[TinyPy HIR direct] hir_direct_{name}:' in normal.stderr,
                    f'Function did not use direct SSA emission: {name}')
    if not args.disabled:
        extended = run(executable, root / 'tests/hir_direct_extended.py', root)
        require(extended.returncode == 0, extended.stdout + extended.stderr)
        if args.diagnostics:
            for name in ('global', 'delete', 'chain', 'chain_prefix', 'star',
                         'varargs', 'pattern', 'import', 'regional', 'virtual',
                         'hoist', 'handler', 'suspend', 'with', 'async'):
                require(f'[TinyPy HIR direct] hir_direct_{name}:' in extended.stderr,
                        f'Extended case did not use direct SSA emission: {name}')
        functions, frames = parse_dump(extended.stderr)
        for name in ('regional', 'virtual'):
            ops = {op for op, _ in functions['hir_direct_' + name]}
            require(not ops.intersection({'BUILD_LIST', 'UNPACK_SEQUENCE'}),
                    f'Lost scalar replacement in {name}: {ops}')
        require(frames['hir_direct_delete'] == 0, 'DELETE_GLOBAL needs no value register')
        print('Extended direct emission: 15 regression functions')
    expression = 'a'
    for _ in range(251):
        expression = 'a + (' + expression + ')'
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-direct-') as tmp:
        path = Path(tmp) / 'deep.py'
        path.write_text('def hir_direct_deep(a,b,c,d):\n    return ' + expression +
                        '\nassert hir_direct_deep(2,0,0,0)==504\n', encoding='utf-8')
        deep = run(executable, path, root)
    if args.disabled:
        require(deep.returncode != 0 and 'exhaust 8-bit register space' in (deep.stdout + deep.stderr),
                'Expected the old operand-stack limit')
    else:
        require(deep.returncode == 0, deep.stdout + deep.stderr)
        functions, frames = parse_dump(deep.stderr)
        require(frames.get('hir_direct_deep') == 5, f'Unexpected frame: {frames}')
        require(len(functions['hir_direct_deep']) == 252, 'Unexpected deep-expression bytecode')
        if args.diagnostics:
            require('[TinyPy HIR direct] hir_direct_deep:' in deep.stderr, 'Missing direct emitter marker')
        print('Former 256-slot limit: 505 source operations -> 252 instructions, 5 registers')
    if not args.disabled:
        with tempfile.TemporaryDirectory(prefix='tinypy-hir-large-') as tmp:
            path = Path(tmp) / 'large.py'
            path.write_text('"""Preserve the module tracing anchor."""\n'
                            'def hir_direct_large(x):\n' +
                            '    x = x + 1\n' * 3500 +
                            '    return x\nassert hir_direct_large(0) == 3500\n',
                            encoding='utf-8')
            large = run(executable, path, root)
        require(large.returncode == 0, large.stdout + large.stderr)
        if args.diagnostics:
            require('[TinyPy HIR direct] hir_direct_large:' in large.stderr,
                    'Large function did not use structural SSA emission')
            require('[TinyPy HIR compatibility]' not in large.stderr,
                    'Large source or module required compatibility lowering')
        print('Large structural SSA: 3500 assignments, no compatibility lowering required')
    print('HIR direct emission verification: ok')


if __name__ == '__main__':
    main()
