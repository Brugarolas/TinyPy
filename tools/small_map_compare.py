#!/usr/bin/env python3
"""Compare real small-map users in two TinyPy binaries (serial, alternating order).

python3 tools/small_map_compare.py /tmp/tinypy-before path/to/tinypy --runs 9
Times exclude source generation, imports, and process startup.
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
    timer = 'import time\nt0 = time.perf_counter()\n'
    end = '\nprint("Time =", time.perf_counter() - t0)\n'
    for n, repeat in ((4, 2000), (256, 200), (16384, 5)):
        source = 'items = (' + ','.join(repr(f'constant-{i:08d}') for i in range(n)) + ')\n'
        yield f'compile_strings_{n}', f'source = {source!r}\n' + timer + f'for _ in range({repeat}):\n    code = compile(source, "<strings>", "exec")\n' + end
    yield 'compile_many_small', ('source = ' + repr(''.join(f'def fn_{i}(x):\n    return not x\n' for i in range(500))) + '\n' + timer + 'for _ in range(20):\n    code = compile(source, "<functions>", "exec")\n' + end)
    for n, repeat in ((16, 2000), (4096, 10)):
        source = ''.join(f'name_{(i * 4051) % n} = 1\n' for i in range(n))
        yield f'compile_names_{n}', f'source = {source!r}\n' + timer + f'for _ in range({repeat}):\n    code = compile(source, "<names>", "exec")\n' + end
    for n in (4, 256, 16384):
        setup = ('import array2d\nfrom vmath import vec2i\n' +
                 f'n = {n}\npositions = [vec2i(((i * 4051) % n) * 2, 0) for i in range(n)]\n')
        yield f'chunks_build_{n}', setup + timer + f'for _ in range({max(2, 32768 // n)}):\n    a = array2d.chunked_array2d(2, 0, auto_add_chunk=True)\n    for p in positions:\n        a[p] = 1\n' + end + 'assert len(a) == n\n'
        yield f'chunks_read_{n}', setup + 'a = array2d.chunked_array2d(2, 1, auto_add_chunk=True)\nfor p in positions:\n    a[p] = 1\n' + timer + 'total = 0\nfor _ in range(200000 // n + 1):\n    for p in positions:\n        total += a[p]\n' + end + 'assert total >= 200000\n'
        ready = setup + 'a = array2d.chunked_array2d(2, 1, auto_add_chunk=True)\nfor p in positions:\n    a[p] = 1\n'
        for operation, expression in (('iterate', 'list(a)'), ('copy', 'a.copy()')):
            yield f'chunks_{operation}_{n}', ready + timer + f'for _ in range({max(2, 32768 // n)}):\n    result = {expression}\n' + end + 'assert len(result) == n\n'
    yield 'pickle_loads_small', ('import pickle\ndata = pickle.dumps([1, 2, 3])\n' + timer + 'for _ in range(100000):\n    obj = pickle.loads(data)\n' + end + 'assert obj == [1, 2, 3]\n')
    for n in (1, 4, 64):
        yield f'profiler_{n}_sources', ('import tinypy\nfuncs = []\n' + f'for i in range({n}):\n    scope = {{}}\n    exec(compile("def f(x):\\n    return x + 1\\n", "<profile-" + str(i) + ">", "exec"), scope)\n    funcs.append(scope["f"])\n' + timer + 'tinypy.profiler_begin()\nfor _ in range(100000 // len(funcs)):\n    for f in funcs:\n        f(1)\nreport = tinypy.profiler_report()\n' + end + f'assert len(report["records"]) >= {n}\n')
    for n in (1, 4, 16):
        args = ', '.join(f'k{i}=0' for i in range(n))
        yield f'kwargs_{n}', f'def f({args}):\n    return k0\n' + timer + 'for _ in range(300000):\n    f(k0=1)\n' + end


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--runs', type=int, default=9)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--only', nargs='*')
    args = parser.parse_args()
    if args.runs < 1:
        parser.error('--runs must be positive')
    exes = [args.baseline.resolve(strict=True), args.candidate.resolve(strict=True)]
    env = {k: v for k, v in os.environ.items() if not k.startswith('TINYPY_')}
    samples = {}
    with tempfile.TemporaryDirectory(prefix='tinypy-small-map-') as tmp:
        script = Path(tmp) / 'workload.py'
        for name, source in fixtures():
            if args.only and not any(part in name for part in args.only):
                continue
            script.write_text(source)
            results = [[], []]
            for i in range(args.runs + 1):
                for j in (i % 2, 1 - i % 2):
                    run = subprocess.run([str(exes[j]), str(script)], capture_output=True,
                                         text=True, timeout=120, env=env)
                    if run.returncode:
                        raise RuntimeError(f'{name} failed with {exes[j]}: {run.stderr}')
                    match = re.search(r'Time = ([0-9.eE+-]+)', run.stdout)
                    if match is None:
                        raise RuntimeError(run.stdout)
                    if i:
                        results[j].append(float(match[1]) * 1000)
            before, after = [statistics.median(r) for r in results]
            print(f'{name:26} {before:9.3f} -> {after:9.3f} ms  ({after / before:.3f}x)', flush=True)
            samples[name] = results
    if args.output:
        args.output.write_text(json.dumps({'engines': [str(p) for p in exes], 'milliseconds': samples}, indent=2))


if __name__ == '__main__':
    main()
