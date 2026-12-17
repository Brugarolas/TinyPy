#!/usr/bin/env python3
"""Verify source SSA inspection, register inspection and bounded legacy HIR decoding."""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from hir_verify import require


def run(exe, args, root, env):
    return subprocess.run([str(exe), *map(str, args)], cwd=root, env=env,
                          capture_output=True, text=True, timeout=60)


def checked(exe, args, root, env):
    p = run(exe, args, root, env)
    require(p.returncode == 0, f'{args}:\n{p.stdout}\n{p.stderr}')
    return p


def checksum(data):
    value = 0
    for byte in data:
        value = (value * 31 + byte) & 0xFFFFFFFF
    return value


def repair_checksum(data):
    struct.pack_into('=I', data, len(data) - 4, checksum(data[:-4]))
    return data


def check_output(p):
    require('HIR inspection: ok' in p.stdout, p.stdout)
    for name in ('hir_inspect_branch', 'hir_inspect_loop', 'hir_inspect_effect',
                 'hir_inspect_handler', 'hir_inspect_generator'):
        require(f'HIR {name}:' in p.stdout and f'RegVM {name}:' in p.stdout, p.stdout)
    require(re.search(r'branch -> B\d+\(', p.stdout), 'Missing branch edges')
    require(re.search(r'B\d+\(v\d+', p.stdout), 'Missing SSA block parameters')
    require('handler-entry -> B' in p.stdout, 'Missing handler edge')
    require('YIELD_RESUME' in p.stdout, 'Missing suspension operation')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--baseline', type=Path)
    parser.add_argument('--eager', action='store_true')
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    exe = args.executable.resolve(strict=True)
    baseline = args.baseline.resolve(strict=True) if args.baseline else None
    env = os.environ.copy()
    for name in ('TINYPY_REGVM_DUMP', 'TINYPY_JIT_TRACE', 'TINYPY_REGVM_OPSTATS'):
        env.pop(name, None)
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-inspection-') as tmp:
        tmp = Path(tmp)
        src = tmp / 'inspection.py'
        src.write_bytes((root / 'tests/hir_inspection.py').read_bytes())
        p = checked(exe, [src], root, env)
        check_output(p)
        if args.eager:
            for name in ('hir_inspect_branch', 'hir_inspect_loop', 'hir_inspect_handler',
                         'hir_inspect_generator'):
                require(f'[TinyPy parser SSA] {name}:' in p.stderr,
                        f'Missing actual parser-origin emission for {name}:\n{p.stderr}')
        pyc = tmp / 'inspection.pyc'
        checked(exe, ['--compile', src, pyc], root, env)
        loaded = checked(exe, [pyc], root, env)
        check_output(loaded)
        require(p.stdout == loaded.stdout, 'Source and loaded disassembly differ')
        original = pyc.read_bytes()
        if baseline:
            old = tmp / 'old.pyc'
            checked(baseline, ['--compile', src, old], root, env)
            require(old.read_bytes() == original, 'The legacy wire format changed')
            check_output(checked(exe, [old], root, env))
        # The checksum is intentionally recomputed: exercise the HIR decoder,
        # not just the checksum guard. Test root and nested operation sections.
        root_count = original.index(b'\0', 4) + 1
        nested_name = b'{hir_inspect_branch\0'
        nested_count = original.index(nested_name) + len(nested_name)
        count = struct.unpack_from('=i', original, root_count)[0]
        locations_count = root_count + 6 + 4 * count
        mutations = (
            (root_count, '=i', -1),
            (root_count, '=i', 0x7FFFFFFF),
            (root_count + 5, '=H', 0xFFFF),
            (locations_count, '=i', count - 1),
            (nested_count + 5, '=H', 0xFFFF),
        )
        for i, (offset, fmt, value) in enumerate(mutations):
            bad = bytearray(original)
            struct.pack_into(fmt, bad, offset, value)
            corrupt = tmp / f'bad-{i}.pyc'
            corrupt.write_bytes(repair_checksum(bad))
            result = run(exe, [corrupt], root, env)
            require(result.returncode > 0 and 'invalid HIR operation' in result.stdout + result.stderr,
                    f'Corrupted HIR was not rejected cleanly: {i}\n{result.returncode}\n{result.stdout}\n{result.stderr}')
    print('HIR inspection, parser graph, serialization and malformed sections: ok')


if __name__ == '__main__':
    main()
