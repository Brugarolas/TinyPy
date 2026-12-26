/** TinyPy's release policy; Clank owns staging, runtime dependencies, validation and archives. */
import ProjectBuilder, { prepareBinaryPackage, runProcess, validateBinary, type BuildResult, type ToolchainName } from 'clank-builder';
import { copyFile, mkdtemp, readdir } from 'node:fs/promises';
import { dirname, join } from 'node:path';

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

/** Package the shared runtime using Clank's ordinary binary staging and ZIP support. */
export async function packageTinyPyLibrary(rootDir: string, build: BuildResult): Promise<void> {
  if (build.configuration?.profile !== 'release' || build.configuration.lto !== 'full') {
    throw new Error('The library SDK requires --release --lto full --pgo auto (or --pgo use).');
  }
  const platform = build.targetPlatform ?? process.platform;
  const os = platform === 'win32' ? 'windows' : platform === 'darwin' ? 'macos' : platform;
  const cpu = build.arch === 'x64' ? 'x86_64' : build.arch;
  const headers = ['include/tinypy.h', ...['tinypy', 'vmath', 'export', 'config'].map(name => `include/tinypy/${name}.h`)];
  const commit = (await runProcess(['git', 'rev-parse', 'HEAD'], { cwd: rootDir })).stdout.trim();
  await prepareBinaryPackage({
    build, rootDir, target: 'tinypy', requirePgo: true, format: 'zip',
    name: `tinypy-sdk-${os}-${cpu}-release-lto-jit-pgo`,
    outputDir: 'tmp/ci-artifacts', logsDir: 'tmp/ci-validation/library',
    files: [
      ...headers.map(source => ({ source, destination: source })),
      { source: 'examples/embed.c', destination: 'examples/embed.c' },
      { source: 'build/EMBEDDING.md', destination: 'README.md' },
      { source: 'LICENSE', destination: 'LICENSE' },
      ...['mimalloc', 'sljit', 'xxhash', 'yyjson'].map(library => ({
        source: `lib/${library}/LICENSE${library === 'yyjson' ? '.txt' : ''}`, destination: `licenses/${library}.txt`,
      })),
    ],
    metadata: { commit, interpreter: 'regvm', allocator: 'mimalloc', jit: true, api: 'C', headers },
    validate: async ({ binary, importLibrary, directory, logsDir, env }) => {
      if (platform === 'win32' && !importLibrary) throw new Error('The Windows SDK is missing its import library.');
      const root = await mkdtemp(join(logsDir, 'embedding-'));
      await copyFile(join(directory, 'examples/embed.c'), join(root, 'embed.c'));
      await copyFile(join(directory, 'examples/embed.c'), join(root, 'embed.cpp'));
      const client = new ProjectBuilder({ rootDir: root, toolchain: build.toolchain as ToolchainName,
        toolchainDir: build.compiler && dirname(build.compiler.path), profile: 'release', cpuFeatures: false,
        includeDirs: [join(directory, 'include')], libraries: [importLibrary ?? binary],
        linkFlags: platform === 'win32' ? [] : [`-Wl,-rpath,${directory}`] });
      client.addExecutable('embedding-c', { sources: ['embed.c'] });
      client.addExecutable('embedding-cpp', { sources: ['embed.cpp'] });
      const checked = await client.build();
      for (const [name, executable] of Object.entries(checked.outputs)) {
        await validateBinary({ executable, rootDir: root, logsDir: join(logsDir, name), env,
          checks: [{ name, args: [], env: { TINYPY_JIT_STATS: '1' }, stdout: [/TinyPy embedding OK/],
            stderr: [/\bcompiled=[1-9]\d*/, /\bnative_returns=[1-9]\d*/] }] });
      }
      return { embedding_tests_passed: 2 };
    },
  });
}
