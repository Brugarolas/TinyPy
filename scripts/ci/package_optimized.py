"""Validate and package a native release + full LTO + JIT + PGO CLI build.

Run from a fresh repository checkout after build/tinypy.build.ts --pgo-train.
Only the standard Python library is needed. No compiler outputs are rebuilt.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile


ROOT = Path(__file__).resolve().parents[2]


def binary_arch(path, target):
    data = path.read_bytes()
    if target == 'windows' and data[:2] == b'MZ':
        pe = struct.unpack_from('<I', data, 0x3c)[0]
        if data[pe:pe + 4] != b'PE\0\0':
            raise RuntimeError(f'Invalid PE signature: {path}')
        return {0x8664: 'x64', 0xaa64: 'arm64'}.get(struct.unpack_from('<H', data, pe + 4)[0])
    if target == 'linux' and data[:6] == b'\x7fELF\x02\x01':
        return {62: 'x64', 183: 'arm64'}.get(struct.unpack_from('<H', data, 18)[0])
    if target == 'macos' and data[:4] == b'\xcf\xfa\xed\xfe':
        return {0x1000007: 'x64', 0x100000c: 'arm64'}.get(struct.unpack_from('<I', data, 4)[0])
    raise RuntimeError(f'Unexpected executable format for {target}: {path}')


def output(argv):
    return subprocess.check_output([str(a) for a in argv], text=True, errors='replace').strip()


def bundle_windows_dlls(exe, toolchain, arch):
    """Follow imports recursively, copying toolchain DLLs but not Windows DLLs."""
    reader = toolchain / 'llvm-readobj.exe'
    if reader.is_file():
        command, pattern = [reader, '--coff-imports'], r'^\s*Name: (\S+\.dll)\s*$'
    else:  # Also permits locally validating an equivalent GCC/MinGW build.
        command, pattern = [toolchain / 'objdump.exe', '-p'], r'^\s*DLL Name: (\S+)\s*$'
    triple = 'aarch64-w64-mingw32' if arch == 'arm64' else 'x86_64-w64-mingw32'
    search = [toolchain, toolchain.parent / triple / 'bin']
    system = Path(os.environ['SystemRoot']) / 'System32'
    pending, visited = [exe], set()
    while pending:
        current = pending.pop()
        for name in re.findall(pattern, output([*command, current]), re.MULTILINE | re.IGNORECASE):
            if name.lower() in visited:
                continue
            visited.add(name.lower())
            dependency = next((p / name for p in search if (p / name).is_file()), None)
            if dependency is None:
                if name.lower().startswith(('api-ms-win-', 'ext-ms-win-')) or (system / name).is_file():
                    continue
                raise RuntimeError(f'Missing runtime dependency: {name}')
            if binary_arch(dependency, 'windows') != arch:
                raise RuntimeError(f'Wrong architecture for runtime DLL: {dependency}')
            installed = exe.parent / name
            shutil.copy2(dependency, installed)
            pending.append(installed)
    # LLVM-MinGW distributions carry runtime license notices at their root.
    notices = exe.parent / 'licenses' / 'toolchain'
    notices.mkdir(parents=True)
    for path in toolchain.parent.iterdir():
        if path.is_file() and path.name.upper().startswith(('LICENSE', 'COPYING')):
            shutil.copy2(path, notices / path.name)
    runtime_notices = toolchain.parent / triple / 'share/mingw32'
    for path in runtime_notices.glob('COPYING*'):
        if path.is_file():
            shutil.copy2(path, notices / path.name)


def verify(exe, target, logs):
    env = os.environ.copy()
    for key in ('TINYPY_JIT_STATS', 'TINYPY_JIT_TRACE', 'TINYPY_JIT_PERFMAP', 'TINYPY_REGVM_DUMP', 'TINYPY_REGVM_OPSTATS'):
        env.pop(key, None)
    if target == 'windows':
        # A compiler installation on PATH must not hide a missing packaged DLL.
        for key in list(env):
            if key.lower() == 'path':
                del env[key]
        env['PATH'] = os.pathsep.join((str(exe.parent), str(ROOT),
                                      str(Path(os.environ['SystemRoot']) / 'System32')))
    # py_compile's subprocess test invokes ./main (main.exe on Windows).
    main = ROOT / ('main.exe' if target == 'windows' else 'main')
    if main.exists():
        raise RuntimeError(f'{main} already exists; run packaging from a fresh checkout')
    shutil.copy2(exe, main)
    results = []
    try:
        tests = sorted((ROOT / 'tests').glob('*.py')) + sorted((ROOT / 'tests/jit').glob('*.py'))
        for test in tests:
            relative = test.relative_to(ROOT).as_posix()
            print(f'Test {relative}', flush=True)
            run = subprocess.run([str(exe), relative], cwd=ROOT, env=env,
                                 capture_output=True, text=True, errors='replace', timeout=180)
            results.append({'test': relative, 'code': run.returncode,
                            'stdout': run.stdout, 'stderr': run.stderr})
            if run.returncode:
                status = str(run.returncode)
                if target == 'windows':
                    native_status = run.returncode & 0xffffffff
                    status += f' / 0x{native_status:08X}'
                    if native_status == 0xc00000fd:
                        status += ' (STATUS_STACK_OVERFLOW)'
                print(f'FAIL {relative}: exit {status}', file=sys.stderr, flush=True)
                for stream in (run.stdout, run.stderr):
                    if stream:
                        print(stream, file=sys.stderr, end='' if stream.endswith('\n') else '\n',
                              flush=True)
        failures = [r for r in results if r['code'] != 0]
        if failures:
            raise RuntimeError('Regression failures: ' + ', '.join(r['test'] for r in failures))
        # A successful interpreter-only execution is not enough for this artifact.
        env['TINYPY_JIT_STATS'] = '1'
        run = subprocess.run([str(exe), str(ROOT / 'benchmarks/inline_branches.py')], cwd=exe.parent, env=env,
                             capture_output=True, text=True, errors='replace', timeout=180)
        (logs / 'jit-smoke.txt').write_text(run.stdout + run.stderr, encoding='utf-8')
        if run.returncode or not re.search(r'\bcompiled=[1-9]\d*', run.stderr) or not re.search(
                r'\bnative_returns=[1-9]\d*', run.stderr):
            raise RuntimeError('The optimized binary did not successfully execute native JIT code')
        print(f'{len(tests)} tests passed; native JIT execution confirmed', flush=True)
        return len(tests)
    finally:
        (logs / 'tests.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
        main.unlink()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--platform', choices=['windows', 'macos', 'linux'], required=True)
    parser.add_argument('--arch', choices=['x64', 'arm64'], required=True)
    parser.add_argument('--compiler', choices=['mingw', 'clang-mingw', 'clang', 'gcc'], required=True)
    parser.add_argument('--toolchain-dir', type=Path, required=True)
    args = parser.parse_args()
    toolchain = args.toolchain_dir.resolve()
    build = ROOT / 'build-ts-mimalloc-jit' / f'release-{args.compiler}-{args.arch}-fulllto-pgo'
    filename = 'tinypy.exe' if args.platform == 'windows' else 'tinypy'
    original = build / 'bin' / filename
    if binary_arch(original, args.platform) != args.arch:
        raise RuntimeError('Built executable architecture does not match the requested artifact')
    if args.compiler in ('clang', 'clang-mingw'):
        if not (build / 'pgo-data/merged.profdata').is_file():
            raise RuntimeError('Missing merged Clang PGO profile')
    elif not any(build.rglob('*.gcda')):
        raise RuntimeError('Missing GCC PGO training data')

    logs = ROOT / 'tmp/ci-validation'
    dist = ROOT / 'tmp/ci-artifacts'
    logs.mkdir(parents=True, exist_ok=True)
    dist.mkdir(parents=True, exist_ok=True)
    cpu = 'x86_64' if args.arch == 'x64' else 'arm64'
    name = f'tinypy-{args.platform}-{cpu}-release-lto-jit-pgo'
    with tempfile.TemporaryDirectory(prefix='package-', dir=ROOT / 'tmp') as temp:
        package = Path(temp) / name
        (package / 'licenses').mkdir(parents=True)
        exe = package / filename
        shutil.copy2(original, exe)
        exe.chmod(0o755)
        shutil.copy2(ROOT / 'LICENSE', package / 'LICENSE')
        for library in ('mimalloc', 'sljit', 'xxhash'):
            shutil.copy2(ROOT / 'lib' / library / 'LICENSE', package / 'licenses' / f'{library}.txt')
        if args.platform == 'windows':
            bundle_windows_dlls(exe, toolchain, args.arch)
        count = verify(exe, args.platform, logs)
        cc = 'clang' if args.compiler in ('clang', 'clang-mingw') else 'gcc'
        if args.platform == 'windows':
            cc += '.exe'
        metadata = {'commit': output(['git', '-C', ROOT, 'rev-parse', 'HEAD']),
                    'platform': args.platform, 'architecture': cpu, 'build_host': platform.platform(),
                    'compiler': output([toolchain / cc, '--version']),
                    'bun': output(['bun', '--version']), 'interpreter': 'regvm', 'allocator': 'mimalloc',
                    'profile': 'release', 'lto': 'full', 'jit': True, 'pgo': 'use',
                    'tests_passed': count, 'binary_sha256': hashlib.sha256(exe.read_bytes()).hexdigest()}
        (package / 'build-info.json').write_text(json.dumps(metadata, indent=2) + '\n',
                                                 encoding='utf-8', newline='\n')
        if args.platform == 'windows':
            archive = dist / (name + '.zip')
            with zipfile.ZipFile(archive, 'w', compression=zipfile.ZIP_DEFLATED) as out:
                for path in sorted(package.rglob('*')):
                    if path.is_file():
                        out.write(path, path.relative_to(package.parent))
        else:
            archive = dist / (name + '.tar.gz')
            with tarfile.open(archive, 'w:gz') as out:
                out.add(package, arcname=name)  # Preserve executable permissions.
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        Path(str(archive) + '.sha256').write_text(f'{digest}  {archive.name}\n', encoding='utf-8', newline='\n')
        print(f'Packaged {archive}', flush=True)


if __name__ == '__main__':
    main()
