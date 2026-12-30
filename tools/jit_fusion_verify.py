#!/usr/bin/env python3
"""Check against the JIT's trace (TINYPY_JIT_TRACE) that the loops of
tests/jit/fused_generators.py whose generator or body calls a function the
region inlines are fused with their generator (native.c try_fused_region),
as the plain ones are. A build without the JIT is skipped."""
import argparse
import os
import re
import subprocess
from pathlib import Path

# (consumer, generator) pairs that must be fused.
FUSED = [
    ('sum_evens', 'evens'),                  # nothing inlined: the reference
    ('body_calls', 'evens'),                 # a call inlined in the consumer's body
    ('body_divides', 'evens'),               # ... that leaves the region when it would raise
    ('gen_calls', 'squares'),                # calls inlined in the generator's loop
    ('both_call', 'squares'),                # in both
    ('gen_divides_shifted', 'shifted_calls'),  # in the generator's, leaving when it would raise
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_REGVM_OPSTATS', 'TINYPY_JIT_TRACE_LIR', 'TINYPY_JIT_PERFMAP',
                'TINYPY_JIT_NOFUSE', 'TINYPY_JIT_FUEL'):
        env.pop(key, None)
    env['TINYPY_JIT_TRACE'] = '1'
    run = subprocess.run([str(args.executable.resolve(strict=True)), str(root / 'tests/jit/fused_generators.py')],
                         cwd=root / 'tests/jit', env=env, capture_output=True, text=True, timeout=300)
    if run.returncode != 0 or not run.stdout.strip().endswith('ok'):
        raise RuntimeError(f'Semantic tests failed:\n{run.stdout}\n{run.stderr[-2000:]}')
    consumer = None
    fused = set()
    compiled = False
    for line in run.stderr.splitlines():
        m = re.match(r'\[TinyPy JIT\] (\S+): compile request', line)
        if m:
            consumer = m.group(1)
            compiled = True
            continue
        m = re.match(r'\[TinyPy JIT\] (\S+): fused region at the loop pc=\S+ built', line)
        if m:
            fused.add((consumer, m.group(1)))
    if not compiled:
        print('no JIT in this build: skipped')
        return
    missing = [pair for pair in FUSED if pair not in fused]
    if missing:
        raise RuntimeError(f'not fused: {missing}')
    print(f'JIT generator fusion with inlined calls: {len(FUSED)} loops fused: ok')


if __name__ == '__main__':
    main()
