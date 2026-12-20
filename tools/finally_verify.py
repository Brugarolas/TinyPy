#!/usr/bin/env python3
"""Compare nested finally/control transfers against the host CPython.

Usage: python3 tools/finally_verify.py path/to/tinypy
"""
import argparse
import itertools
from pathlib import Path
import subprocess
import sys
import tempfile


def fixture():
    actions = ('pass', 'return 1', 'raise ValueError("original")', 'break', 'continue')
    cleanup = ('pass', 'return 2', 'raise KeyError("cleanup")', 'break', 'continue')
    lines = ['results = []']
    names = []
    for i, (body, inner, outer) in enumerate(itertools.product(actions, cleanup, cleanup)):
        name = f'case_{i}'
        names.append(name)
        lines += [f'def {name}(log):', '    for i in range(2):', '        try:',
                  '            try:', '                log.append(("try", i))',
                  f'                {body}', '            finally:',
                  '                log.append(("inner", i))', f'                {inner}',
                  '        finally:', '            log.append(("outer", i))',
                  f'            {outer}', '        log.append(("after", i))',
                  '    else:', '        log.append("loop-else")', '    return "done"']
    lines += ['for fn in [' + ','.join(names) + ']:', '    log = []', '    try:',
              '        result = fn(log)', '    except (ValueError, KeyError) as exc:',
              '        result = type(exc).__name__', '    results.append((result, log))',
              'print(results)']
    return '\n'.join(lines) + '\n', len(names)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('engine', type=Path)
    args = parser.parse_args()
    source, count = fixture()
    with tempfile.TemporaryDirectory(prefix='tinypy-finally-') as tmp:
        script = Path(tmp) / 'matrix.py'
        script.write_text(source)
        reference = subprocess.run([sys.executable, '-Wignore::SyntaxWarning', str(script)],
                                   capture_output=True, timeout=90, check=True)
        candidate = subprocess.run([str(args.engine.resolve()), str(script)],
                                   capture_output=True, timeout=90)
        if candidate.returncode or candidate.stdout != reference.stdout:
            print(candidate.stderr.decode(errors='replace'), file=sys.stderr)
            if candidate.returncode == 0:
                import ast
                before = ast.literal_eval(reference.stdout.decode())
                after = ast.literal_eval(candidate.stdout.decode())
                for i, (a, b) in enumerate(zip(before, after)):
                    if a != b:
                        print(f'case {i}: CPython={a!r}, TinyPy={b!r}', file=sys.stderr)
                if len(before) != len(after):
                    print('Different result counts', file=sys.stderr)
            raise SystemExit('finally differential verification failed')
    print(f'finally differential verification: {count} nested control-flow cases passed')


if __name__ == '__main__':
    main()
