#!/usr/bin/env python3
"""Compare frame sizes and semantics in two real TinyPy binaries."""
import argparse
import os
from pathlib import Path
import subprocess
from hir_verify import parse_dump, require


def run(executable, script, root):
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS',
                'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP'):
        env.pop(key, None)
    env['TINYPY_REGVM_DUMP'] = '1'
    result = subprocess.run([str(executable.resolve(strict=True)), str(script)],
                            cwd=root, env=env, text=True, capture_output=True, timeout=60)
    require(result.returncode == 0, f'{executable} failed:\n{result.stdout}\n{result.stderr}')
    operations, frames = parse_dump(result.stderr)
    return result.stdout, operations, frames


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('reference', type=Path, help='Phase 6 or TINYPY_HIR_REGALLOC=0 build')
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--no-canonical-reuse', action='store_true',
                        help='Expect the JIT build (canonical reuse disabled by default)')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    script = root / 'tests/hir_register_allocation.py'
    stdout, old_ops, old_frames = run(args.reference, script, root)
    actual, new_ops, new_frames = run(args.candidate, script, root)
    require(stdout == actual, 'Reference and candidate stdout differ')
    names = sorted(name for name in old_frames if name.startswith('hir_ra_'))
    require(bool(names), 'No frame probes found')
    for name in names:
        require(name in new_frames, f'Missing frame: {name}')
        require(new_frames[name] <= old_frames[name], f'Frame grew: {name}')
        require(len(new_ops[name]) == len(old_ops[name]), f'Instruction count changed: {name}')
        print(f'{name}: {old_frames[name]} -> {new_frames[name]} registers')
    expected = 6 if args.no_canonical_reuse else 5
    require(new_frames.get('hir_ra_merge', 256) <= expected, 'Merge did not compact')
    require(new_frames.get('hir_ra_closure', 256) <= 3, 'Unused register tail retained')
    print('HIR register allocation frame and semantic verification: ok')


if __name__ == '__main__':
    main()
