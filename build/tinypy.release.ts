/** TinyPy's release policy; Clank owns staging, runtime dependencies, validation and archives. */
import { prepareBinaryPackage, runProcess, validateBinary, type BuildResult } from 'clank-builder';
import { readdir } from 'node:fs/promises';
import { join } from 'node:path';

export async function packageTinyPy(rootDir: string, build: BuildResult): Promise<void> {
  if (build.configuration?.profile !== 'release' || build.configuration.lto !== 'full') {
    throw new Error('--package requires --release --lto full --pgo auto (or --pgo use), --jit on and --allocator mimalloc.');
  }
  const platform = build.targetPlatform ?? process.platform;
  const os = platform === 'win32' ? 'windows' : platform === 'darwin' ? 'macos' : platform;
  const cpu = build.arch === 'x64' ? 'x86_64' : build.arch;
  const commit = (await runProcess(['git', 'rev-parse', 'HEAD'], { cwd: rootDir })).stdout.trim();
  const tests = (await Promise.all(['tests', 'tests/jit'].map(async directory =>
    (await readdir(join(rootDir, directory), { withFileTypes: true }))
      .filter(entry => entry.isFile() && entry.name.endsWith('.py'))
      .map(entry => `${directory}/${entry.name}`).sort(),
  ))).flat();
  await prepareBinaryPackage({
    build, rootDir, target: 'tinypy-cli', requirePgo: true,
    name: `tinypy-${os}-${cpu}-release-lto-jit-pgo`,
    outputDir: 'tmp/ci-artifacts', logsDir: 'tmp/ci-validation',
    files: [
      { source: 'LICENSE', destination: 'LICENSE' },
      ...['mimalloc', 'sljit', 'xxhash', 'yyjson'].map(library => ({
        source: `lib/${library}/LICENSE${library === 'yyjson' ? '.txt' : ''}`, destination: `licenses/${library}.txt`,
      })),
    ],
    metadata: { commit, interpreter: 'regvm', allocator: 'mimalloc', jit: true },
    validate: async ({ executable, directory, logsDir, env }) => {
      for (const key of Object.keys(env)) {
        if (/^TINYPY_(JIT_STATS|JIT_TRACE|JIT_PERFMAP|REGVM_DUMP|REGVM_OPSTATS)$/i.test(key)) delete env[key];
      }
      await validateBinary({
        executable, rootDir, logsDir, env,
        checks: [
          ...tests.map(test => ({ name: test, args: [test] })),
          { name: 'native JIT execution', args: [join(rootDir, 'benchmarks/inline_branches.py')],
            cwd: directory, env: { TINYPY_JIT_STATS: '1' }, logFile: 'jit-smoke.txt',
            stderr: [/\bcompiled=[1-9]\d*/, /\bnative_returns=[1-9]\d*/] },
        ],
      });
      console.log(`${tests.length} tests passed; native JIT execution confirmed`);
      return { tests_passed: tests.length };
    },
  });
}
