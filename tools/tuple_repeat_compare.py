#!/usr/bin/env python3
"""Compare tuple repetition with the existing tuple(list * n) workaround.

python3 tools/tuple_repeat_compare.py BASELINE CANDIDATE --runs 13 --output results.json
The candidate also runs the unchanged workaround as a performance control.
"""
import argparse
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
import tempfile


def fixtures():
    for name, setup, width, count in (
        ('ints_16x16', 'values = list(range(16))', 16, 16),
        ('objects_8x16', 'values = [{}] * 8', 8, 16),
        ('bools_16x16', 'values = [True, False] * 8', 16, 16),
        ('singleton_x256', 'values = [None]', 1, 256),
        ('ints_128x128', 'values = list(range(128))', 128, 128),
        ('identity_x1', 'values = list(range(16))', 16, 1),
        ('zero', 'values = list(range(16))', 16, 0),
        ('empty', 'values = []', 0, 9223372036854775807),
    ):
        length = width * count
        loops = max(1000, min(100000, 3000000 // max(1, length)))
        prefix = f'import time\n{setup}\nsource = tuple(values)\ncount = {count}\n'
        suffix = (f'\nt0 = time.perf_counter()\nresult = run(values, source, count, {loops})\n'
                  'print("Time =", time.perf_counter() - t0)\n'
                  f'assert len(result) == {length}\n')
        if length:
            suffix += 'assert result[0] is source[0]\nassert result[-1] is source[-1]\n'
        def source(expression):
            return prefix + ('def run(values, source, count, loops):\n'
                             '    for _ in range(loops):\n'
                             f'        result = {expression}\n'
                             '    return result\n') + suffix
        yield name, source('tuple(values * count)'), source('source * count')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--runs', type=int, default=13)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    if args.runs < 1:
        parser.error('--runs must be positive')
    engines = [args.baseline.resolve(strict=True), args.candidate.resolve(strict=True)]
    labels = ('before_workaround', 'after_workaround', 'after_direct')
    env = {k: v for k, v in os.environ.items() if not k.startswith('TINYPY_')}
    samples = {}
    with tempfile.TemporaryDirectory(prefix='tinypy-tuple-repeat-') as tmp:
        script = Path(tmp) / 'repeat.py'
        for name, workaround, direct in fixtures():
            results = [[], [], []]
            for i in range(args.runs + 1):
                order = list(range(3))
                order = order[i % 3:] + order[:i % 3]
                for j in order:
                    script.write_text(direct if j == 2 else workaround)
                    engine = engines[0 if j == 0 else 1]
                    run = subprocess.run([str(engine), str(script)], env=env,
                                         capture_output=True, text=True, timeout=120)
                    if run.returncode:
                        raise RuntimeError(f'{name}/{labels[j]} failed: {run.stderr}')
                    match = re.search(r'Time = ([0-9.eE+-]+)', run.stdout)
                    if not match:
                        raise RuntimeError(run.stdout)
                    if i:
                        results[j].append(float(match[1]) * 1000)
            before, control, after = [statistics.median(r) for r in results]
            print(f'{name:17} {before:9.3f} -> {after:9.3f} ms  '
                  f'({before / after:.2f}x faster); workaround after={control:.3f} ms', flush=True)
            samples[name] = dict(zip(labels, results))
    if args.output:
        args.output.write_text(json.dumps({'engines': [str(p) for p in engines],
                                          'milliseconds': samples}, indent=2))


if __name__ == '__main__':
    main()
