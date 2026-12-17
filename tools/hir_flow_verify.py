#!/usr/bin/env python3
"""Check real exceptional/resumption edges, frame liveness and .pyc round trips."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def run(exe, args, root, env):
    p = subprocess.run([str(exe), *map(str, args)], cwd=root, env=env,
                       capture_output=True, text=True, timeout=60)
    if p.returncode:
        raise RuntimeError(f'{args}: {p.returncode}\n{p.stdout}\n{p.stderr}')
    return p.stdout


def verify(text):
    for name in ('guarded', 'suspended', 'callback', 'waiting'):
        if f'HIR flow {name}:' not in text:
            raise AssertionError(f'missing analysis for {name}')
    for pattern in (r'exception -> p\d+', r'resume -> p\d+', r'resume-throw -> p\d+',
                    r'payload=\(v\d+,v\d+,v\d+\)', r'payload=v[1-9]\d*',
                    r'idom=p\d+', r'live=\(', r'HIR flow: ok'):
        if not re.search(pattern, text):
            raise AssertionError(f'missing flow evidence: {pattern}')
    waiting = text.split('HIR flow waiting:', 1)[1]
    if not re.search(r'p(\d+) @\d+ before[^\n]*\n(?:    [^\n]*\n)*?    resume-throw -> p\1\b', waiting):
        raise AssertionError('AWAIT must forward throwing resumes to the delegate')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--baseline', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    exe = args.executable.resolve(strict=True)
    env = os.environ.copy()
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-flow-') as tmp:
        src = Path(tmp) / 'flow.py'
        src.write_bytes((root / 'tests/hir_flow.py').read_bytes())
        pyc = src.with_suffix('.pyc')
        source = run(exe, [src], root, env)
        verify(source)
        run(exe, ['--compile', src, pyc], root, env)
        loaded = run(exe, [pyc], root, env)
        verify(loaded)
        if source != loaded:
            raise AssertionError('flow inspection changed after serialization')
        if args.baseline:
            old = src.with_name('old.pyc')
            run(args.baseline.resolve(strict=True), ['--compile', src, old], root, env)
            if old.read_bytes() != pyc.read_bytes():
                raise AssertionError('legacy wire format changed')
            if run(exe, [old], root, env) != source:
                raise AssertionError('legacy .pyc flow inspection changed')
    print('HIR exceptional dominance, payloads, frame liveness and .pyc: ok')


if __name__ == '__main__':
    main()
