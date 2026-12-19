/**
 * Package prebuilt TinyPy executables and publish them to NPM with Clank Builder.
 *
 * Place binaries (and any runtime libraries/resources) beside this script:
 *   build/npm/linux_x86_64/tinypy
 *   build/npm/linux_arm64/tinypy
 *   build/npm/macos_x86_64/tinypy
 *   build/npm/macos_arm64/tinypy
 *   build/npm/windows_x86_64/tinypy.exe
 *   build/npm/windows_arm64/tinypy.exe
 * Only the supplied platforms are included; this script does not compile them.
 *
 *   bun run build/tinypy.distribution.ts --build-only
 *   bun run build/tinypy.distribution.ts --dry-run
 *   bun run build/tinypy.distribution.ts
 */
import {
  prepareNpmPackage,
  publishNpmPackage,
  type NpmPackageOptions,
} from 'clank-builder';
import { existsSync } from 'node:fs';
import { readFile } from 'node:fs/promises';
import { fileURLToPath } from 'node:url';
import { parseArgs } from 'node:util';

type ProjectManifest = Pick<NpmPackageOptions,
  'name' | 'version' | 'description' | 'author' | 'keywords' | 'homepage' | 'repository'
> & { private?: boolean };

async function main(): Promise<void> {
  const { values } = parseArgs({
    args: process.argv.slice(2),
    options: {
      help: { type: 'boolean', short: 'h' },
      'build-only': { type: 'boolean' },
      'dry-run': { type: 'boolean' },
      tag: { type: 'string' },
      registry: { type: 'string' },
      otp: { type: 'string' },
      provenance: { type: 'boolean' },
    },
  });
  if (values.help) {
    console.log(`Usage: bun run build/tinypy.distribution.ts [options]

  --build-only       Prepare dist-npm/ without invoking npm publish
  --dry-run          Prepare and preview publication without uploading
  --tag NAME         NPM release tag (default: latest)
  --registry URL     Override the NPM registry
  --otp CODE         NPM one-time password
  --provenance       Request NPM provenance
  -h, --help         Show this help

Without --build-only or --dry-run, the package is published publicly.
Name and version come from the root package.json. Authentication uses npm's
existing configuration. Supply prebuilt binaries in build/npm/<os>_<arch>/:
linux_x86_64, linux_arm64, macos_x86_64, macos_arm64,
windows_x86_64 or windows_arm64. Windows binaries are named tinypy.exe;
other platforms use tinypy. Paths are resolved relative to this script.

Node also works: node --experimental-strip-types build/tinypy.distribution.ts`);
    return;
  }
  if (values['build-only'] && values['dry-run']) {
    throw new Error('Specify either --build-only or --dry-run, not both.');
  }

  const manifest: ProjectManifest = JSON.parse(
    await readFile(new URL('../package.json', import.meta.url), 'utf8'),
  );
  if (manifest.private) throw new Error('Cannot publish a private package.');
  const input = fileURLToPath(new URL('./npm/', import.meta.url));
  if (!existsSync(input)) {
    throw new Error(`Missing prebuilt binaries: place them in ${input}<os>_<arch>/tinypy (tinypy.exe on Windows).`);
  }

  const options: NpmPackageOptions = {
    name: manifest.name,
    version: manifest.version,
    description: manifest.description,
    author: manifest.author,
    keywords: manifest.keywords,
    homepage: manifest.homepage ?? 'https://github.com/Brugarolas/TinyPy',
    repository: manifest.repository ?? {
      type: 'git',
      url: 'git+https://github.com/Brugarolas/TinyPy.git',
    },
    command: 'tinypy',
    binary: 'tinypy',
    scriptUrl: import.meta.url,
    outputDir: '../dist-npm',
    readme: '../README.md',
    licenseFile: '../LICENSE',
    // The repository uses a custom license; ship its actual terms.
    license: 'SEE LICENSE IN LICENSE',
  };
  const prepared = values['build-only']
    ? await prepareNpmPackage(options)
    : await publishNpmPackage(options, {
      access: 'public',
      dryRun: values['dry-run'],
      tag: values.tag,
      registry: values.registry,
      otp: values.otp,
      provenance: values.provenance,
    });
  console.log(`${prepared.name}@${prepared.version}: ${prepared.directory}`);
  console.log(`Platforms: ${prepared.platforms.join(', ')}`);
}

await main().catch((error: unknown) => {
  console.error(error instanceof Error ? error.message : String(error));
  process.exitCode = 1;
});
