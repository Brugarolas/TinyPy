#!/usr/bin/env python3
"""Compare cold-process elapsed time and peak RSS for generated frontend workloads."""
import argparse
import os
from pathlib import Path
import platform
import re
import signal
import subprocess
import statistics
import tempfile
import threading
import time


def fixtures():
    n = 20_000
    yield 'large_linear', ('def large(x):\n' + '    x = x + 1\n' * n +
                           f'    return x\nassert large(0) == {n}\n')
    n = 1_000
    yield 'branching', ('def choose(flag):\n' + '    x = not (1 if flag else 2)\n' * n +
                        '    return x\nassert choose(True) is False\n')
    yield 'branching_no_int', ('def choose(flag):\n' + '    x = not (True if flag else False)\n' * n +
                               '    return x\nassert choose(False) is True\n')
    n = 500
    yield 'many_small', (''.join(f'def fn_{i}(x):\n    return not x\n' for i in range(n)) +
                         ''.join(f'assert fn_{i}(False) is True\n' for i in range(n)))


def run(exe, script, output, timeout):
    # A separate, small time(1) process avoids counting a Python driver's
    # inherited pre-exec RSS high-water mark in the measured child.
    rss_file = output.with_suffix('.rss')
    darwin = platform.system() == 'Darwin'
    command = ['/usr/bin/time', '-l'] if darwin else ['/usr/bin/time', '-f', '%M', '-o', str(rss_file)]
    command += [str(exe), str(script)]
    env = {k: v for k, v in os.environ.items() if not k.startswith('TINYPY_')}
    env['LC_ALL'] = 'C'
    with output.open('wb') as log:
        start = time.perf_counter_ns()
        proc = subprocess.Popen(command, env=env, stdout=subprocess.DEVNULL, stderr=log,
                                start_new_session=True)
        expired = threading.Event()
        def terminate():
            expired.set()
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        timer = threading.Timer(timeout, terminate)
        timer.start()
        try:
            rc = proc.wait()
        finally:
            timer.cancel()
            timer.join()
        if expired.is_set():
            raise subprocess.TimeoutExpired(command, timeout)
        elapsed = (time.perf_counter_ns() - start) / 1e6
    log = output.read_text(errors='replace')
    if rc:
        raise RuntimeError(f'{exe} failed ({rc}): {log[-4000:]}')
    if darwin:
        match = re.search(r'^\s*(\d+)\s+maximum resident set size\s*$', log, re.MULTILINE)
        if not match:
            raise RuntimeError('Could not read Darwin peak RSS')
        rss = int(match.group(1)) / 1024
    else:
        rss = int(rss_file.read_text().strip())
    return elapsed, rss


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('baseline', type=Path)
    parser.add_argument('candidate', type=Path)
    parser.add_argument('--runs', type=int, default=15)
    parser.add_argument('--timeout', type=float, default=120)
    args = parser.parse_args()
    if platform.system() not in ('Linux', 'Darwin') or not Path('/usr/bin/time').is_file():
        parser.error('This benchmark requires Linux or macOS with /usr/bin/time.')
    if args.runs < 1 or args.timeout <= 0:
        parser.error('runs and timeout must be positive')
    exes = [args.baseline.resolve(strict=True), args.candidate.resolve(strict=True)]
    with tempfile.TemporaryDirectory(prefix='tinypy-hir-front-') as tmp:
        path = Path(tmp) / 'workload.py'
        output = Path(tmp) / 'child.log'
        print('workload,baseline_ms,candidate_ms,baseline_peak_kib,candidate_peak_kib', flush=True)
        for name, source in fixtures():
            path.write_text(source, encoding='utf-8')
            for exe in exes:
                run(exe, path, output, args.timeout)
            results = [[], []]
            for i in range(args.runs):
                for j in (i % 2, 1 - i % 2):
                    results[j].append(run(exes[j], path, output, args.timeout))
            times = [statistics.median(r[0] for r in sample) for sample in results]
            rss = [statistics.median(r[1] for r in sample) for sample in results]
            print(f'{name},{times[0]:.3f},{times[1]:.3f},{rss[0]:.1f},{rss[1]:.1f}', flush=True)


if __name__ == '__main__':
    main()
