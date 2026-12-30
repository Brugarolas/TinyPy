"""Run benchmarks serially; report workload or process timing and keep raw samples.

python tools/benchmark_compare.py --engine before=tmp/perf/tinypy-before.exe \
    --engine after=build-mimalloc-jit/release-mingw-x64/bin/tinypy.exe \
    --engine cpython=python --repeat 5 --output tmp/perf/results.json

Use --all --timing wall to compare every script, including startup and JIT warmup.

After the timed runs, each benchmark runs once more per engine with
TINYPY_JIT_STATS=1: a benchmark that ends with native entries given up
(disabled_entries: a loop or a function the JIT left to the interpreter for
the rest of the run) is listed in a warning, with the entries, and in the
output file. --no-entry-check skips that.
"""
import argparse
import hashlib
import json
import os
import platform
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", action="append", required=True, metavar="NAME=EXE")
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--benchmarks", nargs="+", default=["fib", "primes", "sort", "vec"])
    parser.add_argument("--all", action="store_true", help="Run every benchmarks/*.py workload")
    parser.add_argument("--timing", choices=["auto", "wall", "workload"], default="auto",
                        help="auto uses printed timing when available, otherwise process wall time")
    parser.add_argument("--no-entry-check", action="store_true",
                        help="Skip the extra run that looks for native entries given up")
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    root = Path(__file__).resolve().parents[1]
    if args.all:
        args.benchmarks = sorted(path.stem for path in (root / "benchmarks").glob("*.py"))
    engines = dict(item.split("=", 1) for item in args.engine)
    engines = {name: str(Path(exe).resolve()) if Path(exe).is_file() else exe
               for name, exe in engines.items()}
    fingerprints = {}
    for name, exe in engines.items():
        resolved = shutil.which(exe)
        if resolved is not None:
            fingerprints[name] = hashlib.sha256(Path(resolved).read_bytes()).hexdigest()
    samples = {name: {engine: [] for engine in engines} for name in args.benchmarks}
    env = os.environ.copy()
    for key in ("TINYPY_JIT_STATS", "TINYPY_JIT_TRACE", "TINYPY_REGVM_DUMP", "TINYPY_REGVM_OPSTATS", "TINYPY_JIT_PERFMAP"):
        env.pop(key, None)
    # Rotate engine order to reduce drift bias, never run timed processes concurrently.
    for trial in range(args.repeat):
        order = list(engines)
        order = order[trial % len(order):] + order[:trial % len(order)]
        for name in args.benchmarks:
            for engine in order:
                start = time.perf_counter()
                run = subprocess.run([engines[engine], str(root / "benchmarks" / (name + ".py"))],
                                     cwd=root, env=env, text=True, capture_output=True,
                                     timeout=180, check=True)
                wall = time.perf_counter() - start
                match = re.search(r"[Tt]ime\s*=\s*([0-9.]+)\s*s", run.stdout)
                if match is None and args.timing == "workload":
                    raise RuntimeError("No workload timing in " + repr(run.stdout))
                metric = "workload" if match is not None and args.timing != "wall" else "wall"
                seconds = float(match[1]) if metric == "workload" else wall
                samples[name][engine].append({"seconds": seconds, "wall_seconds": wall,
                                              "metric": metric,
                                              "stdout": run.stdout, "stderr": run.stderr})
                print(f"{trial + 1}/{args.repeat} {name:8} {engine:12} {seconds:.6f}s", flush=True)
    print("\nMedian seconds (" + args.timing + "):")
    for name, results in samples.items():
        print(name + ": " + ", ".join(f"{engine}={statistics.median(s['seconds'] for s in runs):.6f}"
                                      for engine, runs in results.items()))
    given_up = {} if args.no_entry_check else entries_given_up(root, engines, args.benchmarks, env)
    if given_up:
        print("\nWARNING: native entries given up (the code they led to runs interpreted from then on):")
        for name, found in given_up.items():
            for engine, entry in found.items():
                print(f"  {name:20} {engine:12} {entry['count']}: " + "; ".join(entry["entries"]))
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps({"engines": engines, "timing": args.timing,
                                          "sha256": fingerprints,
                                          "platform": platform.platform(),
                                          "python": platform.python_version(),
                                          "disabled_entries": given_up,
                                          "samples": samples}, indent=2))


def entries_given_up(root, engines, benchmarks, env):
    """{benchmark: {engine: {"count": n, "entries": [...]}}} for the runs that end with
    disabled_entries != 0 under TINYPY_JIT_STATS=1 (one run more each, not timed). An
    engine that prints no such statistics (CPython, a build without the JIT) is asked once."""
    env = dict(env, TINYPY_JIT_STATS="1")
    given_up = {}
    silent = set()
    for name in benchmarks:
        for engine, exe in engines.items():
            if engine in silent:
                continue
            run = subprocess.run([exe, str(root / "benchmarks" / (name + ".py"))], cwd=root, env=env,
                                 text=True, capture_output=True, timeout=180)
            match = re.search(r"\bdisabled_entries=(\d+)", run.stderr)
            if match is None:
                silent.add(engine)
            elif int(match[1]) != 0:
                given_up.setdefault(name, {})[engine] = {
                    "count": int(match[1]), "entries": re.findall(r"disabled entry: (.*)", run.stderr)}
    return given_up


if __name__ == "__main__":
    main()
